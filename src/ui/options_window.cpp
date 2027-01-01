// SPDX-License-Identifier: MIT
// Options dialog: Win11 Explorer-family composition (Mica title strip with close caption
// button, chrome body, three elevated cards with 12 px radius / 16 px padding / 12 px gaps,
// accent checkboxes, bottom status line + Cancel/Apply). Reads/writes shell integration
// state exclusively through lc::shellcfg (src/platform/shell_settings.h); Apply failures
// surface in the status line and never crash the dialog.
#include "options_window.h"

#include <algorithm>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <objbase.h>
#include <shellapi.h>
#include <windowsx.h>

#include "../app_identity.h"
#include "../app_version.h"
#include "../core/ui_scale.h"
#include "gfx.h"
#include "shell_settings.h"
#include "text.h"
#include "theme.h"

namespace {

constexpr int kOptTitleStripH = 40;
constexpr int kOptCaptionW = 46;
constexpr int kOptCaptionH = 32;
constexpr int kOptCaptionTop = 0;  // Win11 close button flush to window top/right edges
constexpr int kWindowMargin = 16;
constexpr int kOptCardPad = 16;
constexpr int kOptCardRadius = 12;
constexpr int kCardGap = 12;
constexpr int kOptColumnGap = 12;
constexpr int kLeftColumnW = 384;
constexpr int kRowH = 32;
constexpr int kButtonH = 32;
constexpr int kToggleW = 40;
constexpr int kToggleH = 20;
constexpr int kAboutLineH = 22;
constexpr int kAboutButtonH = 32;
constexpr UINT kMsgApplyDone = WM_APP + 0x41;
constexpr wchar_t kRepoUrl[] = L"https://github.com/LightSuite/LightCompressor";
constexpr wchar_t kAboutButtonLabel[] = L"LightCompressor on GitHub";

bool open_external_url(const std::wstring& url, std::wstring& error)
{
    error.clear();
    if (lc_dev_mode()) {
        error = L"Links are disabled in DEV mode.";
        return false;
    }
    const HINSTANCE r =
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(r) <= 32) {
        error = L"Could not open the link in the default browser.";
        return false;
    }
    return true;
}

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
    static constexpr int kLogicalWidth = 940;

    ~OptionsWindow()
    {
        if (apply_thread_.joinable())
            apply_thread_.join();
    }

    bool create(HINSTANCE instance, HWND owner);
    void show();
    bool run_modal_loop();
    bool applied() const { return applied_; }
    void focus_about() { focus_ = 1; }

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint(HDC target = nullptr);  // nullptr = normal WM_PAINT path
    void rebuild_fonts();
    void close_dialog();
    void apply_changes();
    void finish_apply(unsigned generation);
    const wchar_t* apply_label() const
    {
        if (applied_)
            return L"Done";
        return applying_ ? L"Applying\u2026" : L"Apply";
    }

    struct Layout {
        RECT title_strip{};
        RECT title_icon{};
        RECT title{};  // kept as the title-strip text rect
        RECT caption_close{};
        RECT card_assoc{};
        RECT assoc_header{};
        std::vector<RECT> assoc_rows;  // one per extension, grid rows
        int assoc_cols = 3;
        RECT card_iface{};
        RECT iface_header{};
        RECT row_desktop{};
        RECT row_start_menu{};
        RECT card_shell{};
        RECT shell_header{};
        RECT row_integrate{};
        RECT row_icons{};
        RECT shell_note{};
        RECT card_about{};
        RECT about_header{};
        RECT about_version{};
        RECT about_author{};
        RECT about_button{};
        RECT about_credits1{};
        RECT about_credits2{};
        RECT assoc_empty{};
        RECT status{};
        RECT btn_cancel{};
        RECT btn_apply{};
        int content_bottom = 0;  // logical y of the button row top
    };
    int logical_height() const;
    Layout layout() const;
    void draw_checkbox(const RECT& box, bool checked, bool enabled);
    void draw_toggle(const RECT& box, bool on, bool enabled, bool hover, bool pressed);
    RECT checkbox_rect(const RECT& row) const;
    RECT toggle_rect(const RECT& row) const;
    void open_link();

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
    bool applying_ = false;
    std::thread apply_thread_;
    bool worker_ok_ = false;
    std::wstring worker_error_;
    std::wstring worker_note_;
    unsigned apply_generation_ = 0;
    std::function<bool(const std::wstring&, std::wstring&)> open_url_seam_;
    POINT hover_pt_{-1, -1};
    int focus_ = 0;  // 0 none, 1 About GitHub, 2 Cancel, 3 Apply
};

int OptionsWindow::logical_height() const
{
    const int ext_count = static_cast<int>(state_.extensions.size());
    const int cols = 3;
    const int rows = ext_count > 0 ? (ext_count + cols - 1) / cols : 1;
    const int assoc_h = kOptCardPad + 20 + 8 + rows * kRowH + kOptCardPad;
    const int iface_h = kOptCardPad + 20 + 8 + 2 * kRowH + kOptCardPad;
    const int shell_h = kOptCardPad + 20 + 8 + 2 * kRowH + 20 + kOptCardPad;
    const int columns_h = std::max(assoc_h, iface_h + kCardGap + shell_h);
    const int about_h = kOptCardPad + 20 + 8 + 2 * kAboutLineH + 8 + kAboutButtonH + 8 +
                        2 * kAboutLineH + kOptCardPad;
    int y = kOptTitleStripH + kWindowMargin;
    y += columns_h + kCardGap;
    y += about_h + kCardGap;
    y += 20;  // hint line
    y += kCardGap;
    y += kButtonH;
    y += kWindowMargin;
    return y;
}

OptionsWindow::Layout OptionsWindow::layout() const
{
    Layout lay{};
    lay.title_strip = logical_rect(dpi_, 0, 0, kLogicalWidth, kOptTitleStripH);
    lay.title_icon = logical_rect(dpi_, 12, 10, 32, 30);
    lay.title = logical_rect(dpi_, 40, 8, kLogicalWidth - 70, 32);
    lay.caption_close = logical_rect(dpi_, kLogicalWidth - kOptCaptionW, kOptCaptionTop,
                                     kLogicalWidth, kOptCaptionTop + kOptCaptionH);

    const int card_l = kWindowMargin;
    const int card_r = kLogicalWidth - kWindowMargin;
    const int left_r = card_l + kLeftColumnW;
    const int right_l = left_r + kOptColumnGap;
    const int right_r = card_r;
    const int inner_l = card_l + kOptCardPad;
    const int inner_r = card_r - kOptCardPad;
    const int left_inner_l = card_l + kOptCardPad;
    const int left_inner_r = left_r - kOptCardPad;
    const int right_inner_l = right_l + kOptCardPad;
    const int right_inner_r = right_r - kOptCardPad;
    const int content_top = kOptTitleStripH + kWindowMargin;

    // Left column: associate card.
    const int assoc_top = content_top;
    lay.assoc_header = logical_rect(dpi_, left_inner_l, assoc_top + kOptCardPad,
                                    left_inner_r, assoc_top + kOptCardPad + 20);
    int grid_y = assoc_top + kOptCardPad + 20 + 8;
    const int cols = 3;
    lay.assoc_cols = cols;
    const int col_gap = 8;
    const int col_w = (left_inner_r - left_inner_l - (cols - 1) * col_gap) / cols;
    const int rows = state_.extensions.empty()
                         ? 1
                         : (static_cast<int>(state_.extensions.size()) + cols - 1) / cols;
    if (state_.extensions.empty())
        lay.assoc_empty =
            logical_rect(dpi_, left_inner_l, grid_y, left_inner_r, grid_y + kRowH);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int idx = r * cols + c;
            if (idx >= static_cast<int>(state_.extensions.size()))
                break;
            const int x = left_inner_l + c * (col_w + col_gap);
            lay.assoc_rows.push_back(
                logical_rect(dpi_, x, grid_y + r * kRowH, x + col_w, grid_y + r * kRowH + kRowH));
        }
    }
    const int assoc_bottom = grid_y + rows * kRowH + kOptCardPad;
    lay.card_assoc = logical_rect(dpi_, card_l, assoc_top, left_r, assoc_bottom);

    // Right column: Interface on top, Shell integration directly below.
    const int iface_top = content_top;
    lay.iface_header = logical_rect(dpi_, right_inner_l, iface_top + kOptCardPad,
                                    right_inner_r, iface_top + kOptCardPad + 20);
    int y = iface_top + kOptCardPad + 20 + 8;
    lay.row_desktop = logical_rect(dpi_, right_inner_l, y, right_inner_r, y + kRowH);
    y += kRowH;
    lay.row_start_menu = logical_rect(dpi_, right_inner_l, y, right_inner_r, y + kRowH);
    y += kRowH;
    const int iface_bottom = y + kOptCardPad;
    lay.card_iface = logical_rect(dpi_, right_l, iface_top, right_r, iface_bottom);

    const int shell_top = iface_bottom + kCardGap;
    lay.shell_header = logical_rect(dpi_, right_inner_l, shell_top + kOptCardPad,
                                    right_inner_r, shell_top + kOptCardPad + 20);
    y = shell_top + kOptCardPad + 20 + 8;
    lay.row_integrate = logical_rect(dpi_, right_inner_l, y, right_inner_r, y + kRowH);
    y += kRowH;
    lay.row_icons = logical_rect(dpi_, right_inner_l, y, right_inner_r, y + kRowH);
    y += kRowH;
    lay.shell_note = logical_rect(dpi_, right_inner_l + 26, y + 2, right_inner_r, y + 22);
    y += 20;
    const int shell_bottom = y + kOptCardPad;
    lay.card_shell = logical_rect(dpi_, right_l, shell_top, right_r, shell_bottom);

    const int columns_bottom = std::max(assoc_bottom, shell_bottom);

    // Full-width About & credits card below both columns.
    const int about_top = columns_bottom + kCardGap;
    lay.about_header = logical_rect(dpi_, inner_l, about_top + kOptCardPad, inner_r,
                                    about_top + kOptCardPad + 20);
    int ay = about_top + kOptCardPad + 20 + 8;
    lay.about_version = logical_rect(dpi_, inner_l, ay, inner_r, ay + kAboutLineH);
    ay += kAboutLineH;
    lay.about_author = logical_rect(dpi_, inner_l, ay, inner_r, ay + kAboutLineH);
    ay += kAboutLineH + 8;
    const int about_text_px = text_measure(font_button_, kAboutButtonLabel).cx;
    const int about_logical_text = (about_text_px * 96 + dpi_ - 1) / dpi_;
    const int about_btn_w = std::max(96, about_logical_text + 24);
    lay.about_button = logical_rect(dpi_, inner_l, ay, inner_l + about_btn_w, ay + kAboutButtonH);
    ay += kAboutButtonH + 8;
    lay.about_credits1 = logical_rect(dpi_, inner_l, ay, inner_r, ay + kAboutLineH);
    ay += kAboutLineH;
    lay.about_credits2 = logical_rect(dpi_, inner_l, ay, inner_r, ay + kAboutLineH);
    ay += kAboutLineH;
    const int about_bottom = ay + kOptCardPad;
    lay.card_about = logical_rect(dpi_, card_l, about_top, card_r, about_bottom);

    // Hint line + button row.
    int sy = about_bottom + kCardGap;
    lay.status = logical_rect(dpi_, inner_l, sy, inner_r, sy + 20);
    sy += 20 + kCardGap;
    lay.content_bottom = sy;

    const int apply_text_px = text_measure(font_button_, apply_label()).cx;
    const int cancel_text_px = text_measure(font_button_, L"Cancel").cx;
    const int w_apply = std::max(96, (apply_text_px * 96 + dpi_ - 1) / dpi_ + 24);
    const int w_cancel = std::max(96, (cancel_text_px * 96 + dpi_ - 1) / dpi_ + 24);
    lay.btn_apply = logical_rect(dpi_, inner_r - w_apply, sy, inner_r, sy + kButtonH);
    lay.btn_cancel = logical_rect(dpi_, inner_r - w_apply - 8 - w_cancel, sy,
                                  inner_r - w_apply - 8, sy + kButtonH);
    return lay;
}

RECT OptionsWindow::checkbox_rect(const RECT& row) const
{
    const int size = S(18, dpi_);
    const int left = row.left + S(4, dpi_);
    const int top = row.top + (row.bottom - row.top - size) / 2;
    return RECT{left, top, left + size, top + size};
}

RECT OptionsWindow::toggle_rect(const RECT& row) const
{
    const int w = S(kToggleW, dpi_);
    const int h = S(kToggleH, dpi_);
    const int right = row.right - S(4, dpi_);
    const int top = row.top + (row.bottom - row.top - h) / 2;
    return RECT{right - w, top, right, top + h};
}

void OptionsWindow::draw_toggle(const RECT& box, bool on, bool enabled, bool hover,
                                bool pressed)
{
    const COLORREF track =
        !enabled ? theme_.separator
                 : (on ? (pressed ? theme_.accent_pressed
                                  : (hover ? theme_.accent_hover : theme_.accent))
                       : (pressed ? theme_.pressed : (hover ? theme_.cmd_hover : theme_.control)));
    const COLORREF edge =
        !enabled ? theme_.separator : (on ? track : theme_.control_border);
    const int radius = (box.bottom - box.top) / 2;
    canvas_.boxed(box.left, box.top, box.right, box.bottom, radius, track, edge);
    const int knob = std::max<int>(1, (box.bottom - box.top) - S(4, dpi_));
    const int top = box.top + S(2, dpi_);
    const int left = on ? box.right - S(2, dpi_) - knob : box.left + S(2, dpi_);
    const COLORREF knob_fill = enabled ? theme_.card : theme_.text_disabled;
    canvas_.boxed(left, top, left + knob, top + knob, knob / 2, knob_fill, knob_fill);
}

void OptionsWindow::draw_checkbox(const RECT& box, bool checked, bool enabled)
{
    const int radius = S(4, dpi_);
    if (checked && enabled) {
        canvas_.boxed(box.left, box.top, box.right, box.bottom, radius, theme_.accent,
                      theme_.accent);
        const RECT glyph{box.left, box.top, box.right, box.bottom};
        canvas_.text(font_icon_, L"\uE73E", glyph, DT_CENTER | DT_VCENTER,
                     theme_.on_accent);
    } else if (checked) {
        // Disabled checked: muted accent-tinted fill.
        canvas_.boxed(box.left, box.top, box.right, box.bottom, radius,
                      blend_color(theme_.seg_bg, theme_.accent, 0.35), theme_.control_border);
        canvas_.text(font_icon_, L"\uE73E", box, DT_CENTER | DT_VCENTER,
                     theme_.text_disabled);
    } else {
        canvas_.boxed(box.left, box.top, box.right, box.bottom, radius, theme_.control,
                      enabled ? theme_.control_border : theme_.separator);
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
    // No class brush: WM_ERASEBKGND fills with the theme background.
    wc.hbrBackground = nullptr;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = lc_options_window_class_name();
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    int monitor_dpi = owner ? static_cast<int>(GetDpiForWindow(owner))
                            : static_cast<int>(GetDpiForSystem());
    if (monitor_dpi <= 0)
        monitor_dpi = 96;
    RECT work{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const HMONITOR monitor = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (monitor && GetMonitorInfoW(monitor, &mi))
        work = mi.rcWork;
    else
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    state_ = lc::shellcfg::read_state(exe);
    status_text_ = L"Changes take effect when you choose Apply.";
    dpi_ = resolve_ui_dpi(monitor_dpi, work_w, work_h, kLogicalWidth, logical_height());
    rebuild_fonts();

    // Custom Win11 frame: client spans the whole window rect (painted title strip).
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int width = S(kLogicalWidth, dpi_);
    int height = S(logical_height(), dpi_);
    if (work_w > 0 && width > work_w)
        width = work_w;
    if (work_h > 0 && height > work_h)
        height = work_h;

    // Center on the owner window when there is one, clamped to the work area.
    int x = work.left + (work_w - width) / 2;
    int y = work.top + (work_h - height) / 2;
    if (owner) {
        RECT owner_rect{};
        GetWindowRect(owner, &owner_rect);
        x = owner_rect.left + ((owner_rect.right - owner_rect.left) - width) / 2;
        y = owner_rect.top + ((owner_rect.bottom - owner_rect.top) - height) / 2;
    }
    if (work_w > 0 && work_h > 0) {
        x = std::clamp<int>(x, work.left, std::max<int>(work.left, work.right - width));
        y = std::clamp<int>(y, work.top, std::max<int>(work.top, work.bottom - height));
    }

    const std::wstring options_title =
        std::wstring(L"Options") + lc_title_suffix();
    hwnd_ = CreateWindowExW(WS_EX_DLGMODALFRAME, lc_options_window_class_name(),
                            options_title.c_str(),
                            style, x, y, width, height, owner, nullptr,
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
    font_section_ = make_ui_font(14, 600, display_face, dpi_);
    font_eyebrow_ = make_ui_font(11, 600, text_face, dpi_);
    font_label_ = make_ui_font(13, 400, text_face, dpi_);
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

void OptionsWindow::open_link()
{
    std::wstring error;
    const bool ok = open_url_seam_ ? open_url_seam_(kRepoUrl, error)
                                   : open_external_url(kRepoUrl, error);
    if (!ok) {
        status_text_ = error.empty() ? L"Could not open the link." : error;
        status_is_error_ = true;
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void OptionsWindow::apply_changes()
{
    if (applying_)
        return;
    applying_ = true;
    const unsigned generation = ++apply_generation_;
    status_text_ = L"Applying\u2026";
    status_is_error_ = false;
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!hwnd_) {
        // Windowless harness/test seam: no message loop to post completion to.
        worker_error_.clear();
        worker_note_.clear();
        worker_ok_ =
            lc::shellcfg::apply_state(state_, exe, worker_error_, worker_note_, true);
        finish_apply(generation);
        return;
    }
    if (apply_thread_.joinable())
        apply_thread_.join();
    const lc::shellcfg::OptionsState snapshot = state_;
    const std::wstring exe_path(exe);
    const HWND hwnd = hwnd_;
    // Association hashing/registry writes and (when needed) sparse-package
    // registration run off the UI thread; the dialog stays responsive and
    // settles on kMsgApplyDone.
    apply_thread_ = std::thread([this, snapshot, exe_path, hwnd, generation]() {
        std::wstring error;
        std::wstring note;
        const bool ok = lc::shellcfg::apply_state(snapshot, exe_path, error, note, true);
        if (generation != apply_generation_)
            return; // stale completion from a superseded apply
        worker_ok_ = ok;
        worker_error_ = std::move(error);
        worker_note_ = std::move(note);
        if (hwnd && IsWindow(hwnd))
            PostMessageW(hwnd, kMsgApplyDone, generation, 0);
    });
}

void OptionsWindow::finish_apply(unsigned generation)
{
    if (generation != apply_generation_)
        return; // stale completion: ignore
    if (apply_thread_.joinable())
        apply_thread_.join();
    applying_ = false;
    if (!worker_ok_) {
        status_text_ = worker_error_.empty() ? L"Could not apply the settings." : worker_error_;
        status_is_error_ = true;
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    applied_ = true;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    // Refresh from the service so the dialog reflects what is really on
    // disk/registry after a partial apply.
    state_ = lc::shellcfg::read_state(exe);
    if (!worker_note_.empty()) {
        // Partial/sparse success (e.g. shell registration needs Developer
        // Mode): stay open with the accent status; Apply becomes Done.
        status_text_ = worker_note_;
        status_is_error_ = false;
        if (hwnd_)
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
    case WM_NCCREATE:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case WM_NCCALCSIZE:
        if (wparam == TRUE)
            return 0;
        break;
    case WM_NCPAINT:
        return 0;
    case WM_NCACTIVATE:
        return TRUE;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &pt);
        const Layout lay = layout();
        if (pt_in(lay.caption_close, pt))
            return HTCLIENT;
        if (hwnd_ && pt.y >= 0 && pt.y < S(kOptTitleStripH, dpi_) && pt.y > S(3, dpi_))
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_ERASEBKGND: {
        RECT client{};
        GetClientRect(hwnd_, &client);
        HBRUSH brush = CreateSolidBrush(theme_.bg);
        if (brush) {
            FillRect(reinterpret_cast<HDC>(wparam), &client, brush);
            DeleteObject(brush);
        }
        return 1;
    }
    case WM_THEMECHANGED:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        theme_ = load_theme(0, true);
        apply_window_theme(hwnd_, theme_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_SETTINGCHANGE:
        if (lparam == 0 ||
            (lparam && wcsstr(reinterpret_cast<const wchar_t*>(lparam),
                              L"ImmersiveColorSet"))) {
            theme_ = load_theme(0, true);
            apply_window_theme(hwnd_, theme_);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        break;
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            TrackMouseEvent(&tme);
        }
        if (pt.x != hover_pt_.x || pt.y != hover_pt_.y) {
            hover_pt_ = pt;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        hover_pt_ = POINT{-1, -1};
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case kMsgApplyDone:
        finish_apply(static_cast<unsigned>(wparam));
        return 0;
    case WM_LBUTTONDOWN: {
        if (applying_)
            return 0;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const Layout lay = layout();
        if (pt_in(lay.caption_close, pt)) {
            close_dialog();
            return 0;
        }
        if (pt_in(lay.btn_cancel, pt)) {
            focus_ = 2;
            close_dialog();
            return 0;
        }
        if (pt_in(lay.btn_apply, pt)) {
            focus_ = 3;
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
        } else if (pt_in(lay.about_button, pt)) {
            focus_ = 1;
            open_link();
            return 0;
        } else {
            return 0;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            if (!applying_)
                close_dialog();
            return 0;
        }
        if (wparam == VK_TAB) {
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const int dir = shift ? -1 : 1;
            focus_ = focus_ == 0 ? (shift ? 3 : 1) : ((focus_ - 1 + dir + 3) % 3) + 1;
            if (hwnd_)
                InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if ((wparam == VK_RETURN || wparam == VK_SPACE) && !applying_ && focus_) {
            if (focus_ == 1) {
                open_link();
            } else if (focus_ == 2) {
                close_dialog();
            } else if (focus_ == 3) {
                if (applied_)
                    close_dialog();
                else
                    apply_changes();
            }
            return 0;
        }
        break;
    case WM_CLOSE:
        if (applying_)
            return 0;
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
    const Theme& th = theme_;
    const int radius_ctrl = S(6, dpi_);
    const int radius_card = S(kOptCardRadius, dpi_);
    POINT cursor = hover_pt_;

    // ---- Title strip (Mica wash + close caption button) --------------------
    {
        const int strip_h = S(kOptTitleStripH, dpi_);
        paint_mica_strip(canvas_, th, 0, 0, width, strip_h, dpi_);
        canvas_.fill_rect(0, strip_h - std::max(1, S(1, dpi_)), width, strip_h, th.title_edge);
        const RECT ti = lay.title_icon;
        const HICON icon =
            hwnd_ ? reinterpret_cast<HICON>(
                        static_cast<LONG_PTR>(SendMessageW(hwnd_, WM_GETICON, ICON_SMALL, 0)))
                  : nullptr;
        if (icon) {
            const int isz = S(20, dpi_);
            DrawIconEx(canvas_.dc(), ti.left, ti.top, icon, isz, isz, 0, nullptr, DI_NORMAL);
            canvas_.sync_gdi();
        } else if (hwnd_) {
            // icon_ not cached on the dialog: icon font fallback via the class icon is
            // unavailable in the windowless harness, so draw a small accent tile.
            canvas_.boxed(ti.left, ti.top, ti.right, ti.bottom, S(5, dpi_), th.accent, th.accent);
            canvas_.text(font_icon_, L"\uE7B8", ti, DT_CENTER | DT_VCENTER, th.on_accent);
        } else {
            canvas_.boxed(ti.left, ti.top, ti.right, ti.bottom, S(5, dpi_), th.accent, th.accent);
            canvas_.text(font_icon_, L"\uE7B8", ti, DT_CENTER | DT_VCENTER, th.on_accent);
        }
        const std::wstring title = std::wstring(L"Options") + lc_title_suffix();
        canvas_.text(font_status_, title, lay.title, DT_LEFT | DT_VCENTER,
                     th.title_text_active);
        paint_caption_button(canvas_, th, lay.caption_close, 2,
                             pt_in(lay.caption_close, cursor), false, false, dpi_);
    }

    // Body background (soft tinted chrome) + elevated cards.
    canvas_.fill_rect(0, S(kOptTitleStripH, dpi_), width, height, th.chrome);
    auto card = [&](const RECT& r) {
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_card, th.card, th.card_border);
    };
    auto checkbox_row = [&](const RECT& r, const wchar_t* label, bool checked, bool enabled) {
        const RECT box = checkbox_rect(r);
        draw_checkbox(box, checked, enabled);
        const RECT text_rect{r.left + S(32, dpi_), r.top, r.right - S(8, dpi_), r.bottom};
        canvas_.text(font_label_, label, text_rect, DT_LEFT | DT_VCENTER,
                     enabled ? th.text : th.text_disabled);
    };
    auto toggle_row = [&](const RECT& r, const wchar_t* label, bool on, bool enabled) {
        const RECT box = toggle_rect(r);
        const bool hover = enabled && pt_in(box, cursor);
        const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        draw_toggle(box, on, enabled, hover, pressed);
        const RECT text_rect{r.left + S(4, dpi_), r.top, box.left - S(12, dpi_), r.bottom};
        canvas_.text(font_label_, label, text_rect, DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                     enabled ? th.text : th.text_disabled);
    };

    // Associate card.
    card(lay.card_assoc);
    canvas_.text(font_section_, L"Associate LightCompressor with", lay.assoc_header,
                 DT_LEFT | DT_VCENTER, th.text);
    if (state_.extensions.empty()) {
        canvas_.text(font_small_, L"No extensions available.", lay.assoc_empty,
                     DT_LEFT | DT_VCENTER, th.text2);
    } else {
        for (size_t i = 0; i < lay.assoc_rows.size(); ++i) {
            const bool on = i < state_.assoc_on.size() && state_.assoc_on[i];
            checkbox_row(lay.assoc_rows[i], state_.extensions[i].c_str(), on, true);
        }
    }

    // Interface card.
    card(lay.card_iface);
    canvas_.text(font_section_, L"Interface", lay.iface_header, DT_LEFT | DT_VCENTER, th.text);
    toggle_row(lay.row_desktop, L"Desktop shortcut", state_.desktop_shortcut, true);
    toggle_row(lay.row_start_menu, L"Start menu shortcut", state_.start_menu_shortcut, true);

    // Shell integration card.
    card(lay.card_shell);
    canvas_.text(font_section_, L"Shell integration", lay.shell_header, DT_LEFT | DT_VCENTER,
                 th.text);
    const bool shell_enabled = state_.shell_available;
    toggle_row(lay.row_integrate, L"Integrate with Explorer", state_.shell_integrate,
               shell_enabled);
    toggle_row(lay.row_icons, L"Icons in Explorer menu", state_.shell_icons, shell_enabled);
    if (!state_.shell_available) {
        canvas_.text(font_small_, L"Installed build required for Explorer menu",
                     lay.shell_note, DT_LEFT | DT_VCENTER, th.warn);
    }

    // About & credits card.
    card(lay.card_about);
    canvas_.text(font_section_, L"About & credits", lay.about_header, DT_LEFT | DT_VCENTER,
                 th.text);
    canvas_.text(font_label_,
                 (std::wstring(L"LightCompressor ") + LIGHTCOMPRESSOR_VERSION_WIDE).c_str(),
                 lay.about_version, DT_LEFT | DT_VCENTER, th.text);
    canvas_.text(font_small_, L"Created by Daniel Khadour \u00B7 MIT License", lay.about_author,
                 DT_LEFT | DT_VCENTER, th.text2);
    {
        const bool enabled = !applying_;
        const bool hover = enabled && pt_in(lay.about_button, cursor);
        const bool pressed =
            hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        const bool focused = focus_ == 1;
        const int focus_pad = S(2, dpi_);
        const int focus_w = std::max(1, S(2, dpi_));
        if (focused) {
            canvas_.ring(lay.about_button.left - focus_pad, lay.about_button.top - focus_pad,
                         lay.about_button.right + focus_pad, lay.about_button.bottom + focus_pad,
                         radius_ctrl + focus_pad, focus_w, th.accent, th.accent);
        }
        const COLORREF fill =
            !enabled ? th.card : pressed ? th.pressed : (hover ? th.cmd_hover : th.control);
        canvas_.boxed(lay.about_button.left, lay.about_button.top, lay.about_button.right,
                      lay.about_button.bottom, radius_ctrl, fill,
                      enabled ? th.control_border : th.separator);
        canvas_.text(font_button_, kAboutButtonLabel, lay.about_button,
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS,
                     enabled ? th.text : th.text_disabled);
    }
    canvas_.text(font_small_,
                 L"Third-party: zstd (BSD), LZMA SDK (public domain), xxHash (BSD-2), zlib,",
                 lay.about_credits1, DT_LEFT | DT_VCENTER, th.text2);
    canvas_.text(font_small_,
                 L"brotli, bzip2, LZ4, libdeflate, fast-lzma2; UnRAR (freeware).",
                 lay.about_credits2, DT_LEFT | DT_VCENTER, th.text2);

    // Status line: accent semibold, bad on error; ellipsized to the content width.
    {
        const int max_w = lay.status.right - lay.status.left;
        std::wstring shown = status_text_;
        if (canvas_.text_size(font_status_, shown).cx > max_w) {
            const std::wstring ellipsis = L"\u2026";
            size_t count = shown.size();
            while (count > 0) {
                --count;
                const std::wstring candidate = shown.substr(0, count) + ellipsis;
                if (canvas_.text_size(font_status_, candidate).cx <= max_w) {
                    shown = candidate;
                    break;
                }
            }
            if (count == 0)
                shown = ellipsis;
        }
        canvas_.text(font_status_, shown, lay.status, DT_LEFT | DT_VCENTER,
                     status_is_error_ ? th.bad : th.accent);
    }

    // Buttons.
    const int focus_pad = S(2, dpi_);
    const int focus_w = std::max(1, S(2, dpi_));
    auto focus_outline = [&](const RECT& r, bool focused) {
        if (focused)
            canvas_.ring(r.left - focus_pad, r.top - focus_pad, r.right + focus_pad,
                         r.bottom + focus_pad, radius_ctrl + focus_pad, focus_w, th.accent,
                         th.accent);
    };
    auto neutral_button = [&](const RECT& r, bool focused) {
        const bool hover = pt_in(r, cursor);
        const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        const COLORREF fill = pressed ? th.pressed : (hover ? th.cmd_hover : th.control);
        focus_outline(r, focused);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill, th.control_border);
    };
    auto accent_button = [&](const RECT& r, bool focused) {
        const bool hover = pt_in(r, cursor);
        const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        const COLORREF fill = pressed ? th.accent_pressed : (hover ? th.accent_hover : th.accent);
        focus_outline(r, focused);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill, fill);
    };
    neutral_button(lay.btn_cancel, focus_ == 2);
    canvas_.text(font_button_, L"Cancel", lay.btn_cancel, DT_CENTER | DT_VCENTER, th.text);
    accent_button(lay.btn_apply, focus_ == 3);
    canvas_.text(font_button_, apply_label(), lay.btn_apply,
                 DT_CENTER | DT_VCENTER, th.on_accent);

    canvas_.end(0, 0);
    if (!target)
        EndPaint(hwnd_, &ps);
}

} // namespace

bool show_options_dialog(HWND owner, bool focus_about)
{
    if (!ensure_com())
        return false;
    HINSTANCE instance = owner ? reinterpret_cast<HINSTANCE>(
                                     GetWindowLongPtrW(owner, GWLP_HINSTANCE))
                               : GetModuleHandleW(nullptr);
    OptionsWindow dialog;
    if (!dialog.create(instance, owner))
        return false;
    if (focus_about)
        dialog.focus_about();
    return dialog.run_modal_loop();
}
