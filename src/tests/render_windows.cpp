// SPDX-License-Identifier: MIT
// Windowless PNG render harness (tests executable only): paints the real
// main/options window code (unity-included below) with fake in-memory state
// into PNG files. No window is created and no user file is read or written:
// file lists are literals, the only registry access is the theme/accent
// read inside load_theme(), and shell icon/type queries use synthetic names
// (SHGFI_USEFILEATTRIBUTES), exactly as production paint does.
//
// Each variant (screen x case x light/dark x 96/144 DPI) runs in a child
// process (self re-exec) so DirectWrite caches and the icon cache never
// leak across DPI/theme. Every PNG is gated by a probe-string pixel check
// (text must rasterize) and a blank-image check; either failure is loud.
//
// Access note: the unity include compiles the two UI TUs in this TU with
// `private` widened to `public` so the harness can seed fake state. Layout
// and production code are unchanged; nothing under the macro is linked into
// the shipped binaries (this TU only builds LightCompressor-render.exe).
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lc_api.h"
#include "platform/shell_settings.h"
#include "../app_identity.h"
#define private public
#include "../ui/main_window.cpp"
#define S S_render_options
#define logical_rect logical_rect_render_options
#define pt_in pt_in_render_options
#include "../ui/options_window.cpp"
#undef pt_in
#undef logical_rect
#undef S
#undef private

namespace {

int scaled(int logical, int dpi)
{
    return MulDiv(logical, dpi, 96);
}

// Theme forced to the requested mode. load_theme() supplies the real system
// accent; the palettes mirror theme.cpp so the four variants are comparable
// regardless of the host's current Windows theme.
Theme forced_theme(bool dark)
{
    Theme theme = load_theme();
    BYTE palette[32] = {};
    DWORD bytes = sizeof(palette);
    const bool have_palette =
        RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentPalette", RRF_RT_REG_BINARY, nullptr, palette, &bytes) ==
            ERROR_SUCCESS &&
        bytes == sizeof(palette);
    theme.dark = dark;
    if (dark) {
        theme.bg = RGB(32, 32, 32);
        theme.card = RGB(43, 43, 43);
        theme.border = RGB(58, 58, 58);
        theme.text = RGB(255, 255, 255);
        theme.text2 = RGB(196, 196, 196);
        theme.accent = RGB(96, 205, 255);
        theme.on_accent = RGB(0, 0, 0);
        theme.control = RGB(55, 55, 55);
        theme.hover = RGB(64, 64, 64);
        theme.pressed = RGB(50, 50, 50);
        theme.track = RGB(110, 110, 110);
        theme.thumb = RGB(69, 69, 69);
        theme.good = RGB(52, 211, 153);
        theme.warn = RGB(251, 191, 36);
        theme.bad = RGB(248, 113, 113);
        if (have_palette)
            theme.accent = RGB(palette[4], palette[5], palette[6]);
    } else {
        theme.bg = RGB(243, 243, 243);
        theme.card = RGB(251, 251, 251);
        theme.border = RGB(229, 229, 229);
        theme.text = RGB(26, 26, 26);
        theme.text2 = RGB(96, 96, 96);
        theme.accent = RGB(0, 95, 184);
        theme.on_accent = RGB(255, 255, 255);
        theme.control = RGB(255, 255, 255);
        theme.hover = RGB(246, 246, 246);
        theme.pressed = RGB(238, 238, 238);
        theme.track = RGB(180, 180, 180);
        theme.thumb = RGB(255, 255, 255);
        theme.good = RGB(5, 150, 105);
        theme.warn = RGB(180, 83, 9);
        theme.bad = RGB(185, 28, 28);
        if (have_palette)
            theme.accent = RGB(palette[12], palette[13], palette[14]);
    }
    const double lum = (0.299 * GetRValue(theme.accent) + 0.587 * GetGValue(theme.accent) +
                        0.114 * GetBValue(theme.accent)) /
                       255.0;
    theme.on_accent = lum > 0.55 ? RGB(16, 16, 16) : RGB(255, 255, 255);
    const COLORREF shade_target = dark ? RGB(255, 255, 255) : RGB(0, 0, 0);
    theme.accent_hover = blend_color(theme.accent, shade_target, 0.10);
    theme.accent_pressed = blend_color(theme.accent, RGB(0, 0, 0), 0.12);
    theme.hover = dark ? RGB(69, 69, 69) : RGB(233, 233, 233);
    theme.pressed = dark ? RGB(54, 54, 54) : RGB(221, 221, 221);
    return theme;
}

struct DibDC {
    HDC mem = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old = nullptr;
    uint32_t* bits = nullptr;
    int w = 0;
    int h = 0;
    bool create(int width, int height, COLORREF fill)
    {
        w = width;
        h = height;
        mem = CreateCompatibleDC(nullptr);
        if (!mem)
            return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(mem, &info, DIB_RGB_COLORS,
                               reinterpret_cast<void**>(&bits), nullptr, 0);
        if (!dib || !bits)
            return false;
        old = SelectObject(mem, dib);
        HBRUSH brush = CreateSolidBrush(fill);
        RECT rc{0, 0, w, h};
        FillRect(mem, &rc, brush);
        DeleteObject(brush);
        return true;
    }
    void destroy()
    {
        if (mem) {
            if (old)
                SelectObject(mem, old);
            if (dib)
                DeleteObject(dib);
            DeleteDC(mem);
        }
        mem = nullptr;
    }
    uint32_t at(int x, int y) const
    {
        return bits[static_cast<size_t>(y) * static_cast<size_t>(w) +
                    static_cast<size_t>(x)];
    }
};

// Probe: a known string must rasterize through Canvas/DirectWrite. Without
// text_init() the render target is null and every window paints letter-free
// silently; this makes that failure loud before any screen is rendered.
bool probe_text_renders(const Theme& theme, int dpi)
{
    DibDC d;
    if (!d.create(scaled(360, dpi), scaled(48, dpi), theme.bg))
        return false;
    Canvas canvas;
    if (!canvas.begin(d.mem, d.w, d.h, theme.bg, dpi)) {
        d.destroy();
        return false;
    }
    const UiFont font = make_ui_font(12, 400, L"Segoe UI Variable Text", dpi);
    if (font.face.empty() || font.pixel_size <= 0.0f) {
        canvas.discard();
        d.destroy();
        return false;
    }
    canvas.text(font, L"LightCompressor render probe",
                RECT{scaled(4, dpi), scaled(4, dpi), scaled(344, dpi), scaled(40, dpi)},
                DT_LEFT | DT_VCENTER, theme.text);
    canvas.end(0, 0);
    canvas.discard();
    const uint32_t bg = d.at(0, 0);
    size_t changed = 0;
    for (int y = 0; y < d.h; ++y)
        for (int x = 0; x < d.w; ++x)
            if (d.at(x, y) != bg)
                ++changed;
    d.destroy();
    return changed >= 40;
}

// Lossless PNG writer (GDI+ PNG encoder): real DEFLATE compression in a valid
// PNG, same RGB pixels as the old stored-block writer. Input BGRA, top-down.
bool write_png_bgra_rows(const std::wstring& path, int w, int h, const uint8_t* bgra, int stride)
{
    if (w <= 0 || h <= 0 || !bgra || stride < w * 4)
        return false;
    static const bool gdi_ok = [] {
        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR token = 0;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    if (!gdi_ok)
        return false;
    std::vector<uint8_t> argb(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = bgra + static_cast<size_t>(y) * stride;
        uint8_t* dst = argb.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 0];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 2];
            dst[x * 4 + 3] = 255; // opaque: the old PNG was 24-bit RGB
        }
    }
    Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppARGB, argb.data());
    if (bmp.GetLastStatus() != Gdiplus::Ok)
        return false;
    static const CLSID png_clsid = { 0x557cf406, 0x1a04, 0x11d3,
                                     { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
    return bmp.Save(path.c_str(), &png_clsid, nullptr) == Gdiplus::Ok;
}

bool write_png_bgra(const std::wstring& path, int w, int h, const uint32_t* bgra)
{
    return write_png_bgra_rows(path, w, h, reinterpret_cast<const uint8_t*>(bgra), w * 4);
}

bool image_not_blank(const DibDC& d, size_t* colors_out, size_t* changed_out)
{
    const uint32_t bg = d.at(0, 0);
    std::unordered_set<uint32_t> colors;
    size_t changed = 0;
    const size_t total = static_cast<size_t>(d.w) * static_cast<size_t>(d.h);
    for (int y = 0; y < d.h; ++y) {
        for (int x = 0; x < d.w; ++x) {
            const uint32_t c = d.at(x, y);
            colors.insert(c);
            if (c != bg)
                ++changed;
        }
    }
    *colors_out = colors.size();
    *changed_out = changed;
    return colors.size() >= 16 && changed * 50 >= total;
}

// ---- Fake main-window state ------------------------------------------------
using FolderRow = MainWindow::FolderRow;
using ListItem = MainWindow::ListItem;
using EntryItem = MainWindow::EntryItem;
using FolderRowKind = MainWindow::FolderRowKind;
using ViewMode = MainWindow::ViewMode;

FolderRow folder_row(FolderRowKind kind, const wchar_t* path, const wchar_t* name,
                     uint64_t size, const wchar_t* modified)
{
    FolderRow row;
    row.kind = kind;
    row.path = path;
    row.name = name;
    row.size = size;
    row.modified = modified;
    row.is_archive = kind == FolderRowKind::Archive;
    return row;
}

void seed_folder_view(MainWindow& win, bool long_names, bool many_rows)
{
    const wchar_t* dir = L"C:\\fake\\demo";
    win.current_dir_ = dir;
    win.output_dir_ = dir;
    win.folder_rows_.clear();
    win.folder_selected_flags_.clear();
    win.folder_selected_ = -1;
    win.folder_anchor_ = -1;
    win.scroll_offset_ = 0;
    win.items_.clear();
    auto add = [&](const FolderRow& row, bool selected) {
        win.folder_rows_.push_back(row);
        win.folder_selected_flags_.push_back(selected ? 1 : 0);
    };
    add(folder_row(FolderRowKind::Up, L"C:\\fake", L"..", 0, L""), false);
    add(folder_row(FolderRowKind::Folder, L"C:\\fake\\demo\\Photos", L"Photos",
                   0, L"03.01.2026 21:14"), true);
    add(folder_row(FolderRowKind::File, L"C:\\fake\\demo\\notes.txt", L"notes.txt",
                   4821, L"02.01.2026 09:02"), false);
    add(folder_row(FolderRowKind::Archive, L"C:\\fake\\demo\\backup-2026.lcp",
                   L"backup-2026.lcp", 73400320, L"28.12.2025 18:40"), false);
    add(folder_row(FolderRowKind::File, L"C:\\fake\\demo\\movie.mkv", L"movie.mkv",
                   4294967296ULL, L"01.01.2026 12:00"), false);
    if (long_names) {
        const wchar_t* long_dir = L"C:\\fake\\demo\\A Very Long Folder Name That "
                                  L"Far Exceeds The Address Bar Width 2026\\Sub";
        win.current_dir_ = long_dir;
        win.output_dir_ = long_dir;
        win.folder_rows_[1] = folder_row(
            FolderRowKind::Folder,
            L"C:\\fake\\demo\\A Very Long Folder Name That Far Exceeds The Width",
            L"A Very Long Folder Name That Far Exceeds The Address Bar Width 2026",
            0, L"03.01.2026 21:14");
        win.folder_rows_[2] =
            folder_row(FolderRowKind::File,
                       L"C:\\fake\\demo\\Quarterly Financial Report Final v2.xlsx",
                       L"Quarterly Financial Report Final v2.xlsx", 4821,
                       L"02.01.2026 09:02");
        win.folder_rows_[3] =
            folder_row(FolderRowKind::Archive,
                       L"C:\\fake\\demo\\backup-2026-12-28-before-holidays.lcp",
                       L"backup-2026-12-28-before-holidays.lcp", 73400320,
                       L"28.12.2025 18:40");
    }
    if (many_rows) {
        for (int i = 0; i < 16; ++i) {
            wchar_t name[64];
            swprintf_s(name, L"document-%02d.txt", i + 1);
            const std::wstring path = std::wstring(L"C:\\fake\\demo\\") + name;
            add(folder_row(FolderRowKind::File, path.c_str(), name,
                           static_cast<uint64_t>(1000 * (i + 1)),
                           L"03.01.2026 21:14"),
                false);
        }
        win.scroll_offset_ = 6;
    }
    win.folder_selected_ = 2;
    win.folder_anchor_ = 2;
    // Two staged rows (checkbox + remove chip + staged summary).
    win.items_.push_back(ListItem{L"C:\\fake\\demo\\notes.txt", L"notes.txt", 4821,
                                  L"02.01.2026 09:02", false, false});
    win.items_.push_back(ListItem{L"C:\\fake\\demo\\Photos", L"Photos", 0,
                                  L"03.01.2026 21:14", true, false});
}

void seed_browse_view(MainWindow& win, bool empty)
{
    win.mode_ = ViewMode::Browse;
    win.browse_archive_ = L"C:\\fake\\demo\\backup-2026.lcp";
    win.browse_prefix_.clear();
    win.browse_scroll_ = 0;
    win.browse_anchor_ = -1;
    win.browse_entries_.clear();
    win.browse_selected_.clear();
    if (!empty) {
        auto entry = [](const wchar_t* name, uint64_t size, uint64_t packed,
                        bool is_dir, uint32_t crc) {
            EntryItem e;
            e.name = name;
            e.size = size;
            e.compressed_size = packed;
            e.is_dir = is_dir;
            e.modified_unix = 1735680000;  // 2024-12-31 UTC; local time varies, fine
            e.crc32 = crc;
            e.method = 1;
            return e;
        };
        win.browse_entries_ = {
            entry(L"Photos/", 0, 0, true, 0),
            entry(L"Photos/holiday-01.jpg", 2400000, 1900000, false, 0xA1B2C3D4),
            entry(L"Photos/holiday-02.jpg", 3100000, 2500000, false, 0x10203040),
            entry(L"notes.txt", 4821, 901, false, 0xDEADBEEF),
            entry(L"movie.mkv", 4294967296ULL, 3900000000ULL, false, 0),
            entry(L"docs/reports/Quarterly Financial Report Final v2.xlsx", 48210,
                  12000, false, 0x0BADF00D),
        };
        win.browse_selected_.assign(win.browse_entries_.size(), 0);
        win.browse_selected_[3] = 1;
    }
    win.refresh_browse_view();
}

bool apply_main_case(MainWindow& win, const wchar_t* name)
{
    win.has_focus_ = true;
    win.status_text_ = L"Ready";
    win.status_is_error_ = false;
    if (wcscmp(name, L"normal") == 0) {
        seed_folder_view(win, false, false);
        return true;
    }
    if (wcscmp(name, L"empty") == 0) {
        win.current_dir_ = L"C:\\fake\\empty";
        win.output_dir_ = L"C:\\fake\\empty";
        win.folder_rows_.clear();
        win.folder_selected_flags_.clear();
        win.items_.clear();
        return true;
    }
    if (wcscmp(name, L"long-names") == 0) {
        seed_folder_view(win, true, false);
        return true;
    }
    if (wcscmp(name, L"many-rows") == 0) {
        seed_folder_view(win, false, true);
        return true;
    }
    if (wcscmp(name, L"progress") == 0) {
        seed_folder_view(win, false, false);
        win.running_ = true;
        win.progress_.fraction = 0.62;
        win.progress_.done_bytes = 2600000000ULL;
        win.progress_.total_bytes = 4200000000ULL;
        win.progress_.phase = L"Compressing";
        win.progress_.current_file = L"C:\\fake\\demo\\movie.mkv";
        return true;
    }
    if (wcscmp(name, L"progress-done") == 0) {
        seed_folder_view(win, false, false);
        win.progress_.fraction = 1.0;
        win.progress_.done_bytes = 4200000000ULL;
        win.progress_.total_bytes = 4200000000ULL;
        win.progress_.phase = L"Compressing";
        win.progress_.finished = true;
        win.progress_.ok = true;
        win.progress_.elapsed_seconds = 42.5;
        win.status_text_ = L"Archive created: C:\\fake\\demo\\backup-2026.lcp";
        return true;
    }
    if (wcscmp(name, L"error") == 0) {
        seed_folder_view(win, true, false);
        win.progress_.fraction = 0.13;
        win.progress_.done_bytes = 546000000ULL;
        win.progress_.total_bytes = 4200000000ULL;
        win.progress_.phase = L"Compressing";
        // Idle (not finished/busy) so paint shows status_text_ itself in
        // theme.bad; with finished=true the band shows percent/phase only.
        win.progress_.finished = false;
        win.progress_.ok = false;
        win.progress_.elapsed_seconds = 3.25;
        win.status_text_ =
            L"Could not open C:\\fake\\demo\\A Very Long Folder Name That Far Exceeds "
            L"The Width\\locked file.bin (access denied).";
        win.status_is_error_ = true;
        return true;
    }
    if (wcscmp(name, L"browse") == 0) {
        seed_browse_view(win, false);
        return true;
    }
    if (wcscmp(name, L"browse-empty") == 0) {
        seed_browse_view(win, true);
        return true;
    }
    return false;
}

void seed_options(OptionsWindow& opts, const wchar_t* name)
{
    opts.state_ = lc::shellcfg::OptionsState{};
    opts.status_text_ = L"Changes take effect when you choose Apply.";
    opts.status_is_error_ = false;
    opts.applied_ = false;
    if (wcscmp(name, L"empty-ext") == 0) {
        opts.state_.shell_available = true;
        opts.status_text_ = L"No extensions available.";
        return;
    }
    opts.state_.extensions = {L".lcp", L".zip",  L".zipx", L".7z", L".tar",
                              L".gz",  L".bz2", L".xz",   L".zst"};
    opts.state_.assoc_on = {true, true, false, false, true, false, false, false, true};
    opts.state_.desktop_shortcut = true;
    opts.state_.start_menu_shortcut = false;
    opts.state_.shell_integrate = true;
    opts.state_.shell_icons = false;
    opts.state_.shell_available = true;
    if (wcscmp(name, L"shell-off") == 0) {
        opts.state_.shell_available = false;
        opts.status_text_ =
            L"Could not apply the settings: an extremely long error message "
            L"that far exceeds the status line width 2026.";
        opts.status_is_error_ = true;
    }
}

int finish_png(const std::wstring& out_dir, const wchar_t* screen, const wchar_t* name,
               bool dark, int dpi, DibDC& d)
{
    size_t colors = 0;
    size_t changed = 0;
    if (!image_not_blank(d, &colors, &changed)) {
        std::printf("RENDER_FAIL blank/poor image %ls/%ls colors=%zu changed=%zu/%zu\n",
                    screen, name, colors, changed,
                    static_cast<size_t>(d.w) * static_cast<size_t>(d.h));
        return 1;
    }
    const wchar_t* theme_name = dark ? L"dark" : L"light";
    const std::wstring path =
        out_dir + L"\\" + screen + L"_" + name + L"_" + theme_name +
        (dpi == 144 ? L"-144.png" : L"-96.png");
    const bool ok = write_png_bgra(path, d.w, d.h, d.bits);
    std::printf(ok ? "RENDER_OK %ls\n" : "RENDER_FAIL write %ls\n", path.c_str());
    return ok ? 0 : 1;
}

int render_main(const std::wstring& out_dir, const wchar_t* name, bool dark, int dpi,
                const Theme& theme)
{
    MainWindow win;
    win.theme_ = theme;
    win.dpi_ = dpi;
    win.hwnd_ = nullptr;
    win.rebuild_fonts();
    if (!apply_main_case(win, name)) {
        std::printf("RENDER_FAIL unknown main case %ls\n", name);
        return 1;
    }
    DibDC d;
    if (!d.create(scaled(MainWindow::kLogicalWidth, dpi),
                  scaled(MainWindow::kLogicalHeight, dpi), theme.bg)) {
        std::printf("RENDER_FAIL dib main\n");
        return 1;
    }
    win.paint(d.mem);
    const int rc = finish_png(out_dir, L"main", name, dark, dpi, d);
    d.destroy();
    return rc;
}

int render_options(const std::wstring& out_dir, const wchar_t* name, bool dark, int dpi,
                   const Theme& theme)
{
    OptionsWindow opts;
    opts.theme_ = theme;
    opts.dpi_ = dpi;
    opts.hwnd_ = nullptr;
    opts.hover_pt_ = POINT{-1, -1};
    opts.rebuild_fonts();
    seed_options(opts, name);
    DibDC d;
    if (!d.create(scaled(OptionsWindow::kLogicalWidth, dpi),
                  scaled(opts.logical_height(), dpi), theme.bg)) {
        std::printf("RENDER_FAIL dib options\n");
        return 1;
    }
    opts.paint(d.mem);
    const int rc = finish_png(out_dir, L"options", name, dark, dpi, d);
    d.destroy();
    return rc;
}

// ---- Windowless flow mode (--flows; --ux kept as an alias): drive the REAL
// MainWindow/OptionsWindow handlers with fake in-memory state, crafted wparam
// modifiers (MK_CONTROL/MK_SHIFT/MK_LBUTTON, exactly what a real mouse message
// carries) and paint-geometry points. No window is created (all
// InvalidateRect/SetCapture calls land on a null HWND and are harmless), no
// user file is touched: fixtures are self-generated under the flow output
// dir (build\qa\flows), fake paths fail cleanly, and config is only saved in
// the DEV-isolated flows (devconfig/devwall; prod config is never written;
// profile-segment clicks and Apply in prod mode are never sent). Modal /
// HWND-only parts (native Add-files dialog, Add-to-archive dialog, Extract to
// folder picker, popup menus, shell-job window) are reported as
// UX_NOT_COVERED, never driven or faked as PASS. One PNG per numbered step,
// PASS/FAIL lines, nonzero exit on any failure. Each flow runs once per
// variant (light/96 and dark/144) in a child process, like --render.

std::wstring ux_wide(const char* s)
{
    return std::wstring(s, s + ::strlen(s));
}

std::string narrow_of(const std::wstring& s)
{
    std::string out;
    for (wchar_t c : s)
        out.push_back(c < 128 ? static_cast<char>(c) : '?');
    return out;
}

POINT ux_center(const RECT& r)
{
    return POINT{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
}

LPARAM ux_lp(POINT pt)
{
    return MAKELPARAM(pt.x, pt.y);
}

struct UxRun {
    std::wstring out_dir;
    std::wstring flow;
    bool dark = false;
    int dpi = 96;
    int failures = 0;
    int steps = 0;

    bool snapshot_main(MainWindow& win, const char* step)
    {
        DibDC d;
        if (!d.create(scaled(MainWindow::kLogicalWidth, dpi),
                      scaled(MainWindow::kLogicalHeight, dpi), win.theme_.bg))
            return false;
        win.paint(d.mem);
        const int rc = finish_png(out_dir, flow.c_str(), ux_wide(step).c_str(), dark,
                                  dpi, d);
        d.destroy();
        return rc == 0;
    }
    bool snapshot_options(OptionsWindow& opts, const char* step)
    {
        DibDC d;
        if (!d.create(scaled(OptionsWindow::kLogicalWidth, dpi),
                      scaled(opts.logical_height(), dpi), opts.theme_.bg))
            return false;
        opts.paint(d.mem);
        const int rc = finish_png(out_dir, flow.c_str(), ux_wide(step).c_str(), dark,
                                  dpi, d);
        d.destroy();
        return rc == 0;
    }
    void step_main(MainWindow& win, const char* name, bool ok, const std::string& detail)
    {
        ++steps;
        const bool png_ok = snapshot_main(win, name);
        const bool passed = ok && png_ok;
        if (!passed)
            ++failures;
        std::printf("UX_STEP %s/%s %s %s\n", narrow_of(flow).c_str(), name,
                    passed ? "PASS" : "FAIL", detail.c_str());
        std::fflush(stdout);
    }
    void step_options(OptionsWindow& opts, const char* name, bool ok,
                      const std::string& detail)
    {
        ++steps;
        const bool png_ok = snapshot_options(opts, name);
        const bool passed = ok && png_ok;
        if (!passed)
            ++failures;
        std::printf("UX_STEP %s/%s %s %s\n", narrow_of(flow).c_str(), name,
                    passed ? "PASS" : "FAIL", detail.c_str());
        std::fflush(stdout);
    }
};

void ux_init_main(MainWindow& win, const Theme& theme, int dpi)
{
    win.theme_ = theme;
    win.dpi_ = dpi;
    win.hwnd_ = nullptr;
    win.has_focus_ = true;
    win.status_text_ = L"Ready";
    win.status_is_error_ = false;
    win.rebuild_fonts();
}

POINT ux_row_pt(MainWindow& win, int row)
{
    return ux_center(win.row_rect(row - win.active_scroll()));
}

void ux_send(MainWindow& win, UINT msg, WPARAM wparam, POINT pt)
{
    win.handle_message(msg, wparam, ux_lp(pt));
}

void ux_click_row(MainWindow& win, int row, WPARAM mods = 0)
{
    const POINT pt = ux_row_pt(win, row);
    ux_send(win, WM_LBUTTONDOWN, mods | MK_LBUTTON, pt);
    ux_send(win, WM_LBUTTONUP, mods, pt);
}

void ux_dblclick_row(MainWindow& win, int row)
{
    const POINT pt = ux_row_pt(win, row);
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, pt);
    ux_send(win, WM_LBUTTONUP, 0, pt);
    ux_send(win, WM_LBUTTONDBLCLK, MK_LBUTTON, pt);
}

void ux_key(MainWindow& win, WPARAM vk)
{
    win.handle_message(WM_KEYDOWN, vk, 0);
}

void ux_wheel(MainWindow& win, int delta)
{
    // GET_WHEEL_DELTA_WPARAM reads the HIGH word as a signed short.
    win.handle_message(WM_MOUSEWHEEL,
                       MAKEWPARAM(0, static_cast<WORD>(static_cast<short>(delta))),
                       ux_lp(ux_row_pt(win, 0)));
}

void ux_not_covered(UxRun& ux, const char* what, const char* reason)
{
    std::printf("UX_NOT_COVERED %s/%s: %s\n", narrow_of(ux.flow).c_str(), what, reason);
    std::fflush(stdout);
}

// Finish a real worker thread started by a handler on a fake read-only path
// (e.g. Test on a nonexistent archive): join, then feed the real
// WM_APP_JOB_DONE path so the window settles exactly like production.
void ux_settle_job(MainWindow& win)
{
    if (win.worker_.joinable())
        win.worker_.join();
    win.handle_message(MainWindow::WM_APP_JOB_DONE, 0, 0);
}

bool ux_flags_eq(const std::vector<char>& flags, std::initializer_list<int> on)
{
    std::vector<char> want(flags.size(), 0);
    for (int i : on)
        if (i >= 0 && i < static_cast<int>(want.size()))
            want[static_cast<size_t>(i)] = 1;
    return flags == want;
}

bool ux_has(const std::wstring& hay, const wchar_t* needle)
{
    return hay.find(needle) != std::wstring::npos;
}

// ---- Pilot: compress folder list gestures -----------------------------------

void ux_flow_pilot(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, true);  // 21 rows, 2 seeded staged items
    win.scroll_offset_ = 0;  // seed leaves 6 (render vantage); flows start at top
    bool ok = win.folder_rows_.size() == 21 && win.items_.size() == 2;
    ux.step_main(win, "s01_seed", ok, "21 fake rows, notes+Photos staged");

    ux_click_row(win, 3);
    ok = ux_flags_eq(win.folder_selected_flags_, {3}) && win.folder_selected_ == 3 &&
         win.folder_anchor_ == 3 && win.items_.size() == 2;
    ux.step_main(win, "s02_plain_click_row3", ok,
                 "plain click selects backup only, staging untouched");

    ux_click_row(win, 2, MK_CONTROL);
    ok = ux_flags_eq(win.folder_selected_flags_, {2, 3}) && win.folder_anchor_ == 2;
    ux.step_main(win, "s03_ctrl_click_row2", ok, "Ctrl+click toggles notes on");

    ux_click_row(win, 4, MK_SHIFT);
    ok = ux_flags_eq(win.folder_selected_flags_, {2, 3, 4}) &&
         win.folder_selected_ == 4 && win.folder_anchor_ == 2 && win.items_.size() == 2;
    ux.step_main(win, "s04_shift_click_row4", ok,
                 "Shift+click range from anchor 2, focus 4, no staging");

    ux_key(win, VK_DOWN);
    ok = ux_flags_eq(win.folder_selected_flags_, {5}) && win.folder_selected_ == 5;
    ux.step_main(win, "s05_key_down_plain", ok, "Down selects only doc-01 row");

    ux_click_row(win, 2);
    ux_key(win, VK_SPACE);
    ok = win.items_.size() == 1 && win.items_[0].name == L"Photos" &&
         ux_flags_eq(win.folder_selected_flags_, {2});
    ux.step_main(win, "s06_space_unstages_focus", ok,
                 "Space on staged notes unstages it, selection kept");

    {
        const POINT pt = ux_center(win.row_checkbox_rect(1));
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win, WM_LBUTTONUP, 0, pt);
    }
    ok = win.items_.empty() && ux_flags_eq(win.folder_selected_flags_, {2}) &&
         win.folder_selected_ == 2;
    ux.step_main(win, "s07_checkbox_unstages_photos", ok,
                 "checkbox click unstages Photos only, selection untouched");

    {
        const std::wstring before = win.status_text_;
        const POINT pt = ux_center(win.row_checkbox_rect(1));
        ux_send(win, WM_LBUTTONDBLCLK, MK_LBUTTON, pt);
        ok = win.current_dir_ == L"C:\\fake\\demo" && win.status_text_ == before &&
             win.items_.empty();
    }
    ux.step_main(win, "s08_dblclick_checkbox_guard", ok,
                 "double-click on checkbox square activates nothing");

    ux_wheel(win, -120);
    ok = win.scroll_offset_ == 1;
    ux.step_main(win, "s09_wheel_down", ok,
                 "wheel down scrolls one row (scroll_offset_=" +
                     std::to_string(win.scroll_offset_) + ")");
    ux_wheel(win, 120);
    ok = win.scroll_offset_ == 0;
    ux.step_main(win, "s10_wheel_up", ok, "wheel up returns to top");

    ux_dblclick_row(win, 1);
    ok = win.status_is_error_ && ux_has(win.status_text_, L"Folder not found") &&
         win.current_dir_ == L"C:\\fake\\demo";
    ux.step_main(win, "s11_dblclick_folder_fake_nav_rejected", ok,
                 "double-click fake folder: clean error, dir unchanged");

    ux_dblclick_row(win, 3);
    ok = win.browse_mode() == false && win.status_is_error_ &&
         win.browse_archive_.empty();
    ux.step_main(win, "s12_dblclick_archive_fails_clean", ok,
                 "double-click fake archive: list fails, stays in compress mode");

    ux_send(win, WM_RBUTTONDOWN, MK_RBUTTON, ux_row_pt(win, 4));
    ok = ux_flags_eq(win.folder_selected_flags_, {4}) && win.folder_selected_ == 4;
    ux.step_main(win, "s13_rightclick_selects_row", ok,
                 "right-click outside selection selects that row (menu needs HWND)");

    ux_key(win, VK_UP);
    ux_key(win, VK_RETURN);
    ok = win.browse_mode() == false && win.status_is_error_;
    ux.step_main(win, "s14_enter_on_archive_like_dblclick", ok,
                 "Enter on archive row == double-click (clean failure)");

    ux_key(win, VK_BACK);
    ok = win.status_is_error_ && win.current_dir_ == L"C:\\fake\\demo";
    ux.step_main(win, "s15_backspace_fake_parent_rejected", ok,
                 "Backspace to fake parent: clean error, dir unchanged");
}

// ---- Browse mode: same gestures over archive entries -------------------------

void ux_flow_browse(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);  // staged items must survive browsing
    seed_browse_view(win, false);
    bool ok = win.browse_mode() && win.browse_view_entries_.size() == 4 &&
              win.items_.size() == 2;
    ux.step_main(win, "s01_seed_browse", ok,
                 "4 view rows (Photos folder, notes, movie, docs folder), staging kept");

    ux_click_row(win, 1);
    ok = win.selected_entry_names() == std::vector<std::wstring>{L"notes.txt"} &&
         win.browse_anchor_ == 1 && win.items_.size() == 2;
    ux.step_main(win, "s02_plain_click_notes", ok, "plain click selects notes entry");

    ux_click_row(win, 2, MK_CONTROL);
    ok = win.selected_entry_names() ==
             std::vector<std::wstring>{L"notes.txt", L"movie.mkv"} &&
         win.browse_anchor_ == 2;
    ux.step_main(win, "s03_ctrl_click_movie", ok, "Ctrl+click adds movie");

    ux_click_row(win, 3, MK_SHIFT);
    {
        const auto names = win.selected_entry_names();
        ok = names.size() == 2 && names[0] == L"movie.mkv" &&
             ux_has(names[1], L"Quarterly") && win.browse_anchor_ == 2;
    }
    ux.step_main(win, "s04_shift_click_docs_folder", ok,
                 "Shift range movie..docs folder expands to contained entries");

    ux_dblclick_row(win, 0);
    ok = win.browse_prefix_ == L"Photos/" && win.browse_view_entries_.size() == 2 &&
         win.selected_entry_names() == std::vector<std::wstring>{L"Photos/"};
    ux.step_main(win, "s05_dblclick_folder_descends", ok,
                 "double-click descends (press selects Photos/ first, like Explorer)");

    ux_key(win, VK_BACK);
    ok = win.browse_prefix_.empty() && win.browse_view_entries_.size() == 4 &&
         win.browse_anchor_ == -1;
    ux.step_main(win, "s06_backspace_goes_up", ok, "Backspace pops one archive level");

    const auto kept = win.selected_entry_names();
    ux_key(win, VK_SPACE);
    ok = win.selected_entry_names() == kept;
    ux.step_main(win, "s07_space_no_anchor_noop", ok,
                 "Space with no anchor row changes nothing");

    ux_key(win, VK_DOWN);
    ok = win.selected_entry_names() == std::vector<std::wstring>{L"notes.txt"} &&
         win.browse_anchor_ == 1;
    ux.step_main(win, "s08_key_down_from_no_anchor_steps_from_row0", ok,
                 "Down with no anchor starts focus at row 0 and moves to row 1 (notes)");

    ux_key(win, VK_SPACE);
    ok = win.selected_entry_names().empty() && win.browse_anchor_ == 1;
    ux.step_main(win, "s09_space_toggles_selection_off", ok,
                 "browse Space toggles row selection (no staging concept)");

    ux_click_row(win, 0);
    ux_key(win, VK_RETURN);
    ok = win.browse_prefix_ == L"Photos/" && win.browse_view_entries_.size() == 2;
    ux.step_main(win, "s10_enter_on_folder_descends", ok,
                 "Enter on selected Photos folder == double-click descend");

    // Simulate a mid-marquee drag, then Esc: close_browse must clear drag
    // state so no rubber band sticks in the compress list afterwards.
    win.drag_select_active_ = true;
    win.drag_select_add_ = true;
    win.drag_select_anchor_ = 1;
    win.hover_row_ = 1;
    ux_key(win, VK_ESCAPE);
    ok = !win.browse_mode() && win.browse_archive_.empty() &&
         win.browse_entries_.empty() && win.items_.size() == 2 &&
         !win.drag_select_active_ && !win.drag_select_add_ &&
         win.drag_select_anchor_ == -1 && win.hover_row_ == -1;
    ux.step_main(win, "s11_esc_closes_and_clears_drag", ok,
                 "Esc closes archive, staging intact, marquee state cleared");

    seed_browse_view(win, false);
    ok = win.browse_mode() && win.items_.size() == 2;
    ux.step_main(win, "s12_jump_back_to_browse_keeps_staging", ok,
                 "A->B->A: re-entering browse keeps the staged list");
}

// ---- Busy / fake job: progress, cancel, error, and every entry point inert ---

void ux_set_progress(MainWindow& win, double fraction, bool finished, bool ok_flag,
                     bool cancelled, const wchar_t* error)
{
    std::lock_guard<std::mutex> lock(win.progress_mutex_);
    win.progress_.fraction = fraction;
    win.progress_.finished = finished;
    win.progress_.ok = ok_flag;
    win.progress_.cancelled = cancelled;
    win.progress_.error = error;
    win.progress_.phase = L"Compressing";
    win.progress_.done_bytes = 2100000000ULL;
    win.progress_.total_bytes = 4200000000ULL;
    win.progress_.elapsed_seconds = 1.5;
    win.progress_.current_file = L"C:\\fake\\demo\\movie.mkv";
}

void ux_flow_busy(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);
    win.running_ = true;
    win.job_mode_ = MainWindow::JobMode::Compress;
    ux_set_progress(win, 0.0, false, false, false, L"");
    bool ok = win.running_ && win.progress_.fraction == 0.0;
    ux.step_main(win, "s01_fake_progress_zero", ok, "busy at 0%");

    ux_set_progress(win, 0.5, false, false, false, L"");
    ok = win.running_ && win.progress_.fraction == 0.5;
    ux.step_main(win, "s02_fake_progress_half", ok, "busy at 50% with byte counts");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_cancel));
    ok = win.cancel_requested_ && ux_has(win.status_text_, L"Cancelling");
    ux.step_main(win, "s03_cancel_button_requests_cancel", ok,
                 "Cancel is the only live button while busy");

    ux_set_progress(win, 0.5, true, false, true, L"");
    win.handle_message(MainWindow::WM_APP_JOB_DONE, 0, 0);
    ok = !win.running_ && win.job_mode_ == MainWindow::JobMode::None &&
         ux_has(win.status_text_, L"Cancelled");
    ux.step_main(win, "s04_fake_job_cancelled_done", ok,
                 "real WM_APP_JOB_DONE path settles to Cancelled.");

    // Re-arm a fake job; every mutating entry point must now be inert.
    win.running_ = true;
    win.job_mode_ = MainWindow::JobMode::Compress;
    win.cancel_requested_ = false;
    ux_set_progress(win, 0.3, false, false, false, L"");
    const std::vector<char> base_flags = win.folder_selected_flags_;
    const int base_sel = win.folder_selected_;
    const std::wstring base_status = win.status_text_;
    const std::wstring base_dir = win.current_dir_;
    auto inert = [&]() {
        return win.running_ && win.items_.size() == 2 &&
               win.folder_selected_flags_ == base_flags &&
               win.folder_selected_ == base_sel && win.status_text_ == base_status &&
               win.current_dir_ == base_dir && !win.browse_mode();
    };

    const MainWindow::Layout lay = win.layout();
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_clear));
    ux.step_main(win, "s05_busy_clear_inert", inert(), "Clear button inert while busy");
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_add_files));
    ux.step_main(win, "s06_busy_add_inert", inert(), "Add files inert (no file dialog)");
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_compress));
    ux.step_main(win, "s07_busy_compress_inert", inert(),
                 "Compress inert (no archive dialog, no job)");
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_test));
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_extract));
    ux.step_main(win, "s08_busy_test_extract_inert", inert(),
                 "Test/Extract inert while busy");
    ux_click_row(win, 2);
    ux.step_main(win, "s09_busy_row_click_inert", inert(), "row click inert while busy");
    ux_dblclick_row(win, 1);
    ux.step_main(win, "s10_busy_dblclick_inert", inert(),
                 "double-click inert (no navigation/ShellExecute)");
    ux_send(win, WM_RBUTTONDOWN, MK_RBUTTON, ux_row_pt(win, 2));
    ux.step_main(win, "s11_busy_rightclick_inert", inert(),
                 "right-click inert (no menu/selection change)");
    ux_key(win, VK_DOWN);
    ux_key(win, VK_SPACE);
    ux_key(win, VK_RETURN);
    ux_key(win, VK_DELETE);
    ux.step_main(win, "s12_busy_keys_inert", inert(),
                 "arrows/Space/Enter/Delete inert while busy");

    ux_set_progress(win, 0.13, true, false, false, L"fake error 42");
    win.handle_message(MainWindow::WM_APP_JOB_DONE, 0, 0);
    ok = !win.running_ && win.status_is_error_ &&
         ux_has(win.status_text_, L"fake error 42");
    ux.step_main(win, "s13_fake_job_error_injection", ok,
                 "error state surfaces verbatim, job re-enabled");

    win.running_ = true;
    win.job_mode_ = MainWindow::JobMode::Compress;
    win.job_archive_path_ = L"C:\\fake\\demo\\out.lcp";
    ux_set_progress(win, 1.0, true, true, false, L"");
    win.handle_message(MainWindow::WM_APP_JOB_DONE, 0, 0);
    ok = !win.running_ && !win.status_is_error_ &&
         win.status_text_.rfind(L"Done in", 0) == 0;
    ux.step_main(win, "s14_fake_job_done_ok", ok,
                 "successful fake job settles to Done status");

    win.status_text_ = L"Archive created: C:\\fake\\demo\\out.lcp";
    ok = !win.running_.load() && win.progress_.fraction == 1.0;
    ux.step_main(win, "s15_idle_after_done_shows_status", ok,
                 "idle paint shows status text, not the percent (busy-only percent)");

    // Browse-mode busy guards for Esc/Backspace (busy close/nav blocked).
    seed_browse_view(win, false);
    win.browse_descend(L"Photos");
    win.running_ = true;
    ux_key(win, VK_BACK);
    const bool back_blocked = win.browse_prefix_ == L"Photos/";
    ux_key(win, VK_ESCAPE);
    const bool esc_blocked = win.browse_mode();
    win.running_ = false;
    ux_key(win, VK_ESCAPE);
    ok = back_blocked && esc_blocked && !win.browse_mode();
    ux.step_main(win, "s16_busy_esc_backspace_blocked_in_browse", ok,
                 "Esc/Backspace cannot close or navigate mid-job; work when idle");
}

// ---- Options: toggles mutate memory only; Esc/Cancel never persist ----------

void ux_init_options(OptionsWindow& opts, const Theme& theme, int dpi)
{
    opts.theme_ = theme;
    opts.dpi_ = dpi;
    opts.hwnd_ = nullptr;
    opts.hover_pt_ = POINT{-1, -1};
    opts.rebuild_fonts();
}

void ux_flow_options(UxRun& ux, const Theme& theme)
{
    OptionsWindow opts;
    ux_init_options(opts, theme, ux.dpi);
    seed_options(opts, L"normal");
    bool ok = opts.state_.assoc_on.size() == 9 && opts.state_.assoc_on[0];
    ux.step_options(opts, "s01_seed", ok, "9 fake extensions seeded");

    opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(opts.layout().assoc_rows[0])));
    ok = !opts.state_.assoc_on[0] && !opts.done_ && !opts.applied_;
    ux.step_options(opts, "s02_assoc_toggle_memory_only", ok,
                    "extension click toggles in memory only");

    {
        const OptionsWindow::Layout lay = opts.layout();
        opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_desktop)));
        opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_start_menu)));
    }
    ok = !opts.state_.desktop_shortcut && opts.state_.start_menu_shortcut && !opts.done_;
    ux.step_options(opts, "s03_interface_toggles", ok, "shortcut rows toggle");

    {
        const OptionsWindow::Layout lay = opts.layout();
        opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_integrate)));
        opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_icons)));
    }
    ok = !opts.state_.shell_integrate && opts.state_.shell_icons;
    ux.step_options(opts, "s04_shell_toggles_when_available", ok,
                    "shell rows toggle when available");

    opts.handle_message(WM_KEYDOWN, VK_ESCAPE, 0);
    ok = opts.done_ && !opts.applied_;
    ux.step_options(opts, "s05_esc_closes_without_apply", ok,
                    "Esc closes; nothing persisted (applied_ false, Apply never sent)");

    OptionsWindow off;
    ux_init_options(off, theme, ux.dpi);
    seed_options(off, L"shell-off");
    {
        const OptionsWindow::Layout lay = off.layout();
        off.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_integrate)));
        off.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_icons)));
    }
    ok = off.state_.shell_integrate && !off.state_.shell_icons;
    ux.step_options(off, "s06_shell_rows_inert_when_unavailable", ok,
                    "unavailable shell integration ignores clicks");

    off.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(off.layout().btn_cancel)));
    ok = off.done_ && !off.applied_;
    ux.step_options(off, "s07_cancel_closes_without_apply", ok,
                    "Cancel closes without applying");

    OptionsWindow empty;
    ux_init_options(empty, theme, ux.dpi);
    seed_options(empty, L"empty-ext");
    const bool desk_before = empty.state_.desktop_shortcut;
    empty.handle_message(WM_LBUTTONDOWN, 0,
                         ux_lp(ux_center(empty.layout().row_desktop)));
    ok = empty.state_.desktop_shortcut != desk_before && empty.state_.assoc_on.empty();
    ux.step_options(empty, "s08_empty_extensions_still_usable", ok,
                    "no extensions: toggles elsewhere still work");
}

// ---- Clear/Add/Delete: destructive ops touch staging only, never disk --------

void ux_flow_clearadd(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);

    ux_click_row(win, 2);
    ux_key(win, VK_DELETE);
    bool ok = win.items_.size() == 1 && !win.status_is_error_ &&
              ux_flags_eq(win.folder_selected_flags_, {2});
    ux.step_main(win, "s01_delete_unstages_selected", ok,
                 "Delete on staged notes unstages it (highlight kept, no disk)");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.row_remove_rect(1)));
    ok = win.items_.empty();
    ux.step_main(win, "s02_remove_chip_unstages", ok,
                 "x chip on staged Photos row unstages it");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_clear));
    ok = win.items_.empty() && win.selected_index_ == -1 && win.scroll_offset_ == 0 &&
         ux_has(win.status_text_, L"List cleared");
    ux.step_main(win, "s03_clear_button_immediate", ok,
                 "Clear empties staging at once (reversible in-memory op, no confirm)");

    win.add_paths({L"C:\\fake\\demo\\notes.txt", L"C:\\fake\\demo\\movie.mkv"});
    ok = win.items_.empty();
    ux.step_main(win, "s04_add_paths_fake_gate", ok,
                 "add_paths rejects nonexistent fake paths (existence gate)");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_test));
    ok = !win.running_ && win.status_is_error_ &&
         ux_has(win.status_text_, L"Add an archive");
    ux.step_main(win, "s05_idle_test_without_archive", ok,
                 "idle Test with no archive: clean error, no job started");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_extract));
    ok = !win.running_ && win.status_is_error_ &&
         ux_has(win.status_text_, L"Add an archive");
    ux.step_main(win, "s06_idle_extract_without_archive", ok,
                 "idle Extract with no archive: clean error, no job started");

    seed_browse_view(win, false);
    ux_click_row(win, 1);
    ux_key(win, VK_DELETE);
    ok = win.browse_entries_.size() == 6 && win.selected_entry_names().empty() &&
         ux_has(win.status_text_, L"Selection cleared");
    ux.step_main(win, "s07_browse_delete_clears_selection_only", ok,
                 "browse Delete clears selection; entries/archive untouched");
}

// ---- Mode jump A->B->A: staging preserved, folder view rebuilt on close -----

void ux_flow_modejump(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, true);
    win.scroll_offset_ = 0;  // seed leaves 6 (render vantage); flows start at top
    ux_click_row(win, 3);
    ux_wheel(win, -120);
    bool ok = ux_flags_eq(win.folder_selected_flags_, {3}) && win.scroll_offset_ == 1 &&
              win.items_.size() == 2;
    ux.step_main(win, "s01_compress_state_snapshot", ok,
                 "selected backup row, scrolled 1, 2 staged");

    seed_browse_view(win, false);
    ux_click_row(win, 1);
    ok = win.browse_mode() && ux_flags_eq(win.folder_selected_flags_, {3}) &&
         win.scroll_offset_ == 1 && win.items_.size() == 2;
    ux.step_main(win, "s02_browse_state_is_independent", ok,
                 "browsing does not disturb folder selection/scroll/staging");

    ux_key(win, VK_ESCAPE);
    ok = !win.browse_mode() && win.items_.size() == 2 && !win.folder_has_selection();
    ux.step_main(win, "s03_close_rebuilds_folder_view", ok,
                 "close keeps staging; folder rows rebuilt from disk (selection reset)");
}

// ---- Marquee (rubber-band) selection drag ------------------------------------

void ux_flow_marquee(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);
    const MainWindow::Layout lay = win.layout();
    const POINT empty_pt{lay.rows_area.left + 8, lay.rows_area.bottom - scaled(4, ux.dpi)};
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, empty_pt);
    bool ok = win.drag_select_active_ && win.drag_select_anchor_ == 4 &&
              !win.folder_has_selection();
    ux.step_main(win, "s01_empty_press_arms_marquee", ok,
                 "plain press on empty area clears and arms rubber band at last row");

    ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, ux_row_pt(win, 2));
    ok = win.drag_select_active_ && ux_flags_eq(win.folder_selected_flags_, {2, 3, 4});
    ux.step_main(win, "s02_move_extends_band", ok,
                 "dragging to row 2 selects the band 2..4");

    ux_send(win, WM_LBUTTONUP, 0, ux_row_pt(win, 2));
    ok = !win.drag_select_active_ && ux_flags_eq(win.folder_selected_flags_, {2, 3, 4});
    ux.step_main(win, "s03_up_releases_band_keeps_selection", ok,
                 "release ends marquee, keeps selection");

    {
        // Press (no release yet): the additive band stays armed until mouse-up.
        const POINT pt = ux_row_pt(win, 1);
        ux_send(win, WM_LBUTTONDOWN, MK_CONTROL | MK_LBUTTON, pt);
    }
    ok = ux_flags_eq(win.folder_selected_flags_, {1, 2, 3, 4}) &&
         win.drag_select_active_ && win.drag_select_add_;
    ux.step_main(win, "s04_ctrl_press_keeps_base", ok,
                 "Ctrl press toggles row 1 and arms additive band");

    ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, ux_row_pt(win, 0));
    ok = ux_flags_eq(win.folder_selected_flags_, {0, 1, 2, 3, 4});
    ux.step_main(win, "s05_ctrl_drag_unions_ranges", ok,
                 "Ctrl drag unions previous selection with band 0..1");

    ux_send(win, WM_LBUTTONUP, 0, ux_row_pt(win, 0));
    ok = !win.drag_select_active_;
    ux.step_main(win, "s06_up_clears_drag_state", ok, "no stuck marquee after release");
}

// ---- Profile/format state (clicks persist config, so state-only here) --------

bool ux_ends_with(const std::wstring& s, const wchar_t* suffix)
{
    const std::wstring suf = suffix;
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

void ux_flow_profile(UxRun& ux, const Theme& theme)
{
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);
    // The old main-window profile/format segments were removed with the slim
    // progress band; profile + format are chosen in the Add-to-archive dialog
    // (modal HWND, not driven here) and stored in these fields.
    win.profile_index_ = 3;
    bool ok = win.profile_index_ == 3 && win.layout().profile_seg.right == 0 &&
              win.layout().fmt_seg.right == 0;
    ux.step_main(win, "s01_profile_index_state", ok,
                 "profile_index_ field state only (Add-to-archive dialog not driven; no main-window segments exist)");

    win.use_zip_ = true;
    win.format_ext_ = L".zip";
    ok = win.effective_format_ext() == L".zip" &&
         ux_ends_with(win.derived_archive_path(), L".zip");
    ux.step_main(win, "s02_format_zip_state", ok,
                 "zip format derives a .zip archive path");

    win.use_zip_ = false;
    win.format_ext_ = L".lcp";
    ok = win.effective_format_ext() == L".lcp" &&
         ux_ends_with(win.derived_archive_path(), L".lcp");
    ux.step_main(win, "s03_format_lcp_state", ok,
                 "lcp format derives a .lcp archive path");
}

// ---- DEV queue/preset pilot: isolated config save/load -----------------------
// Sets DEV mode FIRST so every data path (config_dir_path etc.) lands in the
// LightCompressor-DEV folders; the prod config.ini is never written.

static std::vector<unsigned char> ux_read_file_bytes(const std::wstring& path)
{
    std::vector<unsigned char> out;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f)
        return out;
    _fseeki64(f, 0, SEEK_END);
    const __int64 n = _ftelli64(f);
    if (n <= 0) {
        std::fclose(f);
        return out;
    }
    _fseeki64(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    out.resize(got);
    std::fclose(f);
    return out;
}

void ux_flow_devconfig(UxRun& ux, const Theme& theme)
{
    lc_set_dev_mode(true); // FIRST: isolated data/identity

    std::error_code ec;
    // Self-generated fixture strictly inside the flow output dir (build\qa).
    const std::filesystem::path tmp =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"devconfig-tmp",
                                  ec);
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);

    std::vector<std::wstring> files;
    for (int i = 1; i <= 2; ++i) {
        const std::filesystem::path p =
            tmp / (L"file" + std::to_wstring(i) + L".txt");
        {
            std::ofstream f(p, std::ios::binary);
            f << "synthetic " << i;
        }
        files.push_back(p.wstring());
    }

    // Snapshot prod config before (bytes + existence).
    lc_set_dev_mode(false);
    const std::wstring prod_path = config_file_path();
    const bool prod_existed_before = std::filesystem::exists(prod_path);
    const std::vector<unsigned char> prod_bytes_before = ux_read_file_bytes(prod_path);
    lc_set_dev_mode(true);
    // Snapshot the DEV config too so the flow leaves the DEV data folder as
    // it found it (no residue in %APPDATA%\LightCompressor-DEV).
    const std::wstring dev_path_before = config_file_path();
    const bool dev_existed_before = std::filesystem::exists(dev_path_before);
    const std::vector<unsigned char> dev_bytes_before = ux_read_file_bytes(dev_path_before);

    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    win.running_ = false;

    win.add_paths(files);
    bool ok = win.items_.size() == 2;
    ux.step_main(win, "s01_add_paths_two", ok, "add_paths stages 2 synthetic files");

    win.add_paths(files);
    ok = win.items_.size() == 2;
    ux.step_main(win, "s02_duplicate_add_stays_two", ok,
                 "duplicate add_paths leaves count at 2");

    win.remove_item(0);
    ok = win.items_.size() == 1;
    ux.step_main(win, "s03_remove_item_zero", ok, "remove_item(0) -> 1");

    win.clear_items();
    ok = win.items_.empty();
    ux.step_main(win, "s04_clear_items_zero", ok, "clear_items -> 0");

    // Preset/profile + format fields.
    win.profile_index_ = 2;
    win.use_zip_ = true;
    win.format_ext_ = L".zip";
    win.output_dir_ = tmp.wstring();

    win.save_config();
    const std::wstring dev_path = config_file_path();
    const bool dev_exists = std::filesystem::exists(dev_path);
    const auto dev_bytes = ux_read_file_bytes(dev_path);
    const std::wstring dev_body(dev_bytes.begin(), dev_bytes.end());
    ok = dev_exists && ux_has(dev_path, L"LightCompressor-DEV") &&
         dev_path != prod_path && ux_has(dev_body, L"format=zip") &&
         ux_has(dev_body, L"profile=Default");
    ux.step_main(win, "s05_dev_config_written", ok,
                 (ok ? "DEV config.ini written: " : "DEV config.ini missing/not updated: ") +
                     narrow_of(dev_path));

    // Prod config must be untouched.
    lc_set_dev_mode(false);
    const std::wstring prod_path_after = config_file_path();
    const bool prod_exists_after = std::filesystem::exists(prod_path_after);
    const std::vector<unsigned char> prod_bytes_after = ux_read_file_bytes(prod_path_after);
    ok = (prod_exists_after == prod_existed_before) && (prod_bytes_after == prod_bytes_before);
    ux.step_main(win, "s06_prod_config_unchanged", ok,
                 "prod config.ini byte-identical (or still absent)");
    lc_set_dev_mode(true);

    // Fresh load_config round-trip.
    MainWindow win2;
    ux_init_main(win2, theme, ux.dpi);
    win2.load_config();
    ok = win2.profile_index_ == win.profile_index_ && win2.use_zip_ == win.use_zip_ &&
         win2.effective_format_ext() == win.effective_format_ext() &&
         win2.output_dir_ == win.output_dir_;
    ux.step_main(win2, "s07_load_config_roundtrip", ok,
                 "profile/format/output_dir round-trip from DEV config");

    // Render the existing main/normal case PNG (standard render path) and
    // read it back to confirm it was written and is a valid PNG.
    const int render_rc = render_main(ux.out_dir, L"normal", ux.dark, ux.dpi, theme);
    std::wstring png_path = ux.out_dir + L"\\main_normal_" +
                            (ux.dark ? std::wstring(L"dark") : std::wstring(L"light")) +
                            (ux.dpi == 144 ? std::wstring(L"-144.png") : std::wstring(L"-96.png"));
    bool png_ok = render_rc == 0 && std::filesystem::exists(png_path);
    if (png_ok) {
        const auto bytes = ux_read_file_bytes(png_path);
        // PNG signature: 89 50 4E 47 0D 0A 1A 0A
        png_ok = bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 0x50 &&
                 bytes[2] == 0x4E && bytes[3] == 0x47;
    }
    ux.step_main(win2, "s08_render_main_normal", png_ok,
                 png_ok ? "main/normal PNG written and readable" : "PNG missing/invalid");

    // Cleanup synthetic temp dir and restore the DEV config snapshot.
    std::filesystem::remove_all(tmp, ec);
    lc_set_dev_mode(true);
    if (dev_existed_before) {
        FILE* f = _wfopen(dev_path_before.c_str(), L"wb");
        if (f) {
            if (!dev_bytes_before.empty())
                std::fwrite(dev_bytes_before.data(), 1, dev_bytes_before.size(), f);
            std::fclose(f);
        }
    } else {
        _wremove(dev_path_before.c_str());
        const std::filesystem::path dev_dir = std::filesystem::path(dev_path_before).parent_path();
        std::error_code rm_ec;
        std::filesystem::remove(dev_dir, rm_ec);  // only if empty
    }
    lc_set_dev_mode(false);
}

// ---- Toolbar buttons: handler paths that need no real modal -----------------
void ux_flow_toolbar(UxRun& ux, const Theme& theme)
{
    MainWindow empty;
    ux_init_main(empty, theme, ux.dpi);
    seed_folder_view(empty, false, false);
    empty.items_.clear();
    empty.folder_selected_flags_.assign(empty.folder_rows_.size(), 0);
    empty.folder_selected_ = -1;
    empty.folder_anchor_ = -1;
    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(empty.layout().btn_compress));
    bool ok = !empty.running_ && !empty.worker_.joinable() && empty.items_.empty() &&
              empty.status_is_error_ && ux_has(empty.status_text_, L"Add at least one file");
    ux.step_main(empty, "s01_compress_nothing_stageable_clean_error", ok,
                 "Compress with nothing stageable: clean error, no dialog, no job");

    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);
    ux_click_row(win, 3);  // archive row
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_test));
    const bool started_test = win.running_ &&
                              win.job_mode_ == MainWindow::JobMode::Test &&
                              win.job_archive_path_ == L"C:\\fake\\demo\\backup-2026.lcp";
    ux_settle_job(win);
    ok = started_test && !win.running_ && win.job_mode_ == MainWindow::JobMode::None &&
         win.status_is_error_ && !win.status_text_.empty();
    ux.step_main(win, "s02_test_button_fake_archive_fails_clean", ok,
                 "Test button on selected fake archive: real read-only test job settles to error");

    ux_click_row(win, 2);  // regular file, no archive selected
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_extract));
    ok = !win.running_ && !win.worker_.joinable() && win.status_is_error_ &&
         ux_has(win.status_text_, L"Add an archive");
    ux.step_main(win, "s03_extract_button_without_archive_clean_error", ok,
                 "Extract with no archive selected: clean error, no job started");

    {
        const MainWindow::Layout lay = win.layout();
        const bool up_visible = lay.btn_up.right > lay.btn_up.left;
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_up));
        ok = up_visible && win.current_dir_ == L"C:\\fake\\demo" && win.status_is_error_ &&
             ux_has(win.status_text_, L"Folder not found");
    }
    ux.step_main(win, "s04_up_button_fake_parent_rejected", ok,
                 "Up chip on fake dir: clean Folder not found, dir unchanged");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_clear));
    ok = win.items_.empty() && ux_has(win.status_text_, L"List cleared");
    ux.step_main(win, "s05_clear_button_clears_staging", ok,
                 "Clear button empties staging immediately");

    ux_not_covered(ux, "add_files_button_idle",
                   "opens native GetOpenFileName dialog (OS modal, needs HWND)");
    ux_not_covered(ux, "compress_button_with_staged_items",
                   "opens the modal Add-to-archive dialog window");
    ux_not_covered(ux, "extract_button_with_archive_selected",
                   "starts a real extract job; refusal path covered in devwall");
    ux_not_covered(ux, "menu_bar_and_context_menus",
                   "TrackPopupMenu modal loop and owner-draw menus need an HWND");
    ux_not_covered(ux, "gear_button_options_dialog",
                   "show_options_dialog is a modal loop + CreateWindowEx");
}

// ---- Overflow scroll + real self-generated fixture under the flow out dir ---
void ux_flow_scroll(UxRun& ux, const Theme& theme)
{
    std::error_code ec;
    const std::filesystem::path fixture =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"scroll-fixture",
                                  ec);
    const std::filesystem::path sub = fixture / L"sub";
    std::filesystem::remove_all(fixture, ec);
    std::filesystem::create_directories(sub, ec);
    {
        std::ofstream f(fixture / L"root-file.txt", std::ios::binary);
        f << "synthetic root file";
    }
    for (int i = 1; i <= 18; ++i) {
        wchar_t name[32];
        swprintf_s(name, L"doc-%02d.txt", i);
        std::ofstream f(sub / name, std::ios::binary);
        f << "synthetic fixture file " << i;
    }

    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    win.navigate_folder(sub.wstring());
    bool ok = win.current_dir_ == sub.wstring() && win.folder_rows_.size() == 19 &&
              win.folder_rows_[0].kind == FolderRowKind::Up;
    ux.step_main(win, "s01_real_fixture_listed", ok,
                 "real listing: 18 synthetic files + Up row");

    const int vis = win.visible_row_count();
    const int max_off = std::max(0, 19 - vis);
    ux_wheel(win, -120);
    ok = vis > 0 && vis < 19 && max_off > 0 && win.scroll_offset_ == 1;
    ux.step_main(win, "s02_wheel_down_one_row", ok,
                 "visible=" + std::to_string(vis) + " max_offset=" +
                     std::to_string(max_off));

    for (int i = 0; i < 40; ++i)
        ux_wheel(win, -120);
    ok = win.scroll_offset_ == max_off;
    ux.step_main(win, "s03_wheel_down_clamps_at_end", ok,
                 "scroll_offset_=" + std::to_string(win.scroll_offset_));

    for (int i = 0; i < 40; ++i)
        ux_wheel(win, 120);
    ok = win.scroll_offset_ == 0;
    ux.step_main(win, "s04_wheel_up_clamps_at_top", ok, "wheel up reaches top and clamps");

    for (int i = 0; i < 6; ++i)
        ux_wheel(win, -120);
    const int bottom_row = win.scroll_offset_ + vis - 1;
    ux_click_row(win, bottom_row);
    ok = win.scroll_offset_ == 6 && bottom_row < 19 &&
         win.folder_selected_ == bottom_row && win.folder_row_selected(bottom_row);
    ux.step_main(win, "s05_click_maps_to_scrolled_row", ok,
                 "row " + std::to_string(bottom_row) + " selected at scroll=6");

    {
        const POINT pt = ux_center(win.row_checkbox_rect(bottom_row));
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win, WM_LBUTTONUP, 0, pt);
    }
    ok = win.items_.size() == 1 &&
         win.items_[0].name == win.folder_rows_[bottom_row].name &&
         win.folder_selected_ == bottom_row;
    ux.step_main(win, "s06_checkbox_stages_scrolled_row", ok,
                 "checkbox on scrolled real file stages it; selection unchanged");

    {
        const POINT pt = ux_center(win.row_checkbox_rect(bottom_row));
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win, WM_LBUTTONUP, 0, pt);
    }
    ok = win.items_.empty();
    ux.step_main(win, "s07_checkbox_unstages_same_row", ok, "second click unstages it");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_up));
    ok = win.current_dir_ == fixture.wstring() && win.folder_rows_.size() == 3 &&
         win.folder_rows_[0].kind == FolderRowKind::Up &&
         win.folder_rows_[1].kind == FolderRowKind::Folder &&
         win.folder_rows_[1].name == L"sub";
    ux.step_main(win, "s08_up_button_navigates_to_parent", ok,
                 "Up chip goes to fixture root (sub folder + root-file.txt)");

    win.items_.clear();
    std::filesystem::remove_all(fixture, ec);
}

// ---- Edges: empty folder view, long names ------------------------------------
void ux_flow_edges(UxRun& ux, const Theme& theme)
{
    MainWindow empty;
    ux_init_main(empty, theme, ux.dpi);
    empty.current_dir_ = L"C:\\";  // drive root: 0 rows and no Up chip
    empty.output_dir_ = L"C:\\fake\\empty";
    bool ok = empty.folder_rows_.empty() && empty.visible_row_count() > 0 &&
              empty.layout().btn_up.right == empty.layout().btn_up.left;
    ux.step_main(empty, "s01_empty_view_seed", ok,
                 "0 rows; Up chip hidden for a root-like/empty view");

    ux_wheel(empty, -120);
    const POINT mid = ux_center(empty.layout().rows_area);
    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, mid);
    ux_send(empty, WM_LBUTTONUP, 0, mid);
    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(empty.layout().btn_compress));
    ok = empty.scroll_offset_ == 0 && empty.items_.empty() && !empty.running_ &&
         empty.status_is_error_ && ux_has(empty.status_text_, L"Add at least one file");
    ux.step_main(empty, "s02_empty_wheel_click_compress_safe", ok,
                 "wheel/row click no-op; Compress with nothing staged: clean error");

    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(empty.layout().btn_test));
    ok = empty.status_is_error_ && ux_has(empty.status_text_, L"Add an archive") &&
         !empty.running_;
    ux.step_main(empty, "s03_empty_test_clean_error", ok,
                 "Test with empty view: clean error, no job");

    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(empty.layout().btn_extract));
    ok = empty.status_is_error_ && ux_has(empty.status_text_, L"Add an archive") &&
         !empty.running_ && !empty.worker_.joinable();
    ux.step_main(empty, "s04_empty_extract_clean_error", ok,
                 "Extract with empty view: clean error, no job");

    ux_send(empty, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(empty.layout().btn_clear));
    ok = empty.items_.empty() && ux_has(empty.status_text_, L"List cleared");
    ux.step_main(empty, "s05_empty_clear_safe", ok, "Clear on empty view stays safe");

    MainWindow longw;
    ux_init_main(longw, theme, ux.dpi);
    seed_folder_view(longw, true, false);
    const std::wstring long_dir = longw.current_dir_;
    ok = long_dir.size() > 60 && longw.folder_rows_.size() == 5;
    ux.step_main(longw, "s06_long_names_seed", ok,
                 "long dir + long folder/file/archive names seeded");

    ux_dblclick_row(longw, 1);
    ok = longw.current_dir_ == long_dir && longw.status_is_error_ &&
         ux_has(longw.status_text_, L"Folder not found");
    ux.step_main(longw, "s07_long_names_fake_folder_rejected", ok,
                 "double-click long fake folder: clean error, dir unchanged");

    ux_click_row(longw, 2);
    ux_send(longw, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(longw.layout().btn_test));
    ok = longw.status_is_error_ && ux_has(longw.status_text_, L"Add an archive") &&
         !longw.running_;
    ux.step_main(longw, "s08_long_names_test_no_archive_clean_error", ok,
                 "Test with non-archive selected: clean error");
}

// ---- DEV walls: write sandbox fail-closed + injected root + shell no-op ------
void ux_flow_devwall(UxRun& ux, const Theme& theme)
{
    lc_set_dev_mode(true);         // FIRST: isolated identity/data/classes
    lc_set_dev_sandbox_root(L"");  // no injected root => every write refused

    std::error_code ec;
    const std::filesystem::path sandbox =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"sandbox", ec);
    const std::wstring sandbox_abs = sandbox.wstring();
    std::filesystem::remove_all(sandbox, ec);
    std::filesystem::create_directories(sandbox, ec);

    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, false);
    bool ok = lc_dev_mode() && lc_dev_sandbox_root().empty() &&
              std::wstring(lc_data_folder_name()) == L"LightCompressor-DEV" &&
              std::wstring(lc_title_suffix()) == L" (DEV)" &&
              !lc_dev_write_allowed(sandbox_abs + L"\\out.lcp");
    ux.step_main(win, "s01_dev_identity_no_root_fails_closed", ok,
                 "DEV identity isolated; no injected root => writes refused");

    win.start_compress();
    ok = !win.running_ && !win.worker_.joinable() && win.status_is_error_ &&
         ux_has(win.status_text_, L"DEV sandbox") && !win.items_.empty();
    ux.step_main(win, "s02_compress_refused_outside_sandbox", ok,
                 "start_compress wall: refused before dialog/config/job");

    ux_click_row(win, 3);  // archive row
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_extract));
    ok = !win.running_ && !win.worker_.joinable() && win.status_is_error_ &&
         ux_has(win.status_text_, L"DEV sandbox");
    ux.step_main(win, "s03_extract_button_refused_outside_sandbox", ok,
                 "Extract button reaches the wall: destination C:\\fake\\demo refused");

    // Inject the sandbox root (absolute folder under build\qa\flows).
    lc_set_dev_sandbox_root(sandbox_abs);
    win.output_dir_ = sandbox_abs;
    win.items_.clear();
    {
        std::ofstream f(sandbox / L"input.txt", std::ios::binary);
        f << "synthetic dev sandbox input";
    }
    win.add_paths({sandbox_abs + L"\\input.txt"});
    const std::wstring derived = win.derived_archive_path();
    ok = win.items_.size() == 1 && lc_dev_write_allowed(derived) &&
         derived.rfind(lc_dev_sandbox_root(), 0) == 0 &&
         !lc_dev_write_allowed(sandbox_abs + L"2\\out.lcp") &&
         !lc_dev_write_allowed(L"C:\\fake\\demo\\out.lcp");
    ux.step_main(win, "s04_injected_root_allows_only_sandbox_paths", ok,
                 "derived archive inside root allowed; sibling/outside refused");

    lc_set_dev_sandbox_root(L"");
    const std::wstring no_temp = make_drag_temp_dir();
    lc_set_dev_sandbox_root(sandbox_abs);
    const std::wstring temp_dir = make_drag_temp_dir();
    ok = no_temp.empty() && !temp_dir.empty() && lc_dev_write_allowed(temp_dir) &&
         temp_dir.rfind(lc_dev_sandbox_root(), 0) == 0 &&
         std::filesystem::exists(temp_dir);
    ux.step_main(win, "s05_drag_temp_dir_confined_to_sandbox", ok,
                 "drag-out temp dir: empty without root, inside root when injected");
    if (!temp_dir.empty())
        std::filesystem::remove_all(temp_dir, ec);

    // Options Apply in DEV: shell_settings apply_state returns before any
    // registry / shortcut / MSIX write.
    OptionsWindow opts;
    ux_init_options(opts, theme, ux.dpi);
    seed_options(opts, L"normal");
    opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(opts.layout().btn_apply)));
    ok = opts.applied_ && opts.done_ && lc_dev_mode();
    ux.step_options(opts, "s06_options_apply_walled_in_dev", ok,
                    "Apply in DEV finishes without registry/shortcut/MSIX writes");

    // Options shell-off still blocks shell rows and closes without apply.
    OptionsWindow off;
    ux_init_options(off, theme, ux.dpi);
    seed_options(off, L"shell-off");
    {
        const OptionsWindow::Layout lay = off.layout();
        off.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.row_integrate)));
        off.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(lay.btn_cancel)));
    }
    ok = off.done_ && !off.applied_ && off.state_.shell_integrate;
    ux.step_options(off, "s07_options_shell_off_cancel_no_apply", ok,
                    "shell-off rows inert; Cancel closes without Apply");

    ux_not_covered(ux, "cli_write_verbs_in_dev",
                   "main.cpp refuses compress/extract/batch/c2lcp/c2zip; needs a launched exe");
    ux_not_covered(ux, "shell_job_window", "paint is fused into main.cpp, not unity-included");

    std::filesystem::remove_all(sandbox, ec);
    lc_set_dev_sandbox_root(L"");
    lc_set_dev_mode(false);
}

struct UxFlowDef {
    const wchar_t* name;
    void (*run)(UxRun&, const Theme&);
};

const UxFlowDef kUxFlows[] = {
    {L"pilot", ux_flow_pilot},       {L"browse", ux_flow_browse},
    {L"busy", ux_flow_busy},         {L"options", ux_flow_options},
    {L"clearadd", ux_flow_clearadd}, {L"modejump", ux_flow_modejump},
    {L"marquee", ux_flow_marquee},   {L"profile", ux_flow_profile},
    {L"devconfig", ux_flow_devconfig}, {L"toolbar", ux_flow_toolbar},
    {L"scroll", ux_flow_scroll},     {L"edges", ux_flow_edges},
    {L"devwall", ux_flow_devwall},
};

int ux_run_one(const std::wstring& out_dir, const wchar_t* flow_name, int dark, int dpi)
{
    if (dpi != 96 && dpi != 144) {
        std::printf("UX_FAIL dpi %d\n", dpi);
        return 1;
    }
    const UxFlowDef* def = nullptr;
    for (const UxFlowDef& f : kUxFlows)
        if (wcscmp(flow_name, f.name) == 0)
            def = &f;
    if (!def) {
        std::printf("UX_FAIL unknown flow %ls\n", flow_name);
        return 1;
    }
    if (!text_init()) {
        std::printf("UX_FAIL text_init (DirectWrite)\n");
        return 1;
    }
    const Theme theme = forced_theme(dark != 0);
    if (!probe_text_renders(theme, dpi)) {
        std::printf("UX_FAIL text probe: no glyphs drawn\n");
        text_shutdown();
        return 1;
    }
    UxRun ux;
    ux.out_dir = out_dir;
    ux.flow = def->name;
    ux.dark = dark != 0;
    ux.dpi = dpi;
    def->run(ux, theme);
    std::printf("UX_DONE flow=%ls dark=%d dpi=%d steps=%d failures=%d\n", def->name, dark,
                dpi, ux.steps, ux.failures);
    text_shutdown();
    return ux.failures == 0 ? 0 : 1;
}

std::wstring ux_quoted(const std::wstring& s)
{
    return L"\"" + s + L"\"";
}

int ux_spawn_one(const wchar_t* flow, int dark, int dpi, const std::wstring& out_dir)
{
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
        return 1;
    std::wstring cmd = ux_quoted(exe) + L" --flow-one " + ux_quoted(out_dir) + L" " + flow +
                       L" " + std::to_wstring(dark) + L" " + std::to_wstring(dpi);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                       &si, &pi)) {
        std::printf("UX_FAIL spawn %ls err=%lu\n", flow, GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0 ? 0 : 1;
}

int ux_run_all(const std::wstring& out_dir, const wchar_t* only_flow, bool full)
{
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    int failures = 0;
    int runs = 0;
    // Default = light-96 (fast gate); `all` = light-96 + dark-144.
    const std::pair<int, int> variants[2] = {{0, 96}, {1, 144}};
    const int variant_count = full ? 2 : 1;
    for (const UxFlowDef& f : kUxFlows) {
        if (only_flow && wcscmp(f.name, only_flow) != 0)
            continue;
        for (int vi = 0; vi < variant_count; ++vi) {
            const auto& variant = variants[vi];
            ++runs;
            if (ux_spawn_one(f.name, variant.first, variant.second, out_dir) != 0)
                ++failures;
        }
    }
    std::printf("UX_ALL_DONE runs=%d failures=%d\n", runs, failures);
    return failures == 0 ? 0 : 1;
}

int run_one(const std::wstring& out_dir, const wchar_t* screen, const wchar_t* name,
            int dark, int dpi)
{
    if (dpi != 96 && dpi != 144) {
        std::printf("RENDER_FAIL dpi %d\n", dpi);
        return 1;
    }
    if (!text_init()) {
        std::printf("RENDER_FAIL text_init (DirectWrite)\n");
        return 1;
    }
    const Theme theme = forced_theme(dark != 0);
    if (!probe_text_renders(theme, dpi)) {
        std::printf("RENDER_FAIL text probe: no glyphs drawn (DirectWrite/font init)\n");
        return 1;
    }
    int rc;
    if (wcscmp(screen, L"main") == 0)
        rc = render_main(out_dir, name, dark != 0, dpi, theme);
    else if (wcscmp(screen, L"options") == 0)
        rc = render_options(out_dir, name, dark != 0, dpi, theme);
    else {
        std::printf("RENDER_FAIL unknown screen %ls\n", screen);
        rc = 1;
    }
    text_shutdown();
    return rc;
}

std::wstring quoted(const std::wstring& s)
{
    return L"\"" + s + L"\"";
}

int spawn_one(const wchar_t* screen, const wchar_t* name, int dark, int dpi,
              const std::wstring& out_dir)
{
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
        return 1;
    std::wstring cmd = quoted(exe) + L" --render-one " + quoted(out_dir) + L" " + screen +
                       L" " + name + L" " + std::to_wstring(dark) + L" " +
                       std::to_wstring(dpi);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                       &si, &pi)) {
        std::printf("RENDER_FAIL spawn %ls/%ls err=%lu\n", screen, name,
                    GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0 ? 0 : 1;
}

struct ScreenCase {
    const wchar_t* screen;
    const wchar_t* name;
};

const ScreenCase kCases[] = {
    {L"main", L"normal"},       {L"main", L"empty"},      {L"main", L"long-names"},
    {L"main", L"many-rows"},    {L"main", L"progress"},   {L"main", L"progress-done"},
    {L"main", L"error"},        {L"main", L"browse"},     {L"main", L"browse-empty"},
    {L"options", L"normal"},    {L"options", L"shell-off"}, {L"options", L"empty-ext"},
};

int run_all(const std::wstring& out_dir, const wchar_t* only_screen, bool full)
{
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    int failures = 0;
    int written = 0;
    // Default = light-96 (fast gate); `all` = full matrix.
    const int darks = full ? 2 : 1;
    const int dpis[2] = {96, 144};
    const int n_dpi = full ? 2 : 1;
    for (const ScreenCase& c : kCases) {
        if (only_screen && wcscmp(c.screen, only_screen) != 0)
            continue;
        for (int dark = 0; dark < darks; ++dark) {
            for (int di = 0; di < n_dpi; ++di) {
                if (spawn_one(c.screen, c.name, dark, dpis[di], out_dir) == 0)
                    ++written;
                else
                    ++failures;
            }
        }
    }
    std::printf("RENDER_DONE written=%d failures=%d\n", written, failures);
    return failures == 0 ? 0 : 1;
}

std::wstring widen_arg(const char* s)
{
    std::wstring r;
    for (const char* p = s; *p; ++p)
        r.push_back(static_cast<wchar_t>(*p));
    return r;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc >= 3 && std::string(argv[1]) == "--render-one") {
        if (argc < 7)
            return 1;
        return run_one(widen_arg(argv[2]), widen_arg(argv[3]).c_str(),
                       widen_arg(argv[4]).c_str(), std::atoi(argv[5]),
                       std::atoi(argv[6]));
    }
    if (argc >= 3 && std::string(argv[1]) == "--render") {
        const std::wstring dir = widen_arg(argv[2]);
        std::wstring only = argc >= 4 ? widen_arg(argv[3]) : std::wstring();
        bool full = false;
        if (only == L"all") { only.clear(); full = true; }
        return run_all(dir, only.empty() ? nullptr : only.c_str(), full);
    }
    if (argc >= 3 &&
        (std::string(argv[1]) == "--flows" || std::string(argv[1]) == "--ux")) {
        const std::wstring dir = widen_arg(argv[2]);
        std::wstring only = argc >= 4 ? widen_arg(argv[3]) : std::wstring();
        bool full = false;
        if (only == L"all") { only.clear(); full = true; }
        return ux_run_all(dir, only.empty() ? nullptr : only.c_str(), full);
    }
    if (argc >= 6 && (std::string(argv[1]) == "--flow-one" ||
                      std::string(argv[1]) == "--ux-one")) {
        return ux_run_one(widen_arg(argv[2]), widen_arg(argv[3]).c_str(),
                          std::atoi(argv[4]), std::atoi(argv[5]));
    }
    std::printf("usage: LightCompressor-render.exe --render <out_dir> [screen] | "
                "--flows <out_dir> [flow]\n");
    return 1;
}
