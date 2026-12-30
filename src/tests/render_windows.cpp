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

// Theme forced to the requested light/dark mode with the live system accent. The palette
// is derived by the real theme.cpp make_theme() (no duplicate token table); the wallpaper
// tint stays neutral so light/dark renders stay comparable on any host.
Theme forced_theme(bool dark)
{
    return make_theme(dark, system_accent_color(), TitleTint{});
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
        win.folder_rows_[0] = folder_row(
            FolderRowKind::Folder,
            L"C:\\fake\\demo\\A Very Long Folder Name That Far Exceeds The Width",
            L"A Very Long Folder Name That Far Exceeds The Address Bar Width 2026",
            0, L"03.01.2026 21:14");
        win.folder_rows_[1] =
            folder_row(FolderRowKind::File,
                       L"C:\\fake\\demo\\Quarterly Financial Report Final v2.xlsx",
                       L"Quarterly Financial Report Final v2.xlsx", 4821,
                       L"02.01.2026 09:02");
        win.folder_rows_[2] =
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
    win.folder_selected_ = 1;
    win.folder_anchor_ = 1;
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
    if (wcscmp(name, L"hover-close") == 0 || wcscmp(name, L"hover-min") == 0 ||
        wcscmp(name, L"hover-max") == 0) {
        seed_folder_view(win, false, false);
        const MainWindow::Layout lay = win.layout();
        const RECT& r = wcscmp(name, L"hover-close") == 0
                            ? lay.caption_close
                            : (wcscmp(name, L"hover-min") == 0 ? lay.caption_min
                                                               : lay.caption_max);
        win.hover_pt_ = POINT{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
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
    if (wcscmp(name, L"about-focus") == 0)
        opts.focus_ = 1;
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
    seed_folder_view(win, false, true);  // 20 rows, 2 seeded staged items
    win.scroll_offset_ = 0;  // seed leaves 6 (render vantage); flows start at top
    bool ok = win.folder_rows_.size() == 20 && win.items_.size() == 2;
    ux.step_main(win, "s01_seed", ok, "20 fake rows, notes+Photos staged");

    ux_click_row(win, 2);
    ok = ux_flags_eq(win.folder_selected_flags_, {2}) && win.folder_selected_ == 2 &&
         win.folder_anchor_ == 2 && win.items_.size() == 2;
    ux.step_main(win, "s02_plain_click_row2", ok,
                 "plain click selects backup only, staging untouched");

    ux_click_row(win, 1, MK_CONTROL);
    ok = ux_flags_eq(win.folder_selected_flags_, {1, 2}) && win.folder_anchor_ == 1;
    ux.step_main(win, "s03_ctrl_click_row1", ok, "Ctrl+click toggles notes on");

    ux_click_row(win, 3, MK_SHIFT);
    ok = ux_flags_eq(win.folder_selected_flags_, {1, 2, 3}) &&
         win.folder_selected_ == 3 && win.folder_anchor_ == 1 && win.items_.size() == 2;
    ux.step_main(win, "s04_shift_click_row3", ok,
                 "Shift+click range from anchor 1, focus 3, no staging");

    ux_key(win, VK_DOWN);
    ok = ux_flags_eq(win.folder_selected_flags_, {4}) && win.folder_selected_ == 4;
    ux.step_main(win, "s05_key_down_plain", ok, "Down selects only doc-01 row");

    ux_click_row(win, 1);
    ux_key(win, VK_SPACE);
    ok = win.items_.size() == 1 && win.items_[0].name == L"Photos" &&
         ux_flags_eq(win.folder_selected_flags_, {1});
    ux.step_main(win, "s06_space_unstages_focus", ok,
                 "Space on staged notes unstages it, selection kept");

    {
        const POINT pt = ux_center(win.row_checkbox_rect(0));
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win, WM_LBUTTONUP, 0, pt);
    }
    ok = win.items_.empty() && ux_flags_eq(win.folder_selected_flags_, {1}) &&
         win.folder_selected_ == 1;
    ux.step_main(win, "s07_checkbox_unstages_photos", ok,
                 "checkbox click unstages Photos only, selection untouched");

    {
        const std::wstring before = win.status_text_;
        const POINT pt = ux_center(win.row_checkbox_rect(0));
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

    ux_dblclick_row(win, 0);
    ok = win.status_is_error_ && ux_has(win.status_text_, L"Folder not found") &&
         win.current_dir_ == L"C:\\fake\\demo";
    ux.step_main(win, "s11_dblclick_folder_fake_nav_rejected", ok,
                 "double-click fake folder: clean error, dir unchanged");

    ux_dblclick_row(win, 2);
    ok = win.browse_mode() == false && win.status_is_error_ &&
         win.browse_archive_.empty();
    ux.step_main(win, "s12_dblclick_archive_fails_clean", ok,
                 "double-click fake archive: list fails, stays in compress mode");

    ux_send(win, WM_RBUTTONDOWN, MK_RBUTTON, ux_row_pt(win, 3));
    ok = ux_flags_eq(win.folder_selected_flags_, {3}) && win.folder_selected_ == 3;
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
              win.items_.size() == 2 && win.selected_entry_names().empty() &&
              win.browse_anchor_ == -1 &&
              std::all_of(win.browse_selected_.begin(), win.browse_selected_.end(),
                          [](char f) { return f == 0; });
    ux.step_main(win, "s01_seed_browse", ok,
                 "4 view rows (Photos folder, notes, movie, docs folder), staging kept, selection empty");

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
         win.selected_entry_names().empty() && win.browse_anchor_ == -1;
    ux.step_main(win, "s05_dblclick_folder_descends", ok,
                 "double-click folder descends with empty selection (no all-selected leak)");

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
    ok = win.browse_prefix_ == L"Photos/" && win.browse_view_entries_.size() == 2 &&
         win.selected_entry_names().empty();
    ux.step_main(win, "s10_enter_on_folder_descends", ok,
                 "Enter on selected Photos folder descends; selection cleared on navigation");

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

    // Real fixture archive with nested folder + file entries: activation opens
    // the extracted FILE itself via the shell default verb (never its folder).
    std::error_code ec;
    const std::filesystem::path fx =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"browse-fixture", ec);
    std::filesystem::remove_all(fx, ec);
    const std::filesystem::path tree = fx / L"tree";
    std::filesystem::create_directories(tree / L"Photos", ec);
    {
        std::ofstream f(tree / L"Photos" / L"holiday-01.jpg", std::ios::binary);
        f << "fake image bytes";
    }
    {
        std::ofstream f(tree / L"Photos" / L"test.rar", std::ios::binary);
        f << "fake rar bytes";
    }
    const std::filesystem::path bundle = fx / L"bundle.lcp";
    {
        lc::JobOptions copts;
        copts.archive_path = bundle.wstring();
        std::wstring err;
        lc::compress_paths({tree.wstring()}, copts, nullptr, err);
    }
    MainWindow bw;
    ux_init_main(bw, theme, ux.dpi);
    std::vector<std::pair<std::wstring, std::wstring>> shell_log;
    bw.shell_execute_seam_ = [&](const std::wstring& verb, const std::wstring& path) {
        shell_log.emplace_back(verb, path);
        return true;
    };
    ok = bw.open_archive(bundle.wstring()) && !bw.browse_view_entries_.empty() &&
         bw.selected_entry_names().empty() && bw.browse_anchor_ == -1 &&
         std::all_of(bw.browse_selected_.begin(), bw.browse_selected_.end(),
                     [](char f) { return f == 0; });
    ux.step_main(bw, "s13_real_archive_open_selection_empty", ok,
                 "real archive opens with zero selected entries");

    auto find_row = [&](const std::wstring& name) {
        for (int i = 0; i < static_cast<int>(bw.browse_view_names_.size()); ++i)
            if (bw.browse_view_names_[i] == name)
                return i;
        return -1;
    };
    const int tree_row = find_row(L"tree");
    ux_dblclick_row(bw, tree_row);
    ok = tree_row == 0 && bw.browse_prefix_ == L"tree/" &&
         bw.selected_entry_names().empty() && shell_log.empty();
    ux.step_main(bw, "s14_dblclick_dir_navigates_clears_selection", ok,
                 "double-click archive folder descends; selection empty; no shell launch");

    const int photos_row = find_row(L"Photos");
    ux_dblclick_row(bw, photos_row);
    ok = photos_row >= 0 && bw.browse_prefix_ == L"tree/Photos/" &&
         bw.selected_entry_names().empty() && shell_log.empty();
    ux.step_main(bw, "s15_dblclick_nested_dir_navigates", ok,
                 "nested archive folder descends; all contained rows stay unselected");

    const int rar_row = find_row(L"test.rar");
    ux_dblclick_row(bw, rar_row);
    bool rar_ok = rar_row >= 0 && shell_log.size() == 1 &&
                  shell_log[0].first == L"open" &&
                  shell_log[0].second.find(L"tree\\Photos\\test.rar") != std::wstring::npos &&
                  std::filesystem::is_regular_file(shell_log[0].second, ec) &&
                  !std::filesystem::is_directory(shell_log[0].second, ec);
    // No folder-open/shell-explore: the launched target is the file itself,
    // not its containing folder.
    if (rar_ok) {
        const std::wstring launched_name =
            std::filesystem::path(shell_log[0].second).filename().wstring();
        rar_ok = launched_name == L"test.rar";
    }
    ux.step_main(bw, "s16_activate_file_opens_extracted_file", rar_ok,
                 "dblclick test.rar extracts single entry and shell-opens the file (not its folder)");

    ux_dblclick_row(bw, find_row(L"test.rar"));
    ok = rar_ok && shell_log.size() == 2 && shell_log[1].first == L"open" &&
         shell_log[1].second != shell_log[0].second &&
         std::filesystem::is_regular_file(shell_log[1].second, ec);
    ux.step_main(bw, "s17_repeat_activation_unique_temp", ok,
                 "second activation extracts into a fresh unique temp path");

    std::filesystem::remove_all(fx, ec);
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
    bool ok = false;
    {
        const OptionsWindow::Layout lay = opts.layout();
        const int height_px = MulDiv(opts.logical_height(), ux.dpi, 96);
        const bool geom =
            lay.card_assoc.right <= lay.card_iface.left &&
            lay.card_iface.top == lay.card_assoc.top &&
            lay.card_iface.bottom <= lay.card_shell.top &&
            lay.card_assoc.bottom <= lay.card_about.top &&
            lay.card_shell.bottom <= lay.card_about.top &&
            lay.card_about.left == lay.card_assoc.left &&
            lay.card_about.right == lay.card_iface.right &&
            lay.about_button.bottom - lay.about_button.top == MulDiv(32, ux.dpi, 96) &&
            lay.btn_apply.bottom - lay.btn_apply.top == MulDiv(32, ux.dpi, 96) &&
            lay.btn_cancel.bottom - lay.btn_cancel.top == MulDiv(32, ux.dpi, 96) &&
            lay.btn_cancel.right <= lay.btn_apply.left && lay.status.top > lay.card_about.bottom &&
            lay.btn_apply.bottom <= height_px && lay.btn_cancel.left >= lay.status.left - 1;
        ok = opts.state_.assoc_on.size() == 9 && opts.state_.assoc_on[0] && geom;
        ux.step_options(opts, "s01_seed", ok,
                        "9 fake extensions seeded; two-column geometry");
    }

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

    {
        std::wstring opened;
        opts.open_url_seam_ = [&](const std::wstring& url, std::wstring&) {
            opened = url;
            return true;
        };
        const RECT about_btn = opts.layout().about_button;
        opts.handle_message(WM_LBUTTONDOWN, 0, ux_lp(ux_center(about_btn)));
        ok = opened == L"https://github.com/LightSuite/LightCompressor" && !opts.done_ &&
             about_btn.bottom - about_btn.top == MulDiv(32, ux.dpi, 96) &&
             about_btn.right - about_btn.left >= MulDiv(96, ux.dpi, 96);
        ux.step_options(opts, "s04b_about_button_explicit_shell", ok,
                        "About GitHub button uses explicit ShellExecute seam");
    }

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

    ux_click_row(win, 1);
    ux_key(win, VK_DELETE);
    bool ok = win.items_.size() == 1 && !win.status_is_error_ &&
              ux_flags_eq(win.folder_selected_flags_, {1});
    ux.step_main(win, "s01_delete_unstages_selected", ok,
                 "Delete on staged notes unstages it (highlight kept, no disk)");

    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.row_remove_rect(0)));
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
    ux_click_row(win, 2);
    ux_wheel(win, -120);
    bool ok = ux_flags_eq(win.folder_selected_flags_, {2}) && win.scroll_offset_ == 1 &&
              win.items_.size() == 2;
    ux.step_main(win, "s01_compress_state_snapshot", ok,
                 "selected backup row, scrolled 1, 2 staged");

    seed_browse_view(win, false);
    ux_click_row(win, 1);
    ok = win.browse_mode() && ux_flags_eq(win.folder_selected_flags_, {2}) &&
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
    bool ok = win.drag_select_active_ && win.drag_select_anchor_ == 3 &&
              !win.folder_has_selection();
    ux.step_main(win, "s01_empty_press_arms_marquee", ok,
                 "plain press on empty area clears and arms rubber band at last row");

    ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, ux_row_pt(win, 2));
    ok = win.drag_select_active_ && ux_flags_eq(win.folder_selected_flags_, {2, 3});
    ux.step_main(win, "s02_move_extends_band", ok,
                 "dragging to row 2 selects the band 2..3");

    ux_send(win, WM_LBUTTONUP, 0, ux_row_pt(win, 2));
    ok = !win.drag_select_active_ && ux_flags_eq(win.folder_selected_flags_, {2, 3});
    ux.step_main(win, "s03_up_releases_band_keeps_selection", ok,
                 "release ends marquee, keeps selection");

    {
        // Press (no release yet): the additive band stays armed until mouse-up.
        const POINT pt = ux_row_pt(win, 1);
        ux_send(win, WM_LBUTTONDOWN, MK_CONTROL | MK_LBUTTON, pt);
    }
    ok = ux_flags_eq(win.folder_selected_flags_, {1, 2, 3}) &&
         win.drag_select_active_ && win.drag_select_add_;
    ux.step_main(win, "s04_ctrl_press_keeps_base", ok,
                 "Ctrl press toggles row 1 and arms additive band");

    ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, ux_row_pt(win, 0));
    ok = ux_flags_eq(win.folder_selected_flags_, {0, 1, 2, 3});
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
    // The compression card owns the profile/format segmented controls; the
    // Add-to-archive dialog still confirms them before the job starts. Clicks are
    // exercised in the DEV-isolated devconfig flow (config writes stay sandboxed).
    win.profile_index_ = 3;
    const bool seg_layout = win.layout().profile_seg.right > win.layout().profile_seg.left &&
                            win.layout().fmt_seg.right > win.layout().fmt_seg.left &&
                            win.layout().profile_btn[0].right > win.layout().profile_btn[0].left &&
                            win.layout().profile_btn[4].right > win.layout().profile_btn[4].left &&
                            win.layout().btn_fmt_lcp.right > win.layout().btn_fmt_lcp.left &&
                            win.layout().btn_fmt_zip.right > win.layout().btn_fmt_zip.left;
    bool ok = win.profile_index_ == 3 && seg_layout;
    ux.step_main(win, "s01_profile_index_state", ok,
                 "compression card profile/format segments laid out; state preserved");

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

    // Compression card segments: profile + format clicks update state (DEV isolated).
    {
        const MainWindow::Layout lay = win.layout();
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.profile_btn[3]));
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(lay.btn_fmt_zip));
        ok = win.profile_index_ == 3 && win.use_zip_ && win.format_ext_ == L".zip" &&
             lay.profile_seg.right > lay.profile_seg.left &&
             lay.fmt_seg.right > lay.fmt_seg.left;
        ux.step_main(win, "s04b_compression_card_clicks", ok,
                     "profile + format segment clicks update state in the compression card");
    }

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

// ---- Resizable columns + pane splitter (DEV-isolated config) -----------------
// Drags go through the real mouse handlers; visibility toggling uses the same
// persisted state the header menu flips (the modal menu itself needs a live
// HWND). DEV config is snapshotted and restored; prod config is never touched.

void ux_flow_columns(UxRun& ux, const Theme& theme)
{
    lc_set_dev_mode(true);
    const std::wstring dev_path = config_file_path();
    const bool dev_existed = std::filesystem::exists(dev_path);
    const std::vector<unsigned char> dev_before = ux_read_file_bytes(dev_path);

    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    seed_folder_view(win, false, true);
    win.scroll_offset_ = 0;
    const int dpi = ux.dpi;
    auto dev_x = [&](int logical) { return MulDiv(logical, dpi, 96); };

    // s01: divider hit + row centerline geometry (checkbox centered in row).
    {
        const MainWindow::Layout lay = win.layout();
        const POINT pt{dev_x(lay.col_r[0]), (lay.col_header.top + lay.col_header.bottom) / 2};
        const RECT row = win.row_rect(0);
        const RECT box = win.row_checkbox_rect(0);
        const int row_cy = (row.top + row.bottom) / 2;
        const int box_cy = (box.top + box.bottom) / 2;
        const bool ok = win.header_divider_at(pt) == 0 && std::abs(box_cy - row_cy) <= 1 &&
                        lay.col_vis[0] && lay.col_vis[1] && lay.col_vis[3] && lay.col_vis[4] &&
                        lay.col_size_l > lay.col_r[0] &&
                        lay.col_size_l - lay.col_r[0] == 8 &&
                        win.header_divider_at(POINT{dev_x(lay.col_r[1]),
                                                    (lay.col_header.top + lay.col_header.bottom) / 2}) == 1;
        ux.step_main(win, "s01_divider_hit_and_row_center", ok,
                     "visible divider boundaries at Name|Size and Size|Type hit-tested; checkbox centerline == row centerline");
    }

    // s02: drag the Name|Size divider right by 30 logical px. Only Name's
    // stored width changes; right columns shift, no other stored width changes.
    {
        const int size_w_before = win.col_width_[1];
        const int name_w_before = win.col_width_[0];
        const int mod_w_before = win.col_width_[4];
        const MainWindow::Layout lay0 = win.layout();
        const int size_l0 = lay0.col_l[1];
        const int y = (lay0.col_header.top + lay0.col_header.bottom) / 2;
        const POINT down{dev_x(lay0.col_r[0]), y};
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, POINT{down.x + dev_x(30), y});
        ux_send(win, WM_LBUTTONUP, 0, POINT{down.x + dev_x(30), y});
        const MainWindow::Layout lay1 = win.layout();
        const bool ok = win.col_width_[0] == name_w_before + 30 &&
                        win.col_width_[1] == size_w_before &&
                        win.col_width_[4] == mod_w_before &&
                        win.col_drag_index_ == -1 &&
                        lay1.col_l[1] == size_l0 + 30 &&
                        lay1.col_r[4] - lay1.col_l[4] == mod_w_before &&
                        lay1.col_r[4] <= lay1.cols_view_r;
        ux.step_main(win, "s02_drag_column_divider", ok,
                     "drag sets Name width only; right columns shift, stored widths unchanged, no auto-fill");
    }

    // s02b: shrinking Name moves Size up next to it; every column keeps its
    // own explicit width and leftover space stays to the right.
    {
        const MainWindow::Layout lay0 = win.layout();
        const int name_r0 = lay0.col_r[0];
        const int size_l0 = lay0.col_l[1];
        const int size_w = win.col_width_[1];
        const int mod_w = win.col_width_[4];
        const int y = (lay0.col_header.top + lay0.col_header.bottom) / 2;
        const POINT down{dev_x(name_r0), y};
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, POINT{down.x - dev_x(40), y});
        ux_send(win, WM_LBUTTONUP, 0, POINT{down.x - dev_x(40), y});
        const MainWindow::Layout lay1 = win.layout();
        const bool ok = lay1.col_r[0] == name_r0 - 40 &&
                        lay1.col_l[1] == lay1.col_r[0] + 8 &&
                        lay1.col_l[1] == size_l0 - 40 &&
                        lay1.col_r[1] - lay1.col_l[1] == size_w &&
                        lay1.col_r[4] - lay1.col_l[4] == mod_w &&
                        (lay1.col_r[4] <= lay1.cols_view_r || lay1.hscroll_max > 0);
        ux.step_main(win, "s02b_shrink_name_size_next_to_it", ok,
                     "dragging Name|Size left moves Size up; left column shrinks only, no auto-fill");
    }

    // s03: splitter drag and a simulated window resize move panes but never
    // change any stored column width.
    int split_before = win.split_left_;
    {
        const int widths_before[6] = {win.col_width_[0], win.col_width_[1], win.col_width_[2],
                                      win.col_width_[3], win.col_width_[4], win.col_width_[5]};
        const MainWindow::Layout lay0 = win.layout();
        const int left0 = lay0.list_card.right - lay0.list_card.left;
        const POINT down = ux_center(lay0.splitter);
        ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ux_send(win, WM_MOUSEMOVE, MK_LBUTTON, POINT{down.x + dev_x(40), down.y});
        ux_send(win, WM_LBUTTONUP, 0, POINT{down.x + dev_x(40), down.y});
        const MainWindow::Layout lay1 = win.layout();
        const int left1 = lay1.list_card.right - lay1.list_card.left;
        bool widths_stable = true;
        for (int i = 0; i < 6; ++i)
            widths_stable = widths_stable && win.col_width_[i] == widths_before[i];
        win.test_client_size_ = {940, 610};
        const MainWindow::Layout lay_resized = win.layout();
        bool widths_stable_resized = true;
        for (int i = 0; i < 6; ++i)
            widths_stable_resized = widths_stable_resized && win.col_width_[i] == widths_before[i];
        const bool resized_view = (lay_resized.list_card.right - lay_resized.list_card.left) !=
                                  (lay1.list_card.right - lay1.list_card.left);
        win.test_client_size_ = {0, 0};
        const bool ok = win.split_left_ > split_before && left1 > left0 &&
                        lay1.profile_card.left > lay0.profile_card.left && widths_stable &&
                        widths_stable_resized && resized_view;
        ux.step_main(win, "s03_drag_pane_splitter", ok,
                     "splitter drag widens left pane, window resize relayouts; stored widths unchanged");
    }

    // s04: double-click splitter resets to the default split.
    {
        const POINT pt = ux_center(win.layout().splitter);
        ux_send(win, WM_LBUTTONDBLCLK, MK_LBUTTON, pt);
        const bool ok = win.split_left_ == 0;
        ux.step_main(win, "s04_dblclick_splitter_reset", ok, "double-click resets split");
    }

    // s05: double-click divider auto-fits Size to content.
    {
        const MainWindow::Layout lay = win.layout();
        const POINT pt{dev_x(lay.col_r[1]), (lay.col_header.top + lay.col_header.bottom) / 2};
        ux_send(win, WM_LBUTTONDBLCLK, MK_LBUTTON, pt);
        const bool ok = win.col_width_[1] >= 60 && win.col_width_[1] <= 900;
        ux.step_main(win, "s05_dblclick_divider_autofit", ok, "double-click auto-fits Size");
    }

    // s06: visibility toggle state + persistence round-trip (header-menu path).
    {
        win.col_visible_[3] = false;  // Type off, as the header menu would set
        win.split_left_ = 520;
        win.save_config();
        MainWindow win2;
        ux_init_main(win2, theme, ux.dpi);
        seed_folder_view(win2, false, false);
        win2.load_config();
        const MainWindow::Layout lay = win2.layout();
        const bool ok = !win2.col_visible_[3] && win2.col_visible_[0] &&
                        win2.split_left_ == 520 && !lay.col_vis[3] && lay.col_vis[1] &&
                        win2.col_width_[1] == win.col_width_[1] &&
                        lay.col_r[0] == win.layout().col_r[0] &&
                        lay.col_r[4] - lay.col_l[4] == win.col_width_[4] &&
                        (lay.col_r[4] <= lay.cols_view_r || lay.hscroll_max > 0);
        ux.step_main(win2, "s06_column_visibility_persist", ok,
                     "hidden Type + widths + split survive save/load; Name stays visible; no auto-fill");
    }

    // s07: Default (fit all columns) restores visible columns/order and fits
    // ALL visible columns including the last (no auto-fill to pane edge).
    const int fit_last_default = [&]() {
        MainWindow tmp;
        ux_init_main(tmp, theme, ux.dpi);
        seed_folder_view(tmp, false, false);
        tmp.auto_fit_column(4);
        return tmp.col_width_[4];
    }();
    {
        for (int i = 0; i < 6; ++i)
            win.col_width_[i] = 500;
        win.reset_columns_default();
        const MainWindow::Layout lay = win.layout();
        bool all_fit = true;
        for (int c = 0; c < 6; ++c) {
            if (c == 2 || c == 5)
                continue;
            all_fit = all_fit && win.col_width_[c] < 500 &&
                      win.col_width_[c] >= kColumnMinW[c];
        }
        const bool ok = win.col_visible_[3] && win.col_width_[0] >= 110 &&
                        win.col_width_[1] >= 60 && lay.col_vis[4] &&
                        win.col_width_[4] == fit_last_default &&
                        lay.col_r[4] - lay.col_l[4] == win.col_width_[4] &&
                        (lay.col_r[4] <= lay.cols_view_r || lay.hscroll_max > 0) && all_fit;
        ux.step_main(win, "s07_default_fit_all_columns", ok,
                     "Default restores columns; Size All/fit-all includes last (explicit widths, no stretch)");
    }

    // s08: browse mode exposes Packed/CRC32; hiding Packed reflows later
    // columns left with stored widths untouched (no fill-to-edge).
    {
        seed_browse_view(win, false);
        const int widths_before[6] = {win.col_width_[0], win.col_width_[1], win.col_width_[2],
                                      win.col_width_[3], win.col_width_[4], win.col_width_[5]};
        const MainWindow::Layout lay0 = win.layout();
        win.col_visible_[2] = false;
        const MainWindow::Layout lay1 = win.layout();
        const bool ok = lay0.col_vis[2] && lay0.col_vis[5] && !lay1.col_vis[2] &&
                        win.col_width_[0] == widths_before[0] &&
                        win.col_width_[1] == widths_before[1] &&
                        win.col_width_[3] == widths_before[3] &&
                        win.col_width_[4] == widths_before[4] &&
                        win.col_width_[5] == widths_before[5] &&
                        lay1.col_l[5] < lay0.col_l[5] &&
                        lay1.col_r[5] - lay1.col_l[5] == win.col_width_[5];
        ux.step_main(win, "s08_browse_packed_crc_columns", ok,
                     "browse Packed hidden: later columns shift left, stored widths and explicit CRC width kept");
    }

    // s08b: column alignment has one shared spec for header + cells (Name/Type/
    // Modified left; Size/Packed/CRC32 right) and actually rasterizes aligned.
    {
        MainWindow wa;
        ux_init_main(wa, theme, ux.dpi);
        seed_browse_view(wa, false);
        wa.reset_columns_default();
        const MainWindow::Layout lay = wa.layout();
        const bool expected_right[6] = {false, false, false, false, false, false};
        bool spec_ok = true;
        for (int c = 0; c < 6; ++c) {
            spec_ok = spec_ok && kColumnSpecs[c].label != nullptr &&
                      column_align_flag(c) == (expected_right[c] ? DT_RIGHT : DT_LEFT);
        }
        bool pixels_ok = false;
        DibDC d;
        if (d.create(scaled(MainWindow::kLogicalWidth, ux.dpi),
                     scaled(MainWindow::kLogicalHeight, ux.dpi), theme.card)) {
            wa.paint(d.mem);
            const uint32_t bg = ((static_cast<uint32_t>(theme.card) & 0xffu) << 16) |
                                (static_cast<uint32_t>(theme.card) & 0xff00u) |
                                ((static_cast<uint32_t>(theme.card) >> 16) & 0xffu);
            auto ink_bounds = [&](int col, const RECT& band, int& out_l, int& out_r) {
                const int x0 = std::max(dev_x(lay.col_l[col]), dev_x(lay.cols_view_l)) +
                               scaled(1, ux.dpi);
                const int x1 = std::min(dev_x(lay.col_r[col]), dev_x(lay.cols_view_r)) -
                               scaled(2, ux.dpi);
                const int y0 = band.top + scaled(3, ux.dpi);
                const int y1 = band.bottom - scaled(3, ux.dpi);
                out_l = x1;
                out_r = x0 - 1;
                for (int y = y0; y < y1; ++y) {
                    for (int x = x0; x < x1; ++x) {
                        const uint32_t p = d.at(x, y);
                        const int dr = static_cast<int>((p >> 16) & 0xff) -
                                       static_cast<int>((bg >> 16) & 0xff);
                        const int dg = static_cast<int>((p >> 8) & 0xff) -
                                       static_cast<int>((bg >> 8) & 0xff);
                        const int db = static_cast<int>(p & 0xff) -
                                       static_cast<int>(bg & 0xff);
                        if (std::abs(dr) + std::abs(dg) + std::abs(db) > 24) {
                            out_l = std::min(out_l, x);
                            out_r = std::max(out_r, x);
                        }
                    }
                }
            };
            const RECT hdr = lay.col_header;
            const RECT cell = wa.row_rect(1);
            pixels_ok = true;
            for (int c = 0; c < 6; ++c) {
                int hl = 0, hr = 0, cl = 0, cr = 0;
                ink_bounds(c, hdr, hl, hr);
                ink_bounds(c, cell, cl, cr);
                const int x0 = dev_x(lay.col_l[c]);
                const int x1 = dev_x(lay.col_r[c]);
                const int edge = scaled(8, ux.dpi);
                const int margin = scaled(6, ux.dpi);
                const bool right = expected_right[c];
                const bool h_ok = right ? (hr >= x1 - edge && hl > x0 + margin)
                                        : (hl <= x0 + edge && hr < x1 - margin);
                const bool c_ok = right ? (cr >= x1 - edge && cl > x0 + margin)
                                        : (cl <= x0 + edge && cr < x1 - margin);
                pixels_ok = pixels_ok && hl <= hr && cl <= cr && h_ok && c_ok;
            }
            d.destroy();
        }
        ux.step_main(wa, "s08b_column_alignment_shared",
                     spec_ok && pixels_ok,
                     "header/cell alignment from shared spec: all columns left-aligned");
    }

    // s08d: column chooser/header menu check slot leaves a clear gap before
    // the label; layout width and paint read the same menu constants.
    {
        MainWindow wm;
        ux_init_main(wm, theme, ux.dpi);
        std::vector<MenuEntry> items;
        for (int c = 0; c < 6; ++c)
            append_menu_item(items, 2200 + c, kColumnSpecs[c].label, L"", true, c != 1);
        append_menu_separator(items);
        append_menu_item(items, 2297, L"Size Column to Fit", L"", true, false);
        append_menu_item(items, 2298, L"Size All Columns to Fit", L"", true, false);
        append_menu_item(items, 2299, L"Default (fit all columns)", L"", true, false);
        int width = 0, height = 0;
        std::vector<RECT> rects;
        menu_layout(items, ux.dpi, wm.font_label_, wm.font_control_, 240, width, height, rects);
        const int gap = kMenuLabelX - (kMenuGlyphX + kMenuGlyphW);
        const int widest = scaled(kMenuLabelX, ux.dpi) +
                           text_measure(wm.font_label_, L"Default (fit all columns)").cx +
                           scaled(kMenuRightPad, ux.dpi);
        const bool ok = gap >= 8 && kMenuGlyphW == 16 &&
                        width >= widest && rects.size() == items.size() &&
                        height > 0;
        ux.step_main(wm, "s08d_header_menu_check_spacing", ok,
                     "header menu check mark -> label gap 8 logical px; layout reserves check slot + gap");
    }

    // s08c: archive/open fallback recognizes exactly the supported list
    // (browse/extract formats incl. read-only + .001), never unsupported legacy.
    {
        const bool ok = looks_like_archive(L"backup.lcp") && looks_like_archive(L"a.zip") &&
                        looks_like_archive(L"a.zipx") && looks_like_archive(L"a.7z") &&
                        looks_like_archive(L"a.rar") && looks_like_archive(L"a.tar") &&
                        looks_like_archive(L"a.tar.gz") && looks_like_archive(L"a.tgz") &&
                        looks_like_archive(L"a.tar.bz2") && looks_like_archive(L"a.tar.xz") &&
                        looks_like_archive(L"a.tar.zst") && looks_like_archive(L"a.tar.lz4") &&
                        looks_like_archive(L"a.tar.br") && looks_like_archive(L"a.gz") &&
                        looks_like_archive(L"a.bz2") && looks_like_archive(L"a.xz") &&
                        looks_like_archive(L"a.zst") && looks_like_archive(L"a.lz4") &&
                        looks_like_archive(L"a.br") && looks_like_archive(L"a.lzma") &&
                        looks_like_archive(L"a.cab") && looks_like_archive(L"a.iso") &&
                        looks_like_archive(L"a.001") && !looks_like_archive(L"a.tz") &&
                        !looks_like_archive(L"a.Z") && !looks_like_archive(L"a.lzh") &&
                        !looks_like_archive(L"a.lz") && !looks_like_archive(L"a.txt");
        ux.step_main(win, "s08c_supported_archive_exts", ok,
                     "open-as-archive recognizes all 23 supported formats and rejects .tz/.Z/.lzh/.lz");
    }

    // s09: no drift — stored widths/boundaries are stable across splitter and
    // pane/window resizes; leftover space stays to the right (no squeeze).
    {
        MainWindow win3;
        ux_init_main(win3, theme, ux.dpi);
        seed_folder_view(win3, false, false);
        win3.reset_columns_default();
        win3.col_width_[0] = 150;
        win3.col_width_[1] = 84;
        const MainWindow::Layout lay0 = win3.layout();
        const int boundary = lay0.col_r[0];
        const int size_l = lay0.col_l[1];
        const int widths_before[6] = {win3.col_width_[0], win3.col_width_[1], win3.col_width_[2],
                                      win3.col_width_[3], win3.col_width_[4], win3.col_width_[5]};
        bool ok = lay0.col_r[0] == boundary && boundary == lay0.col_l[0] + 150 &&
                  size_l - boundary == 8;
        win3.split_left_ = 560;  // narrower left pane: relayout only
        const MainWindow::Layout layS = win3.layout();
        ok = ok && layS.col_r[0] == boundary &&
             layS.col_r[4] - layS.col_l[4] == win3.col_width_[4] &&
             layS.col_r[4] <= layS.cols_view_r;
        win3.test_client_size_ = {900, 600};  // simulated window resize
        const MainWindow::Layout layW = win3.layout();
        bool widths_same = true;
        for (int i = 0; i < 6; ++i)
            widths_same = widths_same && win3.col_width_[i] == widths_before[i];
        ok = ok && widths_same && layW.col_r[0] - layW.col_l[0] == 150 &&
             layW.col_r[1] - layW.col_l[1] == 84;
        win3.test_client_size_ = {0, 0};
        win3.split_left_ = 0;  // back to default pane
        const MainWindow::Layout layBack = win3.layout();
        ok = ok && layBack.col_r[0] == boundary && widths_same &&
             layBack.col_r[4] <= layBack.cols_view_r;
        ux.step_main(win3, "s09_boundary_no_drift", ok,
                     "boundaries/widths identical after relayout/splitter/window resize; no squeeze");
    }

    // s10: no auto-fill — default browse table leaves empty space to the right;
    // wide explicit columns overflow and horizontal scrolling shifts header and
    // cell rects together (same lay.col_l/col_r source).
    {
        MainWindow win4;
        ux_init_main(win4, theme, ux.dpi);
        seed_browse_view(win4, false);
        win4.reset_columns_default();
        const MainWindow::Layout lay0 = win4.layout();
        bool ok = lay0.col_vis[5] &&
                  lay0.col_r[5] - lay0.col_l[5] == win4.col_width_[5] &&
                  lay0.col_r[5] < lay0.cols_view_r && lay0.hscroll_max == 0;
        for (int c = 0; c < 6; ++c)
            win4.col_width_[c] = 300;
        const MainWindow::Layout wide = win4.layout();
        const int expected_total = 6 * 300 + 5 * 8;
        ok = ok && wide.hscroll_max == expected_total - (wide.cols_view_r - wide.cols_view_l) &&
             wide.cols_total_w == expected_total && wide.hscroll_max > 0;
        win4.hscroll_offset_ = 40;
        const MainWindow::Layout scrolled = win4.layout();
        bool shifted = true;
        for (int c = 0; c < 6; ++c) {
            shifted = shifted && scrolled.col_l[c] == wide.col_l[c] - 40 &&
                      scrolled.col_r[c] == wide.col_r[c] - 40 &&
                      scrolled.col_r[c] - scrolled.col_l[c] == 300;
        }
        ok = ok && shifted && scrolled.hscroll_offset == 40;
        // Scrollbar drag also moves the same offset and keeps explicit widths.
        win4.hscroll_offset_ = 0;
        const MainWindow::Layout before_drag = win4.layout();
        ux_send(win4, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(before_drag.scrollbar_h));
        ux_send(win4, WM_LBUTTONUP, 0, ux_center(before_drag.scrollbar_h));
        const MainWindow::Layout after_drag = win4.layout();
        bool widths_kept = true;
        for (int c = 0; c < 6; ++c)
            widths_kept = widths_kept && win4.col_width_[c] == 300;
        ok = ok && win4.hscroll_offset_ > 0 && widths_kept &&
             after_drag.col_l[0] == before_drag.col_l[0] - after_drag.hscroll_offset;
        ux.step_main(win4, "s10_no_autofill_hscroll_aligned", ok,
                     "last column keeps explicit width, leftover allowed; overflow pans header+cells together");
    }

    // s11: drag Name header past Modified -> Name becomes last column, cells
    // follow (Name cells under the new Name header), order persists on reload.
    {
        MainWindow win5;
        ux_init_main(win5, theme, ux.dpi);
        seed_folder_view(win5, false, false);
        win5.reset_columns_default();
        const MainWindow::Layout lay0 = win5.layout();
        const int y = (lay0.col_header.top + lay0.col_header.bottom) / 2;
        const POINT down{lay0.col_l[0] + dev_x(10), y};
        const POINT drop{lay0.col_r[4] - dev_x(2), y};
        ux_send(win5, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ux_send(win5, WM_MOUSEMOVE, MK_LBUTTON, POINT{(down.x + drop.x) / 2, y});
        ux_send(win5, WM_MOUSEMOVE, MK_LBUTTON, drop);
        ux.step_main(win5, "s11a_header_drag_feedback", win5.col_header_dragging_,
                     "drag past threshold shows dragged pill/insertion feedback");
        const int widths_before[6] = {win5.col_width_[0], win5.col_width_[1], win5.col_width_[2],
                                      win5.col_width_[3], win5.col_width_[4], win5.col_width_[5]};
        ux_send(win5, WM_LBUTTONUP, 0, drop);
        const MainWindow::Layout lay1 = win5.layout();
        bool widths_kept = true;
        for (int i = 0; i < 6; ++i)
            widths_kept = widths_kept && win5.col_width_[i] == widths_before[i];
        bool ok = lay1.col_vis[0] && lay1.col_l[0] > lay1.col_l[4] &&
             lay1.col_r[0] - lay1.col_l[0] == widths_before[0] &&
             lay1.col_r[0] <= lay1.cols_view_r && widths_kept &&
             win5.col_header_drag_id_ == -1;
        win5.save_config();
        MainWindow win6;
        ux_init_main(win6, theme, ux.dpi);
        seed_folder_view(win6, false, false);
        win6.load_config();
        ok = ok && win6.col_order_[0] == win5.col_order_[0] &&
             win6.col_order_[1] == win5.col_order_[1] &&
             win6.col_order_[2] == win5.col_order_[2] &&
             win6.col_order_[3] == win5.col_order_[3] &&
             win6.col_order_[4] == win5.col_order_[4] &&
             win6.col_order_[5] == win5.col_order_[5] &&
             win6.layout().col_l[0] > win6.layout().col_l[4];
        ux.step_main(win6, "s11_header_drag_reorders_name_last", ok,
                     "Name dropped after Modified: cells follow, order persisted");
    }

    // s12: click header without drag still sorts (Size), second click flips.
    {
        MainWindow win7;
        ux_init_main(win7, theme, ux.dpi);
        seed_folder_view(win7, false, false);
        const MainWindow::Layout lay = win7.layout();
        const POINT pt{dev_x((lay.col_l[1] + lay.col_r[1]) / 2),
                       (lay.col_header.top + lay.col_header.bottom) / 2};
        ux_send(win7, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win7, WM_LBUTTONUP, 0, pt);
        bool ok = win7.sort_key_ == MainWindow::SortKey::Size && win7.sort_ascending_;
        ux_send(win7, WM_LBUTTONDOWN, MK_LBUTTON, pt);
        ux_send(win7, WM_LBUTTONUP, 0, pt);
        ok = ok && win7.sort_key_ == MainWindow::SortKey::Size && !win7.sort_ascending_ &&
             win7.col_order_[0] == 0;
        ux.step_main(win7, "s12_click_header_sorts", ok,
                     "header click (no drag) sorts by Size, toggles direction, order untouched");
    }

    // s13: Default (fit all columns) restores default order + fills pane.
    {
        MainWindow win8;
        ux_init_main(win8, theme, ux.dpi);
        seed_folder_view(win8, false, false);
        win8.col_order_[0] = 4;
        win8.col_order_[4] = 0;
        win8.col_visible_[3] = false;
        for (int i = 0; i < 6; ++i)
            win8.col_width_[i] = 500;
        win8.reset_columns_default();
        const MainWindow::Layout lay = win8.layout();
        bool ok = win8.col_order_[0] == 0 && win8.col_order_[1] == 1 &&
                  win8.col_order_[2] == 2 && win8.col_order_[3] == 3 &&
                  win8.col_order_[4] == 4 && win8.col_order_[5] == 5 &&
                  win8.col_visible_[3] && lay.col_vis[0] && lay.col_vis[4] &&
                  win8.col_width_[4] == fit_last_default &&
                  win8.col_width_[4] < 500 &&
                  lay.col_r[4] - lay.col_l[4] == win8.col_width_[4] &&
                  lay.col_r[4] <= lay.cols_view_r;
        ux.step_main(win8, "s13_default_restores_order", ok,
                     "Default resets order/visibility/widths and fits all visible columns incl. last");
    }

    // s14-s16: contract checks at 100% / 150% / 200% DPI (96 / 144 / 192):
    // move (reorder), resize (divider, splitter, window), fit one/fit all/default,
    // persistence round-trip, header/cell shared rects and overflow pans together.
    const int test_dpis[3] = {96, 144, 192};
    const char* dpi_steps[3] = {"s14_columns_dpi100", "s15_columns_dpi150",
                                "s16_columns_dpi200"};
    for (int di = 0; di < 3; ++di) {
        const int dpiT = test_dpis[di];
        auto pxT = [&](int logical) { return MulDiv(logical, dpiT, 96); };
        MainWindow dw;
        ux_init_main(dw, theme, dpiT);
        seed_folder_view(dw, false, false);
        dw.reset_columns_default();
        // Explicit widths + order round-trip; layout width equals stored width.
        dw.col_width_[0] = 185;
        dw.col_width_[1] = 72;
        dw.col_width_[3] = 96;
        dw.col_width_[4] = 118;
        dw.col_order_[0] = 4;
        dw.col_order_[4] = 0;
        dw.col_visible_[3] = false;
        dw.save_config();
        MainWindow dw2;
        ux_init_main(dw2, theme, dpiT);
        seed_folder_view(dw2, false, false);
        dw2.load_config();
        const int widths_saved[6] = {185, 72, 76, 96, 118, 56};
        bool ok = dw2.col_order_[0] == 4 && dw2.col_order_[4] == 0 &&
                  !dw2.col_visible_[3] && dw2.col_visible_[0];
        for (int c = 0; c < 6; ++c)
            ok = ok && dw2.col_width_[c] == widths_saved[c];
        const MainWindow::Layout dl0 = dw2.layout();
        bool rect_match = true;
        for (int c = 0; c < 6; ++c) {
            if (!dl0.col_vis[c])
                continue;
            rect_match = rect_match &&
                         dl0.col_r[c] - dl0.col_l[c] ==
                             std::clamp(dw2.col_width_[c], kColumnMinW[c], kColumnMaxW);
        }
        // Divider drag (first visible column = Modified after the order swap):
        // only the left column changes; the next visible column shifts right.
        const int y = (dl0.col_header.top + dl0.col_header.bottom) / 2;
        const int c_first = dw2.col_order_[0];
        const int w_first = dw2.col_width_[c_first];
        const int w_size = dw2.col_width_[1];
        const int w_name = dw2.col_width_[0];
        const POINT down{pxT(dl0.col_r[c_first]), y};
        ux_send(dw2, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ux_send(dw2, WM_MOUSEMOVE, MK_LBUTTON, POINT{down.x + pxT(24), y});
        ux_send(dw2, WM_LBUTTONUP, 0, POINT{down.x + pxT(24), y});
        const MainWindow::Layout dl1 = dw2.layout();
        const bool drag_ok = dw2.col_width_[c_first] == w_first + 24 &&
                             dw2.col_width_[1] == w_size && dw2.col_width_[0] == w_name &&
                             dl1.col_r[c_first] - dl1.col_l[c_first] == w_first + 24 &&
                             dl1.col_l[1] == dl1.col_r[c_first] + 8;
        // Splitter and simulated window resize do not change stored widths.
        const int split0 = dw2.split_left_;
        const POINT sd = ux_center(dl1.splitter);
        ux_send(dw2, WM_LBUTTONDOWN, MK_LBUTTON, sd);
        ux_send(dw2, WM_MOUSEMOVE, MK_LBUTTON, POINT{sd.x + pxT(30), sd.y});
        ux_send(dw2, WM_LBUTTONUP, 0, POINT{sd.x + pxT(30), sd.y});
        dw2.test_client_size_ = {920, 600};
        const MainWindow::Layout dl2 = dw2.layout();
        const bool resize_ok = dw2.split_left_ != split0 &&
                               dw2.col_width_[c_first] == w_first + 24 &&
                               dw2.col_width_[1] == w_size && dw2.col_width_[0] == w_name &&
                               dl2.col_r[c_first] - dl2.col_l[c_first] == w_first + 24;
        dw2.test_client_size_ = {0, 0};
        // Fit one = widest header/cell + margins; fit all includes last; default
        // resets order/visibility/widths and fits all visible columns.
        MainWindow dfit;
        ux_init_main(dfit, theme, dpiT);
        seed_folder_view(dfit, false, false);
        dfit.reset_columns_default();
        dfit.col_width_[4] = 500;
        dfit.auto_fit_column(4);
        const int fit_last = dfit.col_width_[4];
        bool fit_ok = fit_last >= kColumnMinW[4] && fit_last < 500 && fit_last <= 500;
        for (int c = 0; c < 6; ++c)
            dfit.col_width_[c] = 500;
        dfit.auto_fit_all_columns();
        fit_ok = fit_ok && dfit.col_width_[4] == fit_last;
        for (int c = 0; c < 6; ++c) {
            if (c == 2 || c == 5)
                continue;
            fit_ok = fit_ok && dfit.col_width_[c] < 500 &&
                     dfit.col_width_[c] >= kColumnMinW[c];
        }
        dfit.col_order_[0] = 4;
        dfit.col_order_[4] = 0;
        dfit.col_visible_[3] = false;
        for (int c = 0; c < 6; ++c)
            dfit.col_width_[c] = 500;
        dfit.reset_columns_default();
        const MainWindow::Layout dfl = dfit.layout();
        fit_ok = fit_ok && dfit.col_order_[0] == 0 && dfit.col_visible_[3] &&
                 dfit.col_width_[4] == fit_last &&
                 dfl.col_r[4] - dfl.col_l[4] == fit_last &&
                 (dfl.col_r[4] <= dfl.cols_view_r || dfl.hscroll_max > 0);
        // Overflow horizontal scroll shifts header + cells together.
        MainWindow dscroll;
        ux_init_main(dscroll, theme, dpiT);
        seed_browse_view(dscroll, false);
        dscroll.reset_columns_default();
        for (int c = 0; c < 6; ++c)
            dscroll.col_width_[c] = 260;
        const MainWindow::Layout ds0 = dscroll.layout();
        const int view_w = ds0.cols_view_r - ds0.cols_view_l;
        bool scroll_ok = ds0.hscroll_max == (6 * 260 + 5 * 8) - view_w &&
                         ds0.hscroll_max > 0;
        dscroll.hscroll_offset_ = 48;
        const MainWindow::Layout ds1 = dscroll.layout();
        bool same_shift = true;
        for (int c = 0; c < 6; ++c)
            same_shift = same_shift && ds1.col_l[c] == ds0.col_l[c] - 48 &&
                         ds1.col_r[c] == ds0.col_r[c] - 48 &&
                         ds1.col_r[c] - ds1.col_l[c] == 260;
        scroll_ok = scroll_ok && same_shift;
        // No overlaps: gap between adjacent visible columns stays 8 logical.
        bool gaps_ok = true;
        for (int i = 1; i < 6; ++i)
            gaps_ok = gaps_ok && ds1.col_l[i] == ds1.col_r[i - 1] + 8;
        scroll_ok = scroll_ok && gaps_ok;
        ux.step_main(win, dpi_steps[di],
                     ok && rect_match && drag_ok && resize_ok && fit_ok && scroll_ok,
                     std::string("dpi=") + std::to_string(dpiT) +
                         " reorder/width persist, divider changes left only, splitter/window resize stable, "
                         "fit-all includes last, hscroll header+cells shifted together, no overlap");
    }

    // Restore DEV config snapshot; prod untouched (DEV mode all along).
    lc_set_dev_mode(true);
    if (dev_existed) {
        FILE* f = _wfopen(dev_path.c_str(), L"wb");
        if (f) {
            if (!dev_before.empty())
                std::fwrite(dev_before.data(), 1, dev_before.size(), f);
            std::fclose(f);
        }
    } else {
        _wremove(dev_path.c_str());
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
    ux_click_row(win, 2);  // archive row
    ux_send(win, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(win.layout().btn_test));
    const bool started_test = win.running_ &&
                              win.job_mode_ == MainWindow::JobMode::Test &&
                              win.job_archive_path_ == L"C:\\fake\\demo\\backup-2026.lcp";
    ux_settle_job(win);
    ok = started_test && !win.running_ && win.job_mode_ == MainWindow::JobMode::None &&
         win.status_is_error_ && !win.status_text_.empty();
    ux.step_main(win, "s02_test_button_fake_archive_fails_clean", ok,
                 "Test button on selected fake archive: real read-only test job settles to error");

    ux_click_row(win, 1);  // regular file, no archive selected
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
    bool ok = win.current_dir_ == sub.wstring() && win.folder_rows_.size() == 18 &&
              win.folder_rows_[0].kind != FolderRowKind::Up;
    ux.step_main(win, "s01_real_fixture_listed", ok,
                 "real listing: 18 synthetic files (no Up row)");

    const int vis = win.visible_row_count();
    const int max_off = std::max(0, 18 - vis);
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
    ok = win.current_dir_ == fixture.wstring() && win.folder_rows_.size() == 2 &&
         win.folder_rows_[0].kind == FolderRowKind::Folder &&
         win.folder_rows_[0].name == L"sub" &&
         win.folder_rows_[1].name == L"root-file.txt";
    ux.step_main(win, "s08_up_button_navigates_to_parent", ok,
                 "Up button goes to fixture root (sub folder + root-file.txt)");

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
    ok = long_dir.size() > 60 && longw.folder_rows_.size() == 4;
    ux.step_main(longw, "s06_long_names_seed", ok,
                 "long dir + long folder/file/archive names seeded");

    ux_dblclick_row(longw, 0);
    ok = longw.current_dir_ == long_dir && longw.status_is_error_ &&
         ux_has(longw.status_text_, L"Folder not found");
    ux.step_main(longw, "s07_long_names_fake_folder_rejected", ok,
                 "double-click long fake folder: clean error, dir unchanged");

    ux_click_row(longw, 1);
    ux_send(longw, WM_LBUTTONDOWN, MK_LBUTTON, ux_center(longw.layout().btn_test));
    ok = longw.status_is_error_ && ux_has(longw.status_text_, L"Add an archive") &&
         !longw.running_;
    ux.step_main(longw, "s08_long_names_test_no_archive_clean_error", ok,
                 "Test with non-archive selected: clean error");

    // s09: Win11 caption buttons: 46x32 logical rects flush to the window top and
    // right edges (close rightmost, then max/restore, min), contiguous, and hit/
    // pressed state uses the same layout rects at 100/150/200% DPI.
    bool cap_ok = true;
    for (int dpiC : {96, 144, 192}) {
        MainWindow cw;
        ux_init_main(cw, theme, dpiC);
        seed_folder_view(cw, false, false);
        const MainWindow::Layout lay = cw.layout();
        const int W = MulDiv(MainWindow::kLogicalWidth, dpiC, 96);
        const int cw_px = MulDiv(46, dpiC, 96);
        const int ch_px = MulDiv(32, dpiC, 96);
        cap_ok = cap_ok && lay.caption_close.right == W &&
                 lay.caption_close.left == W - cw_px && lay.caption_close.top == 0 &&
                 lay.caption_close.bottom == ch_px &&
                 lay.caption_max.right == lay.caption_close.left &&
                 lay.caption_max.left == lay.caption_close.left - cw_px &&
                 lay.caption_max.top == 0 && lay.caption_max.bottom == ch_px &&
                 lay.caption_min.right == lay.caption_max.left &&
                 lay.caption_min.left == lay.caption_max.left - cw_px &&
                 lay.caption_min.top == 0 && lay.caption_min.bottom == ch_px;
        // Press inside each full rect (including the top-right corner pixel of
        // close) sets the shared pressed state; release clears it.
        const POINT close_top_right{lay.caption_close.right - 1, lay.caption_close.top};
        ux_send(cw, WM_LBUTTONDOWN, MK_LBUTTON, close_top_right);
        bool press = cw.caption_pressed_ == 2;
        ux_send(cw, WM_LBUTTONUP, 0, close_top_right);
        press = press && cw.caption_pressed_ == -1;
        const POINT min_pt = ux_center(lay.caption_min);
        ux_send(cw, WM_LBUTTONDOWN, MK_LBUTTON, min_pt);
        press = press && cw.caption_pressed_ == 0;
        ux_send(cw, WM_LBUTTONUP, 0, min_pt);
        const POINT max_pt = ux_center(lay.caption_max);
        ux_send(cw, WM_LBUTTONDOWN, MK_LBUTTON, max_pt);
        press = press && cw.caption_pressed_ == 1;
        ux_send(cw, WM_LBUTTONUP, 0, max_pt);
        cap_ok = cap_ok && press && cw.caption_pressed_ == -1;
    }
    ux.step_main(empty, "s09_caption_buttons_win11_rects", cap_ok,
                 "46x32 logical caption rects flush top/right at 96/144/192 DPI; shared hit/press rects");

    // s10: folder-view navigation resets selection; activating a directory
    // navigates (no shell), activating a file shell-opens the file itself.
    std::error_code ec;
    const std::filesystem::path fdir =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"edges-folder", ec);
    std::filesystem::remove_all(fdir, ec);
    std::filesystem::create_directories(fdir / L"sub", ec);
    {
        std::ofstream f(fdir / L"plain.txt", std::ios::binary);
        f << "plain folder fixture";
    }
    MainWindow fw;
    ux_init_main(fw, theme, ux.dpi);
    std::vector<std::pair<std::wstring, std::wstring>> flog;
    fw.shell_execute_seam_ = [&](const std::wstring& verb, const std::wstring& path) {
        flog.emplace_back(verb, path);
        return true;
    };
    fw.current_dir_ = fdir.wstring();
    fw.refresh_folder_view();
    const int sub_row = (!fw.folder_rows_.empty() &&
                         fw.folder_rows_[0].name == L"sub") ? 0 : -1;
    fw.folder_select_only(sub_row >= 0 ? sub_row : 0);
    ux_dblclick_row(fw, sub_row >= 0 ? sub_row : 0);
    const bool nav_ok = sub_row == 0 &&
                        fw.current_dir_ == (fdir / L"sub").wstring() &&
                        !fw.folder_has_selection() && fw.folder_selected_ == -1 &&
                        flog.empty();
    fw.folder_go_up();
    int file_row = -1;
    for (int i = 0; i < static_cast<int>(fw.folder_rows_.size()); ++i)
        if (fw.folder_rows_[i].name == L"plain.txt")
            file_row = i;
    ux_dblclick_row(fw, file_row);
    const bool file_ok = file_row >= 0 && flog.size() == 1 &&
                         flog[0].first == L"open" &&
                         flog[0].second == (fdir / L"plain.txt").wstring() &&
                         flog[0].second != fdir.wstring();
    ux.step_main(fw, "s10_folder_activate_nav_vs_file_open", nav_ok && file_ok,
                 "folder dblclick navigates and clears selection; file dblclick shell-opens the file");
    std::filesystem::remove_all(fdir, ec);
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

    ux_click_row(win, 2);  // archive row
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
    ok = opts.applied_ && opts.done_ && !opts.applying_ &&
         std::wcscmp(opts.apply_label(), L"Done") == 0 && lc_dev_mode();
    ux.step_options(opts, "s06_options_apply_walled_in_dev", ok,
                    "Apply in DEV finishes without registry/shortcut/MSIX writes; Applying state settled to Done");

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
    ux_not_covered(ux, "shell_native_progress_dialog",
                   "OS-owned IProgressDialog; shell launch + fake seam covered by extract flow");

    std::filesystem::remove_all(sandbox, ec);
    lc_set_dev_sandbox_root(L"");
    lc_set_dev_mode(false);
}

// ---- Extraction + native IProgressDialog seam: success, failure, cancel ----
struct FakeProgressLog {
    std::vector<std::wstring> events;
    std::wstring title;
    int start_count = 0;
    int stop_count = 0;
    bool cancel_flag = false;
};

class FakeProgressDialogSink final : public lc::ui::ProgressDialogSink {
public:
    explicit FakeProgressDialogSink(FakeProgressLog* log) : log_(log) {}
    bool start(HWND, const std::wstring& title) override
    {
        ++log_->start_count;
        log_->title = title;
        log_->events.push_back(L"SetTitle:" + title);
        log_->events.push_back(L"StartProgressDialog");
        return true;
    }
    void set_line(const std::wstring& line) override
    {
        log_->events.push_back(L"SetLine:" + line);
    }
    void set_progress64(std::uint64_t done, std::uint64_t total) override
    {
        wchar_t buf[96] = {};
        swprintf_s(buf, L"SetProgress64:%llu/%llu",
                   static_cast<unsigned long long>(done),
                   static_cast<unsigned long long>(total));
        log_->events.push_back(buf);
    }
    bool has_user_cancelled() override
    {
        log_->events.push_back(L"HasUserCancelled");
        return log_->cancel_flag;
    }
    void stop() override
    {
        ++log_->stop_count;
        log_->events.push_back(L"StopProgressDialog");
    }

private:
    FakeProgressLog* log_;
};

bool fake_log_has(const FakeProgressLog& log, const std::wstring& event)
{
    return std::find(log.events.begin(), log.events.end(), event) != log.events.end();
}

void ux_flow_extract(UxRun& ux, const Theme& theme)
{
    MainWindow seam_win;
    ux_init_main(seam_win, theme, ux.dpi);
    // Success: title from archive basename, current file line, byte progress
    // (including an unknown total=0 update), HasUserCancelled polled, Stop
    // called once on finish.
    {
        FakeProgressLog log;
        lc::ui::ExtractionProgressSession s(std::make_unique<FakeProgressDialogSink>(&log));
        s.start(nullptr, lc::ui::progress_extract_title(L"C:\\fake\\demo\\backup-2026.zip"));
        s.report(L"docs/report.txt", 100, 1000);
        s.pump();
        s.report(L"docs/report.txt", 600, 1000);
        s.pump();
        s.report(L"docs/photo.jpg", 1000, 1000);
        s.pump();
        s.report(L"docs/unknown.bin", 0, 0);
        s.pump();
        const bool not_cancelled = !s.cancelled();
        s.finish();
        const bool ok = not_cancelled && log.title == L"Extracting backup-2026.zip" &&
                        log.start_count == 1 && log.stop_count == 1 &&
                        fake_log_has(log, L"SetLine:docs/report.txt") &&
                        fake_log_has(log, L"SetLine:docs/photo.jpg") &&
                        fake_log_has(log, L"SetLine:docs/unknown.bin") &&
                        fake_log_has(log, L"SetProgress64:100/1000") &&
                        fake_log_has(log, L"SetProgress64:1000/1000") &&
                        fake_log_has(log, L"SetProgress64:0/0") &&
                        fake_log_has(log, L"HasUserCancelled") &&
                        fake_log_has(log, L"StopProgressDialog");
        ux.step_main(seam_win, "s01_fake_progress_success", ok,
                     "SetTitle/SetLine/SetProgress64(0 total too)/HasUserCancelled/Stop");
    }

    // Failure: an extraction error still finishes the dialog exactly once.
    {
        FakeProgressLog log;
        lc::ui::ExtractionProgressSession s(std::make_unique<FakeProgressDialogSink>(&log));
        s.start(nullptr, lc::ui::progress_extract_title(L"C:\\fake\\corrupt.7z"));
        s.report(L"a.bin", 50, 100);
        s.pump();
        s.finish();
        const bool ok = !s.cancelled() && log.stop_count == 1 &&
                        fake_log_has(log, L"StopProgressDialog") &&
                        fake_log_has(log, L"SetLine:a.bin") &&
                        log.title == L"Extracting corrupt.7z";
        ux.step_main(seam_win, "s02_fake_progress_failure", ok,
                     "failure path stops/releases dialog once");
    }

    // Cancel: HasUserCancelled -> cancelled flag; report/callback stops.
    {
        FakeProgressLog log;
        log.cancel_flag = true;
        lc::ui::ExtractionProgressSession s(std::make_unique<FakeProgressDialogSink>(&log));
        s.start(nullptr, lc::ui::progress_extract_title(L"C:\\fake\\demo\\big.rar"));
        s.report(L"big.iso", 10, 100);
        s.pump();
        const bool cancelled = s.cancelled();
        s.finish();
        const bool ok = cancelled && log.stop_count == 1 &&
                        fake_log_has(log, L"HasUserCancelled") &&
                        fake_log_has(log, L"StopProgressDialog");
        ux.step_main(seam_win, "s03_fake_progress_cancel", ok,
                     "HasUserCancelled cancels job and stops dialog once");
    }

    // Real MainWindow extraction job with the deterministic fake sink: the
    // worker reports progress, the UI settles on WM_APP_JOB_DONE and the
    // dialog title/steps/stop come from the real extraction path.
    std::error_code ec;
    const std::filesystem::path fixture =
        std::filesystem::absolute(std::filesystem::path(ux.out_dir) / L"extract-fixture", ec);
    std::filesystem::remove_all(fixture, ec);
    std::filesystem::create_directories(fixture, ec);
    const std::filesystem::path input = fixture / L"payload.txt";
    {
        std::ofstream f(input, std::ios::binary);
        f << "synthetic extraction payload line\n";
    }
    const std::filesystem::path archive = fixture / L"archive.lcp";
    {
        lc::JobOptions copts;
        copts.archive_path = archive.wstring();
        std::wstring err;
        lc::compress_paths({input.wstring()}, copts, nullptr, err);
    }
    FakeProgressLog mwlog;
    MainWindow win;
    ux_init_main(win, theme, ux.dpi);
    win.progress_sink_factory_ = [&]() {
        return std::make_unique<FakeProgressDialogSink>(&mwlog);
    };
    const bool opened = win.open_archive(archive.wstring());
    win.start_extract_all_browse();
    const bool started = win.running_ && win.extract_progress_ != nullptr;
    ux_settle_job(win);
    const std::filesystem::path extracted = fixture / L"archive" / L"payload.txt";
    const bool ok = opened && started && !win.running_ &&
                    win.extract_progress_ == nullptr &&
                    win.status_text_.rfind(L"Extracted", 0) == 0 &&
                    std::filesystem::exists(extracted, ec) &&
                    mwlog.title == L"Extracting archive.lcp" && mwlog.stop_count == 1 &&
                    fake_log_has(mwlog, L"HasUserCancelled") &&
                    fake_log_has(mwlog, L"StopProgressDialog");
    ux.step_main(win, "s04_main_extract_fake_progress", ok,
                 "real extraction settles through fake native dialog seam");

    // Failure extraction job with fake sink: dialog still stops cleanly.
    FakeProgressLog faillog;
    MainWindow fail_win;
    ux_init_main(fail_win, theme, ux.dpi);
    fail_win.progress_sink_factory_ = [&]() {
        return std::make_unique<FakeProgressDialogSink>(&faillog);
    };
    fail_win.start_extract_to((fixture / L"missing.lcp").wstring(),
                              (fixture / L"missing-out").wstring(), MainWindow::JobMode::Extract,
                              {});
    ux_settle_job(fail_win);
    const bool fail_ok = !fail_win.running_ && fail_win.status_is_error_ &&
                         faillog.title == L"Extracting missing.lcp" &&
                         faillog.stop_count == 1 &&
                         fake_log_has(faillog, L"StopProgressDialog");
    ux.step_main(fail_win, "s05_main_extract_failure_progress", fail_ok,
                 "failed extraction job stops fake native dialog once");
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
    {L"devwall", ux_flow_devwall},     {L"columns", ux_flow_columns},
    {L"extract", ux_flow_extract},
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
    {L"main", L"hover-close"},  {L"main", L"hover-min"},  {L"main", L"hover-max"},
    {L"options", L"normal"},    {L"options", L"shell-off"}, {L"options", L"empty-ext"},
    {L"options", L"about-focus"},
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
