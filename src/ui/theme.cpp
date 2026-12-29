#include <initguid.h>

#include "theme.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>

#include <dwmapi.h>
#include <objbase.h>
#include <wincodec.h>

#include "gfx.h"

namespace {

bool dwm_set(HWND hwnd, DWORD attribute, DWORD value)
{
    using SetAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static SetAttributeFn fn = []() -> SetAttributeFn {
        HMODULE module = LoadLibraryW(L"dwmapi.dll");
        if (!module)
            return nullptr;
        return reinterpret_cast<SetAttributeFn>(
            reinterpret_cast<void*>(GetProcAddress(module, "DwmSetWindowAttribute")));
    }();
    return fn && fn(hwnd, attribute, &value, sizeof(value)) == 0;
}

bool system_uses_light_theme()
{
    DWORD light = 1;
    DWORD size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
        return true;
    return light != 0;
}

double color_luminance(COLORREF c)
{
    return (0.299 * GetRValue(c) + 0.587 * GetGValue(c) + 0.114 * GetBValue(c)) / 255.0;
}

bool usable_accent(COLORREF c)
{
    // Reject empty/black or nearly white values that come from disabled personalization.
    const double lum = color_luminance(c);
    return lum > 0.04 && lum < 0.97;
}

// Reads a 0xAABBGGRR DWORD (DWM/Explorer accent storage) into COLORREF.
bool read_abgr_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, COLORREF& out)
{
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        return false;
    const COLORREF c = RGB(value & 0xFF, (value >> 8) & 0xFF, (value >> 16) & 0xFF);
    if (!usable_accent(c))
        return false;
    out = c;
    return true;
}

template <typename T>
void release_com(T*& ptr)
{
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

// Averages the wallpaper into three horizontal columns (left/center/right thirds) so the title
// band can echo the desktop tint like Win11 Mica. Decodes a tiny 3x1 preview only.
bool sample_wallpaper_columns(const wchar_t* path, TitleTint& out)
{
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;
    do {
        if (!path || !path[0])
            break;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_IWICImagingFactory, reinterpret_cast<void**>(&factory))) ||
            !factory)
            break;
        if (FAILED(factory->CreateDecoderFromFilename(path, nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)) ||
            !decoder)
            break;
        if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
            break;
        if (FAILED(factory->CreateBitmapScaler(&scaler)) || !scaler)
            break;
        if (FAILED(scaler->Initialize(frame, 3, 1, WICBitmapInterpolationModeFant)))
            break;
        if (FAILED(factory->CreateFormatConverter(&converter)) || !converter)
            break;
        if (FAILED(converter->Initialize(scaler, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                         0.0, WICBitmapPaletteTypeCustom)))
            break;
        unsigned char px[12]{};
        if (FAILED(converter->CopyPixels(nullptr, 12, sizeof(px), px)))
            break;
        COLORREF cols[3]{};
        bool have[3]{};
        int valid = 0;
        for (int i = 0; i < 3; ++i) {
            const unsigned char* p = px + i * 4;
            const unsigned a = p[3];
            if (a == 0)
                continue;
            const double inv = 255.0 / a;
            cols[i] = RGB(std::min(255, static_cast<int>(p[2] * inv + 0.5)),
                          std::min(255, static_cast<int>(p[1] * inv + 0.5)),
                          std::min(255, static_cast<int>(p[0] * inv + 0.5)));
            have[i] = true;
            ++valid;
        }
        if (valid == 0)
            break;
        int r = 0, g = 0, b = 0;
        for (int i = 0; i < 3; ++i) {
            if (!have[i])
                continue;
            r += GetRValue(cols[i]);
            g += GetGValue(cols[i]);
            b += GetBValue(cols[i]);
        }
        const COLORREF fallback = RGB(r / valid, g / valid, b / valid);
        out.left = have[0] ? cols[0] : fallback;
        out.mid = have[1] ? cols[1] : fallback;
        out.right = have[2] ? cols[2] : fallback;
        out.valid = true;
        ok = true;
    } while (false);
    release_com(converter);
    release_com(scaler);
    release_com(frame);
    release_com(decoder);
    release_com(factory);
    return ok;
}

void sample_colorization_fallback(TitleTint& out)
{
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque))) {
        const COLORREF c = RGB((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
        if (color_luminance(c) > 0.02 && color_luminance(c) < 0.97) {
            out.left = out.mid = out.right = c;
            out.valid = true;
        }
    }
}

} // namespace

TitleTint system_title_tint(bool refresh)
{
    static std::mutex mutex;
    static TitleTint cached;
    static bool sampled = false;
    std::lock_guard<std::mutex> lock(mutex);
    if (sampled && !refresh)
        return cached;
    cached = TitleTint{};
    bool got = false;
    // Current desktop picture (SPI), then the shell's transcoded copy as a fallback for
    // slideshows/dynamic themes that do not expose a plain file path.
    wchar_t path[2048]{};
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, 2048, path, 0) && path[0] &&
        GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
        got = sample_wallpaper_columns(path, cached);
    if (!got) {
        wchar_t appdata[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
            const std::wstring transcoded =
                std::wstring(appdata) + L"\\Microsoft\\Windows\\Themes\\TranscodedWallpaper";
            if (GetFileAttributesW(transcoded.c_str()) != INVALID_FILE_ATTRIBUTES)
                got = sample_wallpaper_columns(transcoded.c_str(), cached);
        }
    }
    // Solid-color desktops / unreadable wallpaper: use the live DWM colorization color.
    if (!got)
        sample_colorization_fallback(cached);
    sampled = true;
    return cached;
}

COLORREF system_accent_color()
{
    COLORREF accent = 0;
    // Per-user Windows accent color (Windows 10/11), stored as 0xAABBGGRR.
    if (read_abgr_dword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", accent))
        return accent;
    if (read_abgr_dword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                        L"AccentColorMenu", accent))
        return accent;
    // DWM colorization color (0xAARRGGBB) follows the accent/theme colorization.
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque))) {
        const COLORREF c = RGB((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
        if (usable_accent(c))
            return c;
    }
    // Classic system highlight as a last-resort runtime value.
    const COLORREF highlight = GetSysColor(COLOR_HIGHLIGHT);
    if (usable_accent(highlight))
        return highlight;
    // Windows 11 default accent.
    return RGB(0, 120, 215);
}

Theme make_theme(bool dark, COLORREF accent, const TitleTint& wallpaper_tint)
{
    Theme t;
    t.dark = dark;
    const COLORREF white = RGB(255, 255, 255);
    const COLORREF black = RGB(0, 0, 0);
    auto lighten = [&](COLORREF c, double amount) { return blend_color(c, white, amount); };
    auto darken = [&](COLORREF c, double amount) { return blend_color(c, black, amount); };
    const COLORREF system_accent = accent;
    const COLORREF menu_check_accent = accent;

    if (dark) {
        // Resolve a readable dark-theme accent (Win11 tints very dark accents toward white).
        COLORREF acc = system_accent;
        if (color_luminance(acc) < 0.38)
            acc = lighten(acc, 0.28);
        if (color_luminance(acc) > 0.82)
            acc = darken(acc, 0.12);

        const COLORREF base = RGB(32, 32, 32);
        t.bg = base;
        t.card = blend_color(base, white, 0.06);   // ~#2D2D2F elevated card on #202020
        t.card_hover = blend_color(t.card, white, 0.055);
        t.border = blend_color(base, white, 0.115);
        t.card_border = blend_color(base, white, 0.105);
        t.separator = blend_color(base, white, 0.085);

        // Dark Mica-like title gradient: subtle system accent / wallpaper tint.
        const COLORREF title_dark_left = blend_color(RGB(31, 32, 34), system_accent, 0.10);
        const COLORREF title_dark_mid = blend_color(RGB(37, 38, 40), system_accent, 0.05);
        t.title_left = title_dark_left;
        t.title_mid = title_dark_mid;
        t.title_right = title_dark_left;
        t.title_edge = blend_color(RGB(58, 60, 63), system_accent, 0.06);
        if (wallpaper_tint.valid) {
            t.title_left = blend_color(title_dark_left, wallpaper_tint.left, 0.16);
            t.title_mid = blend_color(title_dark_mid, wallpaper_tint.mid, 0.10);
            t.title_right = blend_color(title_dark_left, wallpaper_tint.right, 0.16);
            t.title_edge = blend_color(t.title_edge, wallpaper_tint.left, 0.06);
        }
        t.chrome = blend_color(RGB(35, 37, 40), system_accent, 0.05);
        t.command_bar = blend_color(RGB(40, 41, 43), system_accent, 0.03);
        t.status_bg = blend_color(RGB(34, 35, 37), system_accent, 0.02);

        t.control = blend_color(RGB(46, 48, 51), system_accent, 0.04);
        t.control_border = blend_color(RGB(66, 68, 72), system_accent, 0.04);
        t.control_focus_border = acc;
        t.field_fill = blend_color(RGB(30, 31, 33), system_accent, 0.02);
        t.field_focus_fill = blend_color(RGB(28, 29, 31), system_accent, 0.02);
        t.field_underline = acc;
        t.seg_bg = blend_color(RGB(38, 39, 41), system_accent, 0.03);
        // Selected segment: solid system accent (read with on_accent text) so the
        // active pill reads clearly against the neutral segmented track.
        t.seg_selected = acc;
        t.seg_selected_border = darken(acc, 0.18);

        t.text = RGB(255, 255, 255);
        t.text2 = RGB(196, 196, 196);
        t.text3 = RGB(170, 170, 170);
        t.text_disabled = RGB(118, 118, 118);
        t.title_text_active = RGB(245, 245, 245);
        t.title_text_inactive = RGB(190, 190, 190);
        t.cmd_text = RGB(235, 235, 235);
        t.cmd_icon = RGB(212, 212, 212);
        t.cmd_disabled_icon = RGB(112, 112, 112);

        t.accent = acc;
        t.accent_hover = blend_color(acc, white, 0.12);
        t.accent_pressed = blend_color(acc, black, 0.15);
        t.on_accent = color_luminance(acc) > 0.62 ? RGB(16, 16, 16) : white;
        t.hover = blend_color(RGB(54, 56, 59), system_accent, 0.08);
        t.pressed = blend_color(RGB(66, 68, 72), system_accent, 0.08);
        t.hover_strong = blend_color(RGB(48, 50, 53), system_accent, 0.06);
        t.cmd_hover = blend_color(RGB(55, 57, 60), system_accent, 0.10);
        t.cmd_sep = blend_color(RGB(64, 66, 69), system_accent, 0.08);
        t.cmd_divider = blend_color(RGB(52, 54, 56), system_accent, 0.06);
        t.focus_ring = acc;

        t.sel_fill = blend_color(base, system_accent, 0.38);
        t.sel_border = acc;
        t.sel_inactive_fill = RGB(52, 52, 52);
        t.sel_inactive_border = RGB(92, 92, 92);

        // Dark popup panel: native Win11 dark menu surface (~#2C2C2C), flat fill, 1 px subtle
        // border, accent check/chevron glyphs.
        t.menu_text = RGB(242, 242, 242);
        t.menu_bg = blend_color(RGB(44, 44, 44), system_accent, 0.015);
        t.menu_border = blend_color(blend_color(t.menu_bg, t.menu_text, 0.07), system_accent, 0.01);
        t.menu_hover = blend_color(RGB(62, 64, 67), system_accent, 0.12);
        t.menu_sep = blend_color(t.menu_bg, t.menu_text, 0.085);
        t.menu_disabled = RGB(124, 124, 124);
        t.menu_shortcut = RGB(160, 160, 160);
        t.menu_check = menu_check_accent;
        t.dialog_bg = blend_color(RGB(44, 45, 47), system_accent, 0.04);
        t.dialog_border = blend_color(RGB(70, 72, 75), system_accent, 0.08);

        t.track = blend_color(RGB(58, 60, 63), system_accent, 0.06);
        t.thumb = RGB(112, 112, 112);
        t.good = RGB(76, 201, 140);
        t.warn = RGB(252, 191, 73);
        t.bad = RGB(255, 120, 110);
        t.scrollbar = RGB(112, 112, 112);
        t.scrollbar_hover = RGB(152, 152, 152);

        t.caption_hover = blend_color(RGB(66, 68, 72), system_accent, 0.08);
        t.caption_pressed = blend_color(RGB(82, 85, 89), system_accent, 0.08);
        t.caption_close_hover = RGB(196, 43, 28);
        t.caption_close_pressed = RGB(170, 34, 22);
        t.caption_close_glyph = white;
        (void)menu_check_accent;
        return t;
    }

    // Light theme: crisp white content with near-white Mica-style tinted chrome and menus.
    COLORREF acc = system_accent;
    if (color_luminance(acc) > 0.82)
        acc = darken(acc, 0.18);
    if (color_luminance(acc) < 0.14)
        acc = lighten(acc, 0.15);

    t.bg = white;
    t.card = white;
    t.card_hover = blend_color(RGB(246, 247, 248), system_accent, 0.02);
    t.border = blend_color(RGB(220, 223, 227), system_accent, 0.04);
    t.card_border = blend_color(RGB(224, 227, 231), system_accent, 0.04);
    t.separator = blend_color(RGB(228, 230, 233), system_accent, 0.03);

    // Light Mica title strip: neutral near-white wash tinted softly by the desktop.
    const COLORREF title_light_left = blend_color(RGB(237, 240, 243), system_accent, 0.04);
    const COLORREF title_light_mid = blend_color(RGB(249, 250, 251), system_accent, 0.02);
    t.title_left = title_light_left;
    t.title_mid = title_light_mid;
    t.title_right = title_light_left;
    t.title_edge = blend_color(RGB(222, 226, 230), system_accent, 0.05);
    if (wallpaper_tint.valid) {
        // Light Mica: wallpaper samples washed near-white across the title band.
        t.title_left = blend_color(title_light_left, wallpaper_tint.left, 0.22);
        t.title_mid = blend_color(title_light_mid, wallpaper_tint.mid, 0.14);
        t.title_right = blend_color(title_light_left, wallpaper_tint.right, 0.22);
        t.title_edge = blend_color(t.title_edge, wallpaper_tint.left, 0.08);
    }
    t.chrome = blend_color(RGB(239, 241, 243), system_accent, 0.025);
    t.command_bar = blend_color(RGB(247, 248, 249), system_accent, 0.015);
    t.status_bg = t.command_bar;

    t.control = blend_color(RGB(252, 252, 253), system_accent, 0.015);
    t.control_border = blend_color(RGB(211, 215, 220), system_accent, 0.04);
    t.control_focus_border = darken(acc, 0.18);
    t.field_fill = blend_color(white, RGB(245, 246, 248), 0.45);
    t.field_focus_fill = white;
    t.field_underline = darken(acc, 0.12);
    t.seg_bg = blend_color(RGB(239, 241, 243), system_accent, 0.025);
    // Selected segment: solid system accent (read with on_accent text) so the
    // active pill reads clearly against the neutral segmented track.
    t.seg_selected = acc;
    t.seg_selected_border = darken(acc, 0.18);

    t.text = RGB(13, 13, 13);
    t.text2 = RGB(96, 96, 96);
    t.text3 = RGB(118, 121, 126);
    t.text_disabled = RGB(160, 162, 166);
    t.title_text_active = RGB(26, 26, 26);
    t.title_text_inactive = RGB(88, 88, 90);
    t.cmd_text = RGB(34, 34, 34);
    t.cmd_icon = RGB(70, 70, 72);
    t.cmd_disabled_icon = RGB(172, 172, 172);

    t.accent = acc;
    t.accent_hover = darken(acc, 0.08);
    t.accent_pressed = darken(acc, 0.14);
    t.on_accent = color_luminance(acc) > 0.62 ? RGB(16, 16, 16) : white;
    t.hover = blend_color(RGB(238, 239, 241), system_accent, 0.07);
    t.pressed = blend_color(RGB(224, 226, 229), system_accent, 0.08);
    t.hover_strong = blend_color(RGB(246, 246, 247), system_accent, 0.05);
    t.cmd_hover = blend_color(RGB(232, 234, 237), system_accent, 0.07);
    t.cmd_sep = blend_color(RGB(222, 224, 227), system_accent, 0.06);
    t.cmd_divider = blend_color(RGB(226, 228, 231), system_accent, 0.06);
    t.focus_ring = acc;

    // Active selection: soft accent-tinted fill with a stronger accent border.
    t.sel_fill = blend_color(white, system_accent, 0.22);
    t.sel_border = blend_color(white, system_accent, 0.55);
    t.sel_inactive_fill = RGB(234, 235, 237);
    t.sel_inactive_border = RGB(191, 191, 191);

    // Native Win11 light popup: near-white flat surface (~#FAFAFA), 1 px hairline border,
    // accent-tinted hover rows.
    t.menu_text = RGB(26, 26, 26);
    t.menu_bg = blend_color(RGB(250, 250, 250), system_accent, 0.01);
    t.menu_border = blend_color(blend_color(t.menu_bg, t.menu_text, 0.085), system_accent, 0.01);
    t.menu_hover = blend_color(RGB(240, 240, 240), system_accent, 0.10);
    t.menu_sep = blend_color(t.menu_bg, t.menu_text, 0.085);
    t.menu_disabled = RGB(160, 160, 160);
    t.menu_shortcut = RGB(96, 96, 96);
    t.menu_check = menu_check_accent;
    t.dialog_bg = blend_color(RGB(249, 250, 251), system_accent, 0.03);
    t.dialog_border = blend_color(RGB(222, 224, 227), system_accent, 0.08);

    t.track = blend_color(RGB(226, 228, 232), system_accent, 0.05);
    t.thumb = white;
    t.good = RGB(15, 123, 84);
    t.warn = RGB(157, 93, 0);
    t.bad = RGB(196, 43, 28);
    t.scrollbar = RGB(194, 194, 194);
    t.scrollbar_hover = RGB(138, 138, 138);

    t.caption_hover = blend_color(RGB(230, 232, 235), system_accent, 0.05);
    t.caption_pressed = blend_color(RGB(216, 219, 223), system_accent, 0.06);
    t.caption_close_hover = RGB(196, 43, 28);
    t.caption_close_pressed = RGB(170, 34, 22);
    t.caption_close_glyph = white;
    return t;
}

Theme load_theme(int theme_mode, bool refresh_system)
{
    const bool dark = theme_mode == 2 ? true : theme_mode == 1 ? false : !system_uses_light_theme();
    return make_theme(dark, system_accent_color(), system_title_tint(refresh_system));
}

void apply_window_theme(HWND hwnd, const Theme& theme)
{
    if (!hwnd)
        return;
    const DWORD dark = theme.dark ? 1u : 0u;
    // DWMWA_USE_IMMERSIVE_DARK_MODE (20; 19 on older Win10 builds).
    dwm_set(hwnd, 20, dark);
    dwm_set(hwnd, 19, dark);
    // DWMWA_WINDOW_CORNER_PREFERENCE (33): 2 = DWMWCP_ROUND.
    dwm_set(hwnd, 33, 2);
    // DWMWA_SYSTEMBACKDROP_TYPE (38): 4 = Mica Alt.
    dwm_set(hwnd, 38, 4);
    // DWMWA_BORDER_COLOR / CAPTION_COLOR / TEXT_COLOR (Win11).
    dwm_set(hwnd, 34, static_cast<DWORD>(theme.title_edge));
    dwm_set(hwnd, 35, static_cast<DWORD>(theme.title_mid));
    dwm_set(hwnd, 36, static_cast<DWORD>(theme.title_text_active));
}

COLORREF blend_color(COLORREF a, COLORREF b, double t)
{
    if (t < 0.0)
        t = 0.0;
    if (t > 1.0)
        t = 1.0;
    auto mix = [t](int x, int y) {
        return static_cast<int>(std::lround(x * (1.0 - t) + y * t));
    };
    return RGB(mix(GetRValue(a), GetRValue(b)), mix(GetGValue(a), GetGValue(b)),
               mix(GetBValue(a), GetBValue(b)));
}

void paint_mica_strip(Canvas& c, const Theme& theme, int l, int t, int r, int b, int dpi)
{
    (void)dpi;
    const int width = r - l;
    if (width <= 0 || b <= t)
        return;
    // Horizontal Mica-like wash: left tint -> light center -> right tint.
    const int bands = std::max(1, std::min(96, width / 8));
    for (int i = 0; i < bands; ++i) {
        const int x0 = l + width * i / bands;
        const int x1 = l + width * (i + 1) / bands;
        const double u = (i + 0.5) / bands;
        const COLORREF col = (u < 0.5) ? blend_color(theme.title_left, theme.title_mid, u * 2.0)
                                       : blend_color(theme.title_mid, theme.title_right, (u - 0.5) * 2.0);
        c.fill_rect(x0, t, x1, b, col);
    }
}

void paint_caption_button(Canvas& c, const Theme& theme, const RECT& r, int kind, bool hovered,
                          bool pressed, bool maximized, int dpi)
{
    const int stroke = std::max(1, MulDiv(1, dpi, 96));
    const int span = MulDiv(10, dpi, 96);
    const int half = span / 2;
    const int th = std::max(1, static_cast<int>(std::lround(MulDiv(1, dpi, 96) * 1.15)));
    const COLORREF cap_color = theme.dark ? theme.text : theme.title_text_active;

    if (kind == 2) {
        if (hovered) {
            // Win11 close hover: full 46x32 rect flush to the top/right window
            // edges; only the outer top-right corner is clipped to the window
            // corner radius (square when the window is maximized).
            const int corner = maximized ? 0 : MulDiv(8, dpi, 96);
            c.fill_rect_top_right_round(
                r.left, r.top, r.right, r.bottom, corner,
                pressed ? theme.caption_close_pressed : theme.caption_close_hover);
        }
        const int cx = (r.left + r.right) / 2;
        const int cy = (r.top + r.bottom) / 2;
        const COLORREF glyph = hovered ? theme.caption_close_glyph : cap_color;
        const int a = std::max(1, half);
        c.line(cx - a, cy - a, cx + a, cy + a, th, glyph);
        c.line(cx + a, cy - a, cx - a, cy + a, th, glyph);
        return;
    }
    if (hovered)
        c.fill_rect(r.left, r.top, r.right, r.bottom,
                    pressed ? theme.caption_pressed : theme.caption_hover);
    const int cx = (r.left + r.right) / 2;
    const int cy = (r.top + r.bottom) / 2;
    if (kind == 0) {
        const int t = cy - (stroke + 1) / 2;
        c.fill_rect(cx - half, t, cx + half, t + stroke, cap_color);
        return;
    }
    auto outline = [&](int l, int t, int rr, int b) {
        c.fill_rect(l, t, rr, t + stroke, cap_color);
        c.fill_rect(l, b - stroke, rr, b, cap_color);
        c.fill_rect(l, t, l + stroke, b, cap_color);
        c.fill_rect(rr - stroke, t, rr, b, cap_color);
    };
    if (maximized) {
        const int off = MulDiv(2, dpi, 96);
        const int back_l = cx - half + off;
        const int back_t = cy - half;
        const int back_r = cx + half;
        const int back_b = cy + half - off;
        c.fill_rect(back_l, back_t, back_r, back_t + stroke, cap_color);
        c.fill_rect(back_r - stroke, back_t, back_r, back_b, cap_color);
        c.fill_rect(back_l, back_t, back_l + stroke, back_t + MulDiv(3, dpi, 96), cap_color);
        c.fill_rect(back_l, back_b - stroke, back_l + MulDiv(3, dpi, 96), back_b, cap_color);
        outline(cx - half, cy - half + off, cx + half - off, cy + half);
    } else {
        outline(cx - half, cy - half, cx + half, cy + half);
    }
}
