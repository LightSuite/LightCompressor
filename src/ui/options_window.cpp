// SPDX-License-Identifier: MIT
// Options dialog: custom-painted child window in the family prompt
// composition (centered title, full-width content sections, bottom
// button group). Reads/writes shell integration state exclusively
// through lc::shellcfg (src/platform/shell_settings.h); Apply failures
// surface in the status line and never crash the dialog.
#include "options_window.h"

#include <algorithm>
#include <string>
#include <vector>

#include <objbase.h>
#include <windowsx.h>

#include "../app_identity.h"
#include "gfx.h"
#include "shell_settings.h"
#include "text.h"
#include "theme.h"

namespace {

int S(int logical, int dpi)
{
    return MulDiv(logical, dpi, 96);
}

RECT logical_rect(int dpi, int l, int t, int r, int b)
{
    return RECT{S(l, dpi), S(t, dpi), S(r, dpi), S(b, dpi)};
}

bool pt_in(const RECT& r, POINT pt)
{
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

bool ensure_com()
{
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    return hr == S_OK || hr == S_FALSE;
}

class OptionsWindow {
public:
    // Runtime class name (src/app_identity.h): DEV variant in DEV builds.
    static constexpr int kLogicalWidth = 560;

    bool create(HINSTANCE instance, HWND owner);
    void show();
    bool run_modal_loop();
    bool applied() const { return applied_; }

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint(HDC target = nullptr);  // nullptr = normal WM_PAINT path
    void rebuild_fonts();
    void close_dialog();
    void apply_changes();

    struct Layout {
        RECT title{};
        RECT assoc_header{};
        std::vector<RECT> assoc_rows;  // one per extension, grid rows
        int assoc_cols = 3;
        RECT iface_header{};
        RECT row_desktop{};
        RECT row_start_menu{};
        RECT shell_header{};
        RECT row_integrate{};
        RECT row_cascade{};
        RECT row_icons{};
        RECT shell_note{};
        RECT assoc_empty{};
        RECT status{};
        RECT btn_cancel{};
        RECT btn_apply{};
        int content_bottom = 0;  // logical y of the button row top
    };
    int logical_height() const;
    Layout layout() const;
    void draw_checkbox(const RECT& box, bool checked, bool enabled);
    RECT checkbox_rect(const RECT& row) const;

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Theme theme_;
    Canvas canvas_;
    int dpi_ = 96;

    UiFont font_title_;
    UiFont font_section_;
    UiFont font_eyebrow_;
    UiFont font_label_;
    UiFont font_small_;
    UiFont font_status_;
    UiFont font_button_;
    UiFont font_icon_;

    lc::shellcfg::OptionsState state_;
    std::wstring status_text_;
    bool status_is_error_ = false;
    bool done_ = false;
    bool applied_ = false;
    POINT hover_pt_{-1, -1};
};

int OptionsWindow::logical_height() const
{
    const int ext_count = static_cast<int>(state_.extensions.size());
    const int cols = 3;
    const int rows = ext_count > 0 ? (ext_count + cols - 1) / cols : 1;
    // header 16..72, assoc header + grid, interface, shell, status, buttons.
    int y = 88;                       // below title/subtitle
    y += 20 + 8;                      // assoc header + gap
    y += rows * 32;                   // checkbox rows
    y += 16;                          // section gap
    y += 20 + 8;                      // interface header + gap
    y += 2 * 32;                      // desktop + start menu rows
    y += 16;
    y += 20 + 8;                      // shell header + gap
    y += 3 * 32;                      // integrate + cascade + icons rows
    y += 20;                          // availability note line
    y += 12;
    y += 20;                          // status line
    y += 16;
    y += 40;                          // button row
    y += 16;                          // bottom margin
    return y;
}

OptionsWindow::Layout OptionsWindow::layout() const
{
    Layout lay{};
    lay.title = logical_rect(dpi_, 16, 16, kLogicalWidth - 16, 44);
    int y = 88;
    lay.assoc_header = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 20);
    y += 28;
    const int cols = 3;
    lay.assoc_cols = cols;
    const int col_w = (kLogicalWidth - 64 - (cols - 1) * 8) / cols;
    const int rows = state_.extensions.empty()
                         ? 1
                         : (static_cast<int>(state_.extensions.size()) + cols - 1) / cols;
    if (state_.extensions.empty())
        lay.assoc_empty = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 32);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int idx = r * cols + c;
            if (idx >= static_cast<int>(state_.extensions.size()))
                break;
            // Keep the vector indexed by extension position; layout order
            // is row-major so index == slot.
            (void)idx;
            lay.assoc_rows.push_back(logical_rect(
                dpi_, 32 + c * (col_w + 8), y + r * 32, 32 + c * (col_w + 8) + col_w,
                y + r * 32 + 32));
        }
    }
    y += rows * 32 + 16;
    lay.iface_header = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 20);
    y += 28;
    lay.row_desktop = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 32);
    y += 32;
    lay.row_start_menu = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 32);
    y += 32 + 16;
    lay.shell_header = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 20);
    y += 28;
    lay.row_integrate = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 32);
    y += 32;
    // Cascade-only menu: no cascade toggle row.
    lay.row_icons = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 32);
    y += 32;
    lay.shell_note = logical_rect(dpi_, 56, y, kLogicalWidth - 32, y + 20);
    y += 20 + 12;
    lay.status = logical_rect(dpi_, 32, y, kLogicalWidth - 32, y + 20);
    y += 20 + 16;
    lay.content_bottom = y;
    const int bw = 128;
    lay.btn_cancel = logical_rect(dpi_, kLogicalWidth - 32 - bw * 2 - 8, y,
                                  kLogicalWidth - 32 - bw - 8, y + 40);
    lay.btn_apply = logical_rect(dpi_, kLogicalWidth - 32 - bw, y,
                                 kLogicalWidth - 32, y + 40);
    return lay;
}

RECT OptionsWindow::checkbox_rect(const RECT& row) const
{
    const int size = S(18, dpi_);
    const int left = row.left + S(4, dpi_);
    const int top = row.top + (row.bottom - row.top - size) / 2;
    return RECT{left, top, left + size, top + size};
}

void OptionsWindow::draw_checkbox(const RECT& row, bool checked, bool enabled)
{
    const RECT box = checkbox_rect(row);
    const int radius = S(4, dpi_);
    if (checked && enabled) {
        canvas_.boxed(box.left, box.top, box.right, box.bottom, radius, theme_.accent,
                      theme_.accent);
        static const wchar_t kGlyphCheck[] = L"\uE73E";
        canvas_.text(font_icon_, kGlyphCheck, box, DT_CENTER | DT_VCENTER,
                     theme_.on_accent);
    } else {
        canvas_.boxed(box.left, box.top, box.right, box.bottom, radius,
                      theme_.control, theme_.border);
    }
}

bool OptionsWindow::create(HINSTANCE instance, HWND owner)
{
    owner_ = owner;
    theme_ = load_theme();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &OptionsWindow::window_proc;
    wc.hInstance = instance;
    // App icon (resource 101) like the main window class: without it the
    // title bar fell back to the generic icon.
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    // No class brush: WM_ERASEBKGND fills with the theme background, so no
    // COLOR_WINDOW cream band can show during resize/first paint.
    wc.hbrBackground = nullptr;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = lc_options_window_class_name();
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    dpi_ = owner ? static_cast<int>(GetDpiForWindow(owner)) : 96;
    if (dpi_ <= 0)
        dpi_ = 96;
    rebuild_fonts();

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    state_ = lc::shellcfg::read_state(exe);
    status_text_ = L"Changes take effect when you choose Apply.";

    const int width = S(kLogicalWidth, dpi_);
    const int height = S(logical_height(), dpi_);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT window_rect{0, 0, width, height};
    AdjustWindowRectEx(&window_rect, style, FALSE, WS_EX_DLGMODALFRAME);

    // Center on the owner window when there is one.
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    if (owner) {
        RECT owner_rect{};
        GetWindowRect(owner, &owner_rect);
        x = owner_rect.left + ((owner_rect.right - owner_rect.left) -
                               (window_rect.right - window_rect.left)) / 2;
        y = owner_rect.top + ((owner_rect.bottom - owner_rect.top) -
                              (window_rect.bottom - window_rect.top)) / 2;
    }

    const std::wstring options_title =
        std::wstring(L"LightCompressor Options") + lc_title_suffix();
    hwnd_ = CreateWindowExW(WS_EX_DLGMODALFRAME, lc_options_window_class_name(),
                            options_title.c_str(),
                            style, x, y, window_rect.right - window_rect.left,
                            window_rect.bottom - window_rect.top, owner, nullptr,
                            instance, this);
    if (!hwnd_)
        return false;
    // Pin class icons explicitly (taskbar/title bar read WM_SETICON) and
    // apply the immersive dark/light caption like the main window.
    if (wc.hIconSm)
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    if (wc.hIcon)
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    apply_window_theme(hwnd_, theme_);
    return true;
}

void OptionsWindow::rebuild_fonts()
{
    const wchar_t* display_face = L"Segoe UI Variable Display";
    const wchar_t* text_face = L"Segoe UI Variable Text";
    font_title_ = make_ui_font(20, 600, display_face, dpi_);
    font_section_ = make_ui_font(13, 600, text_face, dpi_);
    font_eyebrow_ = make_ui_font(11, 600, text_face, dpi_);
    font_label_ = make_ui_font(12, 400, text_face, dpi_);
    font_small_ = make_ui_font(11, 400, text_face, dpi_);
    font_status_ = make_ui_font(12, 600, text_face, dpi_);
    font_button_ = make_ui_font(12, 600, text_face, dpi_);
    font_icon_ = make_icon_font(12, dpi_);
}

void OptionsWindow::show()
{
    if (hwnd_) {
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
    }
}

bool OptionsWindow::run_modal_loop()
{
    if (!hwnd_)
        return false;
    if (owner_)
        EnableWindow(owner_, FALSE);
    show();
    MSG msg{};
    while (!done_) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got == 0) {
            // WM_QUIT: repost so the outer loop still exits normally.
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (got < 0)
            break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner_ && IsWindow(owner_)) {
        EnableWindow(owner_, TRUE);
        SetForegroundWindow(owner_);
    }
    return applied_;
}

void OptionsWindow::close_dialog()
{
    done_ = true;
    if (hwnd_ && IsWindow(hwnd_))
        DestroyWindow(hwnd_);
}

void OptionsWindow::apply_changes()
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring error;
    std::wstring note;
    const bool ok = lc::shellcfg::apply_state(state_, exe, error, note);
    if (!ok) {
        status_text_ = error.empty() ? L"Could not apply the settings." : error;
        status_is_error_ = true;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    applied_ = true;
    // Refresh from the service so the dialog reflects what is really on
    // disk/registry after a partial apply.
    state_ = lc::shellcfg::read_state(exe);
    if (!note.empty()) {
        // Partial/sparse success (e.g. shell registration needs Developer
        // Mode): stay open with the accent status; Apply becomes Done.
        status_text_ = note;
        status_is_error_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    close_dialog();
}

LRESULT CALLBACK OptionsWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    OptionsWindow* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<OptionsWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<OptionsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        if (!self->hwnd_)
            self->hwnd_ = hwnd;
        return self->handle_message(message, wparam, lparam);
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT OptionsWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_PAINT:
        paint();
        return 0;
    case WM_ERASEBKGND: {
        // Fill with the theme background ourselves (class brush is null):
        // returning 1 with no fill left the default cream window color.
        RECT client{};
        GetClientRect(hwnd_, &client);
        HBRUSH brush = CreateSolidBrush(theme_.bg);
        if (brush) {
            FillRect(reinterpret_cast<HDC>(wparam), &client, brush);
            DeleteObject(brush);
        }
        return 1;
    }
    case WM_SETTINGCHANGE:
        if (lparam == 0 ||
            (lparam && wcsstr(reinterpret_cast<const wchar_t*>(lparam),
                              L"ImmersiveColorSet"))) {
            theme_ = load_theme();
            apply_window_theme(hwnd_, theme_);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        break;
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (pt.x != hover_pt_.x || pt.y != hover_pt_.y) {
            hover_pt_ = pt;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const Layout lay = layout();
        if (pt_in(lay.btn_cancel, pt)) {
            close_dialog();
            return 0;
        }
        if (pt_in(lay.btn_apply, pt)) {
            if (applied_) {
                close_dialog();
            } else {
                apply_changes();
            }
            return 0;
        }
        for (size_t i = 0; i < lay.assoc_rows.size() && i < state_.assoc_on.size(); ++i) {
            if (pt_in(lay.assoc_rows[i], pt)) {
                state_.assoc_on[i] = !state_.assoc_on[i];
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        if (pt_in(lay.row_desktop, pt)) {
            state_.desktop_shortcut = !state_.desktop_shortcut;
        } else if (pt_in(lay.row_start_menu, pt)) {
            state_.start_menu_shortcut = !state_.start_menu_shortcut;
        } else if (state_.shell_available && pt_in(lay.row_integrate, pt)) {
            state_.shell_integrate = !state_.shell_integrate;
        } else if (state_.shell_available && pt_in(lay.row_icons, pt)) {
            state_.shell_icons = !state_.shell_icons;
        } else {
            return 0;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            close_dialog();
            return 0;
        }
        break;
    case WM_CLOSE:
        close_dialog();
        return 0;
    case WM_DESTROY:
        done_ = true;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wparam, lparam);
}

void OptionsWindow::paint(HDC target)
{
    PAINTSTRUCT ps{};
    HDC dc = target ? target : BeginPaint(hwnd_, &ps);
    if (!dc)
        return;
    RECT client{};
    GetClientRect(hwnd_, &client);
    int width = client.right - client.left;
    int height = client.bottom - client.top;
    // Windowless render seam (tests only): paint(target) with no HWND uses
    // the logical client size. Production paths always have an HWND.
    if ((width <= 0 || height <= 0) && target && !hwnd_) {
        width = S(kLogicalWidth, dpi_);
        height = S(logical_height(), dpi_);
    }
    if (width <= 0 || height <= 0 || !canvas_.begin(dc, width, height, theme_.bg, dpi_)) {
        if (!target)
            EndPaint(hwnd_, &ps);
        return;
    }

    const Layout lay = layout();
    const int radius_ctrl = S(8, dpi_);

    auto neutral_button = [&](const RECT& r, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const COLORREF fill = !enabled ? theme_.pressed
                                       : (hover ? theme_.hover : theme_.control);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill, theme_.border);
    };
    auto accent_button = [&](const RECT& r) {
        const bool hover = pt_in(r, hover_pt_);
        const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        const COLORREF fill = pressed ? theme_.accent_pressed
                                      : (hover ? theme_.accent_hover : theme_.accent);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, S(5, dpi_), fill, fill);
    };

    // Centered title + secondary subtitle (family prompt composition).
    canvas_.text(font_title_, L"Options", lay.title, DT_CENTER | DT_VCENTER, theme_.text);
    const RECT subtitle = logical_rect(dpi_, 16, 52, kLogicalWidth - 16, 72);
    canvas_.text(font_small_, L"File associations, shortcuts and Explorer integration",
                 subtitle, DT_CENTER | DT_VCENTER, theme_.text2);

    auto section_header = [&](const RECT& r, const wchar_t* label) {
        canvas_.text(font_section_, label, r, DT_LEFT | DT_VCENTER, theme_.text);
    };
    auto checkbox_row = [&](const RECT& r, const wchar_t* label, bool checked, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        if (hover)
            canvas_.boxed(r.left, r.top, r.right, r.bottom, S(6, dpi_), theme_.hover,
                          theme_.hover);
        draw_checkbox(r, checked, enabled);
        RECT text_rect{r.left + S(32, dpi_), r.top, r.right - S(8, dpi_), r.bottom};
        canvas_.text(font_label_, label, text_rect, DT_LEFT | DT_VCENTER,
                     enabled ? theme_.text : theme_.text2);
    };

    // Associate section: checkbox grid over shellcfg extensions.
    section_header(lay.assoc_header, L"Associate LightCompressor with");
    if (state_.extensions.empty()) {
        canvas_.text(font_small_, L"No extensions available.", lay.assoc_empty,
                     DT_LEFT | DT_VCENTER, theme_.text2);
    } else {
        for (size_t i = 0; i < lay.assoc_rows.size(); ++i) {
            const bool on = i < state_.assoc_on.size() && state_.assoc_on[i];
            checkbox_row(lay.assoc_rows[i], state_.extensions[i].c_str(), on, true);
        }
    }

    // Interface section: per-user shortcuts.
    section_header(lay.iface_header, L"Interface");
    checkbox_row(lay.row_desktop, L"Desktop shortcut", state_.desktop_shortcut, true);
    checkbox_row(lay.row_start_menu, L"Start menu shortcut", state_.start_menu_shortcut,
                 true);

    // Shell integration section: disabled with an explanation until an
    // installed build (manifest + DLL next to the exe) is present.
    section_header(lay.shell_header, L"Shell integration");
    const bool shell_enabled = state_.shell_available;
    checkbox_row(lay.row_integrate, L"Integrate with Explorer", state_.shell_integrate,
                 shell_enabled);
    checkbox_row(lay.row_icons, L"Icons in Explorer menu", state_.shell_icons, shell_enabled);
    if (!state_.shell_available) {
        canvas_.text(font_small_, L"Installed build required for Explorer menu",
                     lay.shell_note, DT_LEFT | DT_VCENTER, theme_.warn);
    }

    // Status line: live accent semibold, theme.bad on error. Ellipsize to the
    // content width so long messages stay inside the card bounds.
    std::wstring status_shown = status_text_;
    {
        const int max_w = lay.status.right - lay.status.left;
        if (canvas_.text_size(font_status_, status_shown).cx > max_w) {
            const std::wstring ellipsis = L"\u2026";
            size_t count = status_shown.size();
            while (count > 0) {
                --count;
                const std::wstring candidate = status_shown.substr(0, count) + ellipsis;
                if (canvas_.text_size(font_status_, candidate).cx <= max_w) {
                    status_shown = candidate;
                    break;
                }
            }
            if (count == 0)
                status_shown = ellipsis;
        }
    }
    canvas_.text(font_status_, status_shown, lay.status, DT_LEFT | DT_VCENTER,
                 status_is_error_ ? theme_.bad : theme_.accent);

    neutral_button(lay.btn_cancel, true);
    canvas_.text(font_button_, L"Cancel", lay.btn_cancel, DT_CENTER | DT_VCENTER,
                 theme_.text);
    accent_button(lay.btn_apply);
    canvas_.text(font_button_, applied_ ? L"Done" : L"Apply", lay.btn_apply,
                 DT_CENTER | DT_VCENTER, theme_.on_accent);

    canvas_.end(0, 0);
    if (!target)
        EndPaint(hwnd_, &ps);
}

} // namespace

bool show_options_dialog(HWND owner)
{
    if (!ensure_com())
        return false;
    HINSTANCE instance = owner ? reinterpret_cast<HINSTANCE>(
                                     GetWindowLongPtrW(owner, GWLP_HINSTANCE))
                               : GetModuleHandleW(nullptr);
    OptionsWindow dialog;
    if (!dialog.create(instance, owner))
        return false;
    return dialog.run_modal_loop();
}
