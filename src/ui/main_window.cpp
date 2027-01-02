// SPDX-License-Identifier: MIT
#include "main_window.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <map>
#include <new>
#include <string>

#include <commdlg.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include "../app_identity.h"
#include "../app_version.h"
#include "../assoc_support.h"
#include "../core/ui_scale.h"
#include "options_window.h"

namespace {

// Custom Win11 popup menu model (flat surface, hairline border, accent checks/chevrons).
struct MenuEntry {
    UINT id = 0;
    std::wstring label;
    std::wstring accel;
    bool enabled = true;
    bool checked = false;
    bool separator = false;
    std::vector<MenuEntry> submenu;
    bool has_submenu() const { return !submenu.empty(); }
};

void append_menu_separator(std::vector<MenuEntry>& items);
void append_menu_item(std::vector<MenuEntry>& items, UINT id, const wchar_t* label,
                      const wchar_t* accel = L"", bool enabled = true,
                      bool checked = false);
UINT run_win11_menu(HWND owner, const Theme& theme, const UiFont& label_font,
                    const UiFont& accel_font, const UiFont& icon_small_font,
                    const std::vector<MenuEntry>& items, POINT screen_pt, int min_width);

RECT work_area_for_window(HWND hwnd)
{
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (monitor && GetMonitorInfoW(monitor, &info))
        return info.rcWork;
    RECT work{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0))
        work = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return work;
}

// Shared logical (96 DPI) Win11 chrome metrics. Paint, layout and hit-testing all read
// these constants; nothing duplicates the numbers in view code.
constexpr int kTitleStripH = 40;
constexpr int kCaptionW = 46;
constexpr int kCaptionH = 32;
constexpr int kCaptionTop = 0;  // Win11 caption buttons flush to window top/right edges
constexpr int kCommandBarH = 44;
constexpr int kStatusBarH = 28;
constexpr int kCardPad = 16;
constexpr int kCardRadius = 12;
constexpr int kControlRadius = 6;
constexpr int kContentPad = 12;
constexpr int kRightColW = 328;
// File-list column metrics (logical 96-DPI px), shared by layout/paint/hit.
constexpr int kColumnMinW[6] = {110, 60, 60, 64, 80, 56};
constexpr int kColumnMaxW = 900;
constexpr int kColumnGap = 8;
// Single source of truth for column labels and horizontal alignment, indexed
// by column id [0 Name, 1 Size, 2 Packed, 3 Type, 4 Modified, 5 CRC32].
// Header and cell paint both read this table so they can never drift.
// All columns are left-aligned (headers and cells) per explicit UI request.
enum class ColAlign { Left, Right };
struct ColumnSpec {
    const wchar_t* label;
    ColAlign align;
};
constexpr ColumnSpec kColumnSpecs[6] = {
    {L"Name", ColAlign::Left},     {L"Size", ColAlign::Left},
    {L"Packed", ColAlign::Left},   {L"Type", ColAlign::Left},
    {L"Modified", ColAlign::Left}, {L"CRC32", ColAlign::Left},
};
constexpr UINT column_align_flag(int col)
{
    return col >= 0 && col < 6 && kColumnSpecs[col].align == ColAlign::Right ? DT_RIGHT
                                                                            : DT_LEFT;
}
// Shared popup menu metrics: 16px check slot followed by an 8px gap before
// the label (menu_layout width and menu paint both read these).
constexpr int kMenuGlyphX = 8;
constexpr int kMenuGlyphW = 16;
constexpr int kMenuLabelX = 32;
constexpr int kMenuRightPad = 16;
constexpr int kScrollbarGutter = 12;  // reserved right gutter for vertical scrollbar
constexpr int kHScrollbarH = 10;      // reserved strip under rows for horizontal scrollbar

int S(int logical, int dpi)
{
    return MulDiv(logical, dpi, 96);
}

bool system_animations_enabled()
{
    BOOL enabled = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0))
        return enabled != FALSE;
    return true;
}

// Invisible resize-frame thickness of a WS_THICKFRAME window at the given DPI. A maximized
// frame window extends this far past the work area, so the custom client rect must be inset
// by the same amount to make the visible content exactly fill the work area.
void frame_insets_for_dpi(int dpi, int& fx, int& fy)
{
    typedef int(WINAPI * GetSystemMetricsForDpiFn)(int, UINT);
    static GetSystemMetricsForDpiFn for_dpi = reinterpret_cast<GetSystemMetricsForDpiFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi")));
    auto metric = [&](int index) {
        return for_dpi ? for_dpi(index, static_cast<UINT>(dpi)) : MulDiv(GetSystemMetrics(index), dpi, 96);
    };
    fx = metric(SM_CXFRAME) + metric(SM_CXPADDEDBORDER);
    fy = metric(SM_CYFRAME) + metric(SM_CXPADDEDBORDER);
}

bool point_in_client_border(HWND hwnd, int x, int y, int border, LRESULT& hit)
{
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right;
    const int h = rc.bottom;
    const bool left = x < border;
    const bool right = x >= w - border;
    const bool top = y < border;
    const bool bottom = y >= h - border;
    if (top && left) { hit = HTTOPLEFT; return true; }
    if (top && right) { hit = HTTOPRIGHT; return true; }
    if (bottom && left) { hit = HTBOTTOMLEFT; return true; }
    if (bottom && right) { hit = HTBOTTOMRIGHT; return true; }
    if (left) { hit = HTLEFT; return true; }
    if (right) { hit = HTRIGHT; return true; }
    if (top) { hit = HTTOP; return true; }
    if (bottom) { hit = HTBOTTOM; return true; }
    return false;
}

RECT logical_rect(int dpi, int l, int t, int r, int b)
{
    return RECT{S(l, dpi), S(t, dpi), S(r, dpi), S(b, dpi)};
}

int rect_top_logical(const RECT& r, int dpi)
{
    return MulDiv(r.top, 96, dpi > 0 ? dpi : 96);
}

bool pt_in(const RECT& r, POINT pt)
{
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

std::wstring widen_narrow(const std::string& text)
{
    if (text.empty())
        return {};
    const int count = MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, nullptr, 0);
    if (count <= 0)
        return std::wstring(text.begin(), text.end());
    std::wstring wide(static_cast<size_t>(count - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, wide.data(), count);
    return wide;
}

std::wstring lower_ext(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
        return {};
    std::wstring ext = path.substr(dot);
    for (wchar_t& c : ext)
        c = static_cast<wchar_t>(towlower(c));
    return ext;
}

bool looks_like_archive(const std::wstring& path)
{
    return lc::assoc::is_supported_ext(lower_ext(path).c_str());
}

std::wstring base_name(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring parent_dir(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return {};
    if (slash == 0)
        return L"\\";
    // Root of a drive: "C:\file" -> "C:\"
    if (slash == 2 && path.size() > 1 && path[1] == L':')
        return path.substr(0, 3);
    return path.substr(0, slash);
}

std::wstring join_path(const std::wstring& dir, const std::wstring& name)
{
    if (dir.empty())
        return name;
    if (dir.back() == L'\\' || dir.back() == L'/')
        return dir + name;
    return dir + L"\\" + name;
}

std::uint64_t file_size_of(const std::wstring& path, bool is_dir)
{
    std::error_code ec;
    if (!is_dir) {
        auto size = std::filesystem::file_size(path, ec);
        return ec ? 0 : static_cast<std::uint64_t>(size);
    }
    std::uint64_t total = 0;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(path, ec)) {
        std::error_code entry_ec;
        if (entry.is_regular_file(entry_ec))
            total += entry.file_size(entry_ec);
    }
    return total;
}

std::wstring format_size(std::uint64_t bytes)
{
    static const wchar_t* const kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    wchar_t buffer[64];
    if (unit == 0)
        swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%llu B",
                 static_cast<unsigned long long>(bytes));
    else
        swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%.1f %s", value,
                 kUnits[unit]);
    return buffer;
}

// Local mtime as "DD.MM.YYYY HH:MM" for the Modified column (empty on error).
std::wstring format_modified(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs))
        return {};
    FILETIME local{};
    if (!FileTimeToLocalFileTime(&attrs.ftLastWriteTime, &local))
        return {};
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&local, &st))
        return {};
    wchar_t buffer[32];
    swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%02d.%02u.%04u %02u:%02u",
             st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
    return buffer;
}

// Type column: "File folder", "<EXT> archive" or "<EXT> file" ("File").
std::wstring type_label(bool is_dir, bool is_archive, const std::wstring& path)
{
    if (is_dir)
        return L"File folder";
    std::wstring ext = lower_ext(path);
    if (ext.empty())
        return is_archive ? L"Archive" : L"File";
    ext = ext.substr(1);
    for (wchar_t& c : ext)
        c = static_cast<wchar_t>(towupper(c));
    return is_archive ? ext + L" archive" : ext + L" file";
}

// Full byte count with thousand separators, e.g. "1,234,567".
std::wstring format_number(std::uint64_t value)
{
    const std::wstring digits = std::to_wstring(value);
    std::wstring out;
    out.reserve(digits.size() + digits.size() / 3);
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0)
            out += L',';
        out += digits[i];
    }
    return out;
}

// Archive entry mtime (Unix seconds) as local "DD.MM.YYYY HH:MM";
// em dash when unknown (0) or out of FILETIME range.
std::wstring format_modified_unix(std::int64_t unix_seconds)
{
    if (unix_seconds <= 0)
        return L"—";
    const std::int64_t kUnixEpochFiletime100ns = 11644473600LL * 10000000LL;
    const __int64 filetime = static_cast<__int64>(unix_seconds) * 10000000LL +
                             kUnixEpochFiletime100ns;
    if (filetime <= 0)
        return L"—";
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(filetime & 0xFFFFFFFFLL);
    ft.dwHighDateTime = static_cast<DWORD>((filetime >> 32) & 0xFFFFFFFFLL);
    FILETIME local{};
    if (!FileTimeToLocalFileTime(&ft, &local))
        return L"—";
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&local, &st))
        return L"—";
    wchar_t buffer[32];
    swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%02d.%02u.%04u %02u:%02u",
             st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
    return buffer;
}

// Uppercase zero-padded 8-digit CRC32; em dash when unknown (0).
std::wstring format_crc32(std::uint32_t crc)
{
    if (crc == 0)
        return L"—";
    wchar_t buffer[16];
    swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%08X",
             static_cast<unsigned>(crc));
    return buffer;
}

// Browse-mode Type column: Windows type name for the entry extension via
// SHGetFileInfoW on a synthetic filename (e.g. "x.docx"), so no file needs
// to exist on disk. Results are cached per lowercase extension (UI thread
// only), including fallbacks, so painting never re-queries per row.
std::wstring browse_type_label(bool is_dir, const std::wstring& name)
{
    if (is_dir)
        return L"File folder";
    const std::wstring ext = lower_ext(name);  // includes dot, lowercase
    if (ext.empty())
        return L"File";
    static std::map<std::wstring, std::wstring> cache;
    const auto cached = cache.find(ext);
    if (cached != cache.end())
        return cached->second;
    std::wstring result;
    SHFILEINFOW shfi{};
    const std::wstring synthetic = L"x" + ext;
    if (SHGetFileInfoW(synthetic.c_str(), FILE_ATTRIBUTE_NORMAL, &shfi, sizeof(shfi),
                       SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) != 0 &&
        shfi.szTypeName[0] != L'\0') {
        result = shfi.szTypeName;
    } else {
        std::wstring upper = ext.substr(1);
        for (wchar_t& c : upper)
            c = static_cast<wchar_t>(towupper(c));
        result = upper + L" file";
    }
    cache.emplace(ext, result);
    return result;
}

std::wstring format_duration(double seconds)
{
    wchar_t buffer[64];
    if (seconds < 60.0) {
        swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%.1f s", seconds);
    } else {
        const int minutes = static_cast<int>(seconds) / 60;
        const int secs = static_cast<int>(seconds) % 60;
        swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%d:%02d", minutes,
                 secs);
    }
    return buffer;
}

std::wstring config_dir_path()
{
    wchar_t buffer[MAX_PATH] = {};
    // SHGetFolderPathW returns S_OK (0) on success; fail closed (empty) when
    // %APPDATA% cannot be resolved so config never lands in a relative path.
    if (SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buffer) != S_OK || !buffer[0])
        return {};
    return join_path(buffer, lc_data_folder_name());
}

std::wstring config_file_path()
{
    const std::wstring dir = config_dir_path();
    if (dir.empty())
        return {};
    return join_path(dir, L"config.ini");
}

void save_config_atomic(const std::wstring& profile_text, bool use_zip,
                          const std::wstring& output_dir,
                          const std::wstring& columns_w = L"",
                          const std::wstring& columns_vis = L"",
                          int split_left = 0,
                          const std::wstring& columns_order = L"",
                          const lc::placement::WindowPlacement* placement = nullptr)
{
    const std::wstring dir = config_dir_path();
    if (dir.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::wstring ini = config_file_path();
    const std::wstring tmp = ini + L".tmp";

    std::wstring body = L"[general]\r\nprofile=" + profile_text +
                        L"\r\nformat=" + (use_zip ? L"zip" : L"lcp") +
                        L"\r\noutput_dir=" + output_dir + L"\r\n";
    if (!columns_w.empty())
        body += L"columns_w=" + columns_w + L"\r\n";
    if (!columns_vis.empty())
        body += L"columns_vis=" + columns_vis + L"\r\n";
    if (!columns_order.empty())
        body += L"columns_order=" + columns_order + L"\r\n";
    if (split_left > 0)
        body += L"split_left=" + std::to_wstring(split_left) + L"\r\n";
    if (placement && placement->position_set) {
        body += L"window_x=" + std::to_wstring(placement->x) +
                L"\r\nwindow_y=" + std::to_wstring(placement->y) +
                L"\r\nwindow_w=" + std::to_wstring(placement->w) +
                L"\r\nwindow_h=" + std::to_wstring(placement->h) +
                L"\r\nwindow_maximized=" + (placement->maximized ? L"1" : L"0") + L"\r\n";
    }
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    // INI values are parsed back with the ANSI code page by the profile APIs;
    // widened paths outside ANSI are a known limitation of the simple format
    // (siblings share it) — paths still round-trip for typical user folders.
    const std::string narrow(body.begin(), body.end());
    WriteFile(file, narrow.data(), static_cast<DWORD>(narrow.size()), &written,
              nullptr);
    CloseHandle(file);
    if (!MoveFileExW(tmp.c_str(), ini.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        DeleteFileW(tmp.c_str());
}

const wchar_t* const kProfileNames[] = {L"Store", L"Fast", L"Default",
                                        L"Maximum", L"Ultra"};

// Archive file name without its last extension ("foo.tar.gz" -> "foo.tar").
std::wstring stem_of(const std::wstring& path)
{
    std::wstring base = base_name(path);
    const size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0)
        base = base.substr(0, dot);
    return base;
}

// First path component of a stored entry name ("a\\b\\c.txt" -> "a").
std::wstring first_component(const std::wstring& entry_name)
{
    const size_t slash = entry_name.find_first_of(L"\\/");
    return slash == std::wstring::npos ? entry_name : entry_name.substr(0, slash);
}

// Stored entry names always use '/' separators.
std::wstring normalized_entry_name(std::wstring s)
{
    for (wchar_t& c : s)
        if (c == L'\\')
            c = L'/';
    return s;
}

// Unique drag-out/extract temp directory:
// %TEMP%\LightCompressorDrag\<pid>-<tick>-<seq>\. DEV sandbox: created
// inside the injected sandbox root instead; no root => empty (fail closed).
std::wstring make_drag_temp_dir()
{
    static std::atomic<unsigned long> seq{0};
    wchar_t sub[128];
    swprintf(sub, sizeof(sub) / sizeof(sub[0]),
             L"LightCompressorDrag\\%lu-%llu-%lu",
             static_cast<unsigned long>(GetCurrentProcessId()),
             static_cast<unsigned long long>(GetTickCount64()),
             seq.fetch_add(1, std::memory_order_relaxed) + 1);
    std::wstring dir;
    if (lc_dev_mode()) {
        const std::wstring& root = lc_dev_sandbox_root();
        if (root.empty())
            return {};
        dir = join_path(root, sub);
    } else {
        wchar_t buffer[MAX_PATH] = {};
        if (!GetTempPathW(MAX_PATH, buffer))
            return {};
        dir = join_path(buffer, sub);
    }
    if (!lc_dev_write_allowed(dir))
        return {};
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return ec ? std::wstring{} : dir;
}

// Folder picker (IFileDialog, FOS_PICKFOLDERS). Returns empty on cancel.
std::wstring pick_folder(HWND owner, const std::wstring& title)
{
    const HRESULT hr_init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)hr_init;  // S_FALSE (already init) and RPC_E_CHANGED_MODE are fine
    IFileDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return {};
    dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(title.c_str());
    std::wstring result;
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                result = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    return result;
}

// ---- Drag-out data objects (CF_HDROP only, DROPEFFECT_COPY) ----------------

class DropEnumFormatEtc : public IEnumFORMATETC {
public:
    explicit DropEnumFormatEtc(FORMATETC format) : format_(format) {}
    virtual ~DropEnumFormatEtc() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_IEnumFORMATETC) {
            *out = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG refs = InterlockedDecrement(&refs_);
        if (refs == 0)
            delete this;
        return static_cast<ULONG>(refs);
    }
    HRESULT STDMETHODCALLTYPE Next(ULONG count, FORMATETC* formats,
                                   ULONG* fetched) override
    {
        if (!formats)
            return E_INVALIDARG;
        if (index_ >= 1) {
            if (fetched)
                *fetched = 0;
            return S_FALSE;
        }
        const ULONG take = std::min<ULONG>(count, 1);
        for (ULONG i = 0; i < take; ++i)
            formats[i] = format_;
        index_ += static_cast<long>(take);
        if (fetched)
            *fetched = take;
        return take == count ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override
    {
        index_ += static_cast<long>(count);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset() override
    {
        index_ = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** out) override
    {
        if (!out)
            return E_POINTER;
        *out = new (std::nothrow) DropEnumFormatEtc(format_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }

private:
    FORMATETC format_{};
    long index_ = 0;
    volatile LONG refs_ = 1;
};

class DropDataObject : public IDataObject {
public:
    explicit DropDataObject(std::vector<std::wstring> paths)
        : paths_(std::move(paths))
    {
    }
    virtual ~DropDataObject() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG refs = InterlockedDecrement(&refs_);
        if (refs == 0)
            delete this;
        return static_cast<ULONG>(refs);
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format_etc, STGMEDIUM* medium) override
    {
        if (!format_etc || !medium || !is_hdrop(*format_etc))
            return DV_E_FORMATETC;
        medium->tymed = TYMED_HGLOBAL;
        medium->pUnkForRelease = nullptr;
        medium->hGlobal = build_hdrop();
        return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override
    {
        return DATA_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format_etc) override
    {
        if (!format_etc || !is_hdrop(*format_etc))
            return DV_E_FORMATETC;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* format_in,
                                                    FORMATETC* format_out) override
    {
        if (!format_in || !format_out)
            return E_INVALIDARG;
        if (!is_hdrop(*format_in))
            return DV_E_FORMATETC;
        *format_out = *format_in;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (direction != DATADIR_GET)
            return DV_E_FORMATETC;
        FORMATETC format{};
        format.cfFormat = CF_HDROP;
        format.ptd = nullptr;
        format.dwAspect = DVASPECT_CONTENT;
        format.lindex = -1;
        format.tymed = TYMED_HGLOBAL;
        *out = new (std::nothrow) DropEnumFormatEtc(format);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return E_NOTIMPL; }

private:
    static bool is_hdrop(const FORMATETC& format)
    {
        return format.cfFormat == CF_HDROP && (format.tymed & TYMED_HGLOBAL) != 0 &&
               format.dwAspect == DVASPECT_CONTENT && format.lindex == -1;
    }
    HGLOBAL build_hdrop()
    {
        size_t bytes = sizeof(DROPFILES);
        for (const std::wstring& path : paths_)
            bytes += (path.size() + 1) * sizeof(wchar_t);
        bytes += sizeof(wchar_t);  // final double-null terminator
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!memory)
            return nullptr;
        auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
        if (!files) {
            GlobalFree(memory);
            return nullptr;
        }
        files->pFiles = sizeof(DROPFILES);
        files->fWide = TRUE;
        wchar_t* cursor = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(files) +
                                                     sizeof(DROPFILES));
        for (const std::wstring& path : paths_) {
            const size_t count = path.size();
            memcpy(cursor, path.c_str(), count * sizeof(wchar_t));
            cursor += count + 1;
        }
        *cursor = L'\0';
        GlobalUnlock(memory);
        return memory;
    }
    std::vector<std::wstring> paths_;
    volatile LONG refs_ = 1;
};

} // namespace

bool MainWindow::create(HINSTANCE instance)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    // CS_DBLCLKS: without it Windows never sends WM_LBUTTONDBLCLK for real
    // mouse input (second click arrives as a plain WM_LBUTTONDOWN), so
    // double-click navigation would be dead outside posted-message tests.
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &MainWindow::window_proc;
    wc.hInstance = instance;
    // Window/taskbar icon (resource 101 in LightCompressor.rc): without this
    // the title bar and taskbar show the generic icon (LightAPM pattern).
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    icon_ = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = lc_main_window_class_name();
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    theme_ = load_theme();
    monitor_dpi_ = static_cast<int>(GetDpiForSystem());
    if (monitor_dpi_ <= 0)
        monitor_dpi_ = 96;
    const RECT work = work_area_for_window(nullptr);
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;
    dpi_ = resolve_ui_dpi(monitor_dpi_, work_w, work_h, kLogicalWidth, kLogicalHeight);
    rebuild_fonts();
    load_config();
    // Start browsing the last output folder (or the process folder).
    {
        std::error_code ec;
        if (!output_dir_.empty() &&
            std::filesystem::is_directory(output_dir_, ec)) {
            current_dir_ = output_dir_;
        } else {
            current_dir_ = std::filesystem::current_path(ec).wstring();
        }
        while (current_dir_.size() > 3 && current_dir_.back() == L'\\')
            current_dir_.pop_back();
        refresh_folder_view();
    }

    // Custom Win11 frame: WS_CAPTION/WS_THICKFRAME keep DWM shadows, snap layouts and
    // minimize/maximize transitions while WM_NCCALCSIZE makes the client span the full
    // window rect (the title strip is painted in-client).
    DWORD style = WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                  WS_SYSMENU;
    RECT work_now = work;
    if (window_placement_.position_set) {
        // Pick the monitor the saved rect belongs to, then resolve the UI DPI
        // against that monitor's work area.
        RECT saved{S(window_placement_.x, dpi_), S(window_placement_.y, dpi_),
                   S(window_placement_.x + window_placement_.w, dpi_),
                   S(window_placement_.y + window_placement_.h, dpi_)};
        HMONITOR mon = MonitorFromRect(&saved, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi))
            work_now = mi.rcWork;
        const int mw = work_now.right - work_now.left;
        const int mh = work_now.bottom - work_now.top;
        const int nd = resolve_ui_dpi(monitor_dpi_, mw, mh, kLogicalWidth, kLogicalHeight);
        if (nd != dpi_) {
            dpi_ = nd;
            rebuild_fonts();
        }
    }
    window_placement_.w = window_placement_.w > 0 ? window_placement_.w : kLogicalWidth;
    window_placement_.h = window_placement_.h > 0 ? window_placement_.h : kLogicalHeight;
    const lc::placement::WindowPlacement wp = lc::placement::clamp_window_placement(
        window_placement_, MulDiv(work_now.left, 96, dpi_), MulDiv(work_now.top, 96, dpi_),
        MulDiv(work_now.right, 96, dpi_), MulDiv(work_now.bottom, 96, dpi_), 940, 600);
    int width = S(wp.w, dpi_);
    int height = S(wp.h, dpi_);
    const int ww = work_now.right - work_now.left;
    const int wh = work_now.bottom - work_now.top;
    if (width > ww)
        width = ww;
    if (height > wh)
        height = wh;
    int x = S(wp.x, dpi_);
    int y = S(wp.y, dpi_);
    x = std::clamp<int>(x, work_now.left, std::max<int>(work_now.left, work_now.right - width));
    y = std::clamp<int>(y, work_now.top, std::max<int>(work_now.top, work_now.bottom - height));
    if (!window_placement_.position_set) {
        window_placement_.x = wp.x;
        window_placement_.y = wp.y;
        window_placement_.w = wp.w;
        window_placement_.h = wp.h;
    }

    const std::wstring title = std::wstring(L"LightCompressor v") +
                               LIGHTCOMPRESSOR_VERSION_WIDE + lc_title_suffix();
    hwnd_ = CreateWindowExW(0, lc_main_window_class_name(), title.c_str(), style,
                            x, y, width, height,
                            nullptr, nullptr, instance, this);
    if (!hwnd_)
        return false;
    last_monitor_ = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);

    DragAcceptFiles(hwnd_, TRUE);
    apply_window_theme(hwnd_, theme_);
    // Pin the class icons as explicit window icons: Explorer reads these for
    // the taskbar button / Alt-Tab and falls back to a generic icon otherwise.
    if (wc.hIconSm)
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    if (wc.hIcon)
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    sync_ui_scale(nullptr, false);
    if (window_placement_.position_set)
        restore_window_placement();
    update_window_placement();
    return true;
}

void MainWindow::restore_window_placement()
{
    if (!hwnd_ || !window_placement_.position_set)
        return;
    const RECT work = work_area_for_window(hwnd_);
    const lc::placement::WindowPlacement wp = lc::placement::clamp_window_placement(
        window_placement_, MulDiv(work.left, 96, dpi_), MulDiv(work.top, 96, dpi_),
        MulDiv(work.right, 96, dpi_), MulDiv(work.bottom, 96, dpi_), 940, 600);
    int width = S(wp.w, dpi_);
    int height = S(wp.h, dpi_);
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;
    if (width > work_w)
        width = work_w;
    if (height > work_h)
        height = work_h;
    int x = S(wp.x, dpi_);
    int y = S(wp.y, dpi_);
    x = std::clamp<int>(x, work.left, std::max<int>(work.left, work.right - width));
    y = std::clamp<int>(y, work.top, std::max<int>(work.top, work.bottom - height));
    adjusting_window_ = true;
    SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    adjusting_window_ = false;
}

void MainWindow::update_window_placement()
{
    if (!hwnd_)
        return;
    if (!IsIconic(hwnd_)) {
        window_placement_.maximized = IsZoomed(hwnd_) != FALSE;
        if (!IsZoomed(hwnd_)) {
            RECT r{};
            if (GetWindowRect(hwnd_, &r) && r.right > r.left && r.bottom > r.top) {
                const int dpi = dpi_ > 0 ? dpi_ : 96;
                const int lx = MulDiv(r.left, 96, dpi);
                const int ly = MulDiv(r.top, 96, dpi);
                const int lw = MulDiv(r.right - r.left, 96, dpi);
                const int lh = MulDiv(r.bottom - r.top, 96, dpi);
                if (lw >= 320 && lw <= 6000 && lh >= 240 && lh <= 4000) {
                    window_placement_.x = lx;
                    window_placement_.y = ly;
                    window_placement_.w = lw;
                    window_placement_.h = lh;
                    window_placement_.position_set = true;
                }
            }
        }
    }
}

void MainWindow::sync_ui_scale(const RECT* suggested, bool recenter)
{
    if (!hwnd_)
        return;
    const int window_dpi = static_cast<int>(GetDpiForWindow(hwnd_));
    if (window_dpi > 0)
        monitor_dpi_ = window_dpi;
    const HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    const RECT work = work_area_for_window(hwnd_);
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;
    const int new_dpi =
        resolve_ui_dpi(monitor_dpi_, work_w, work_h, kLogicalWidth, kLogicalHeight);
    const bool scale_changed = new_dpi != dpi_;
    dpi_ = new_dpi;
    last_monitor_ = monitor;
    if (scale_changed) {
        clear_icon_cache();  // cached small icons are sized for the old DPI
        rebuild_fonts();
    }

    RECT current{};
    GetWindowRect(hwnd_, &current);
    int outer_w = current.right - current.left;
    int outer_h = current.bottom - current.top;
    if (scale_changed || recenter) {
        outer_w = S(kLogicalWidth, dpi_);
        outer_h = S(kLogicalHeight, dpi_);
    }
    if (outer_w > work_w)
        outer_w = work_w;
    if (outer_h > work_h)
        outer_h = work_h;
    int x = suggested ? suggested->left : current.left;
    int y = suggested ? suggested->top : current.top;
    if (recenter || (!suggested && scale_changed)) {
        x = work.left + (work_w - outer_w) / 2;
        y = work.top + (work_h - outer_h) / 2;
    }
    x = std::clamp<int>(x, work.left, std::max<int>(work.left, work.right - outer_w));
    y = std::clamp<int>(y, work.top, std::max<int>(work.top, work.bottom - outer_h));

    adjusting_window_ = true;
    SetWindowPos(hwnd_, nullptr, x, y, outer_w, outer_h, SWP_NOZORDER | SWP_NOACTIVATE);
    adjusting_window_ = false;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show(int cmd_show)
{
    if (!hwnd_)
        return;
    int cmd = cmd_show;
    if (window_placement_.maximized && cmd != SW_SHOWMINIMIZED && cmd != SW_MINIMIZE &&
        cmd != SW_SHOWMINNOACTIVE)
        cmd = SW_SHOWMAXIMIZED;
    ShowWindow(hwnd_, cmd);
    UpdateWindow(hwnd_);
}

void MainWindow::add_initial_paths(const std::vector<std::wstring>& paths)
{
    // Launching with a single archive (file-association "open") goes
    // straight to browse mode; anything else seeds the compress list.
    // main.cpp needs no change: it already collects non-verb arguments
    // and calls this before show().
    if (paths.size() == 1 && looks_like_archive(paths.front())) {
        const DWORD attrs = GetFileAttributesW(paths.front().c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            // Archive-shaped launch: open it or show WHY not (corrupt,
            // truncated, unsupported) — never silently seed it as a
            // compress input, which reads as "the UI lost my archive".
            open_archive(paths.front());
            return;
        }
    }
    add_paths(paths);
}

void MainWindow::rebuild_fonts()
{
    // Win11 Explorer typography: Segoe UI Variable Display/Text with Segoe UI fallback.
    const wchar_t* display_face = L"Segoe UI Variable Display";
    const wchar_t* text_face = L"Segoe UI Variable Text";
    font_title_ = make_ui_font(24, 600, display_face, dpi_);
    font_section_ = make_ui_font(14, 600, display_face, dpi_);
    font_eyebrow_ = make_ui_font(11, 600, text_face, dpi_);
    font_label_ = make_ui_font(13, 400, text_face, dpi_);
    font_small_ = make_ui_font(12, 400, text_face, dpi_);
    font_status_ = make_ui_font(12, 600, text_face, dpi_);
    font_button_ = make_ui_font(12, 600, text_face, dpi_);
    font_control_ = make_ui_font(12, 400, text_face, dpi_);
    font_icon_ = make_icon_font(16, dpi_);
    font_icon_small_ = make_icon_font(12, dpi_);
    font_icon_large_ = make_icon_font(28, dpi_);
}

void MainWindow::apply_theme_mode(bool refresh_system)
{
    theme_ = load_theme(0, refresh_system);
    apply_window_theme(hwnd_, theme_);
    clear_icon_cache();
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

MainWindow::~MainWindow()
{
    clear_icon_cache();
}

void MainWindow::clear_icon_cache()
{
    for (auto& entry : icon_cache_) {
        if (entry.second)
            DestroyIcon(entry.second);
    }
    icon_cache_.clear();
}

HICON MainWindow::icon_for_name(const std::wstring& name, bool is_dir)
{
    // Keyed by extension (or "<dir>"/"<none>") so per-type icons are fetched
    // once per DPI. Non-existent entries (archive contents) go through
    // SHGFI_USEFILEATTRIBUTES with a dummy "x<ext>" name; an extension with
    // no shell association (e.g. ".lcp" before registration) naturally
    // falls back to the generic file/archive icon the shell returns.
    const std::wstring ext = lower_ext(name);
    const std::wstring key = is_dir ? L"<dir>" : (ext.empty() ? L"<none>" : ext);
    const auto found = icon_cache_.find(key);
    if (found != icon_cache_.end())
        return found->second;
    SHFILEINFOW info{};
    const std::wstring dummy = L"x" + ext;
    const DWORD attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    HICON icon = nullptr;
    if (SHGetFileInfoW(dummy.c_str(), attrs, &info, sizeof(info),
                       SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES) &&
        info.hIcon) {
        icon = info.hIcon;
    }
    icon_cache_[key] = icon;
    return icon;
}

HICON MainWindow::icon_for_path(const std::wstring& path, bool is_dir)
{
    if (!is_dir)
        return icon_for_name(path, false);
    // Folders: the generic folder icon is shared ("<dir>"), but drive roots
    // and other special folders keep their shell icon via the real path.
    const bool is_root = path.size() <= 3 &&
                         ((path.size() == 3 && path[1] == L':') || path == L"\\");
    if (!is_root)
        return icon_for_name(path, true);
    std::wstring key = path;
    for (wchar_t& c : key)
        c = static_cast<wchar_t>(towlower(c));
    const auto found = icon_cache_.find(key);
    if (found != icon_cache_.end())
        return found->second;
    SHFILEINFOW info{};
    HICON icon = nullptr;
    if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info),
                       SHGFI_ICON | SHGFI_SMALLICON) &&
        info.hIcon) {
        icon = info.hIcon;
    }
    icon_cache_[key] = icon;
    return icon;
}

// ---- Layout (logical px, scaled by S) -------------------------------------
// WinRAR-style file-manager organization in native Light/Win11 styling
// (720x788, 16px window margins, 8px gaps between bands, 16px card padding,
// inner column 32..688). Single source of truth for paint and hit-testing:
//   header        16..64    app icon 24..56, title 18..42, subtitle 42..58
//   toolbar       46..78    Add | Extract Here | Test | Clear | Compress (32px, content-sized)
//   path bar      120..152  read-only address field (target path)
//   table card    160..460  column header 172..192, divider 196,
//                           rows 204..428 (32px contiguous), hint 436..452
//   options card  468..644  title 484, profile segmented 512..544,
//                           format segmented 552..584, output 592..608,
//                           extract 616..632
//   progress card 652..744  title/cancel 660..688, bar 696..704, info 712..728
//   status bar    752..772  live status left, "N items · X bytes" summary right

namespace {
// Table columns (logical x, inner column 32..688):
//   Compress: Name (checkbox 36..54, icon 60..76, text 82..336) |
//     Size 344..432 (right) | Type 440..548 | Modified 556..648 | remove 656..684
//   Browse: Name (icon 60..76, text 82..236) | Size 244..324 (right) |
//     Packed 332..412 (right) | Type 420..520 | Modified 528..620 |
//     CRC32 628..688 (right)
constexpr int kRowHeight = 32;
constexpr int kRowPitch = 32;  // contiguous table rows, no gap
} // namespace

MainWindow::Layout MainWindow::layout() const
{
    Layout lay{};
    // Dynamic client size (logical units) — the window is resizable.
    RECT client{};
    GetClientRect(hwnd_, &client);
    if ((client.right - client.left <= 0 || client.bottom - client.top <= 0) &&
        test_client_size_.cx > 0 && test_client_size_.cy > 0) {
        client.left = 0;
        client.top = 0;
        client.right = MulDiv(test_client_size_.cx, dpi_ > 0 ? dpi_ : 96, 96);
        client.bottom = MulDiv(test_client_size_.cy, dpi_ > 0 ? dpi_ : 96, 96);
    }
    const int w = MulDiv(client.right - client.left, 96, dpi_);
    const int h = MulDiv(client.bottom - client.top, 96, dpi_);
    const int W = w > 0 ? w : kLogicalWidth;
    const int H = h > 0 ? h : kLogicalHeight;
    const int dpi = dpi_ > 0 ? dpi_ : 96;

    // Win11 Explorer-family composition:
    //   title strip 0..40   Mica wash, app icon + title, caption buttons
    //   nav row 40..84      Up button + address field (breadcrumb / editable path)
    //   command bar 84..128 ghost commands, primary accent command, overflow "…"
    //   content 136..H-36   left file card; right Compression / Progress / Summary cards
    //   status bar H-28..H  live status + version
    const int inner_l = 12;
    const int inner_r = W - 12;
    const int content_top = 136;
    const int status_top = H - kStatusBarH;
    const int content_bottom = status_top - 8;

    // ---- Title strip + caption buttons ------------------------------------
    lay.title_strip = logical_rect(dpi, 0, 0, W, kTitleStripH);
    lay.title_icon = logical_rect(dpi, 12, 10, 32, 30);
    {
        const int title_px = text_measure(font_section_, L"LightCompressor").cx;
        const int title_w = title_px > 0 ? (title_px * 96 + dpi - 1) / dpi : 110;
        lay.title_text = logical_rect(dpi, 40, 8, 40 + title_w + 4, 32);
    }
    lay.caption_close = logical_rect(dpi, W - kCaptionW, kCaptionTop, W, kCaptionTop + kCaptionH);
    lay.caption_max = logical_rect(dpi, W - 2 * kCaptionW, kCaptionTop, W - kCaptionW,
                                   kCaptionTop + kCaptionH);
    lay.caption_min = logical_rect(dpi, W - 3 * kCaptionW, kCaptionTop, W - 2 * kCaptionW,
                                   kCaptionTop + kCaptionH);

    // ---- Nav row: Up button + address field --------------------------------
    const bool show_up = (browse_mode() && !browse_prefix_.empty()) ||
                         (!browse_mode() && !folder_at_root());
    if (show_up)
        lay.btn_up = logical_rect(dpi, inner_l, 46, inner_l + 32, 78);
    else
        lay.btn_up = RECT{0, 0, 0, 0};
    lay.path_bar = logical_rect(dpi, inner_l + (show_up ? 40 : 0), 46, inner_r, 78);

    // ---- Command bar -------------------------------------------------------
    {
        const int cmd_h = 34;
        const int top = kTitleStripH + kCommandBarH + 5;  // 89
        auto btn_w = [&](const wchar_t* glyph, const wchar_t* label, const UiFont& label_font) {
            int icon_px = text_measure(font_icon_, glyph).cx;
            int label_px = text_measure(label_font, label).cx;
            if (icon_px <= 0)
                icon_px = S(16, dpi);
            if (label_px <= 0)
                label_px = S(static_cast<int>(wcslen(label)) * 7, dpi);
            const int total_px = S(10, dpi) * 2 + icon_px + S(6, dpi) + label_px;
            return (total_px * 96 + dpi - 1) / dpi;
        };
        static const wchar_t kGlyphAdd[] = L"\uE710";
        static const wchar_t kGlyphFolderOpen[] = L"\uE838";
        static const wchar_t kGlyphCheck[] = L"\uE73E";
        static const wchar_t kGlyphDelete[] = L"\uE74D";
        static const wchar_t kGlyphCompress[] = L"\uE7B8";
        static const wchar_t kGlyphBack[] = L"\uE72B";
        static const wchar_t kGlyphExtractSelected[] = L"\uE8A5";
        static const wchar_t kGlyphFolder[] = L"\uE8B7";
        const int more_size = 34;
        lay.btn_more = logical_rect(dpi, inner_r - more_size, top, inner_r, top + more_size);
        int x = inner_l;
        auto place = [&](RECT& r, const wchar_t* glyph, const wchar_t* label,
                         const UiFont& label_font) {
            const int bw = btn_w(glyph, label, label_font);
            r = logical_rect(dpi, x, top, x + bw, top + cmd_h);
            x += bw + 4;
        };
        if (browse_mode()) {
            place(lay.btn_extract, kGlyphFolderOpen, L"Extract all", font_button_);
            x += 8;
            place(lay.btn_extract_to, kGlyphFolderOpen, L"Extract to folder…", font_label_);
            place(lay.btn_extract_selected, kGlyphExtractSelected, L"Extract selected",
                  font_label_);
            x += 8;
            place(lay.btn_test, kGlyphCheck, L"Test", font_label_);
            place(lay.btn_add_files, kGlyphBack, L"Close archive", font_label_);
        } else {
            place(lay.btn_compress, kGlyphCompress, L"Compress", font_button_);
            x += 8;
            place(lay.btn_add_files, kGlyphAdd, L"Add files…", font_label_);
            place(lay.btn_add_folder, kGlyphFolder, L"Add folder…", font_label_);
            x += 8;
            place(lay.btn_extract, kGlyphFolderOpen, L"Extract Here", font_label_);
            place(lay.btn_test, kGlyphCheck, L"Test", font_label_);
            place(lay.btn_clear, kGlyphDelete, L"Clear", font_label_);
        }
    }

    // ---- Two-column content geometry (draggable pane splitter) -------------
    // split_left_ (logical px, 0 = default) is clamped between the pane minima;
    // the splitter rect between the panes is the single drag/hit target.
    const int gap_panes = 12;
    const int min_left_w = 360;
    const int min_right_w = 260;
    const int right_r = inner_r;
    int left_r = inner_l + 400;
    {
        const int avail_l = inner_r - inner_l;
        const int def_right = std::min(kRightColW, std::max(280, W - 520));
        const int desired_left = split_left_ > 0 ? split_left_
                                                 : avail_l - gap_panes - def_right;
        const int max_left = avail_l - gap_panes - min_right_w;
        const int eff_left = max_left < min_left_w
                                 ? std::max(200, max_left)
                                 : std::clamp(desired_left, min_left_w, max_left);
        left_r = inner_l + eff_left;
    }
    const int right_l = left_r + gap_panes;
    const int left_l = inner_l;
    lay.splitter = logical_rect(dpi, left_r, content_top, right_l, content_bottom);

    // ---- File card (left) --------------------------------------------------
    lay.list_card = logical_rect(dpi, left_l, content_top, left_r, content_bottom);
    {
        const int card_inner_l = left_l + 4;
        const int card_inner_r = left_r - 4;
        const int rows_l = card_inner_l;
        const int rows_r = card_inner_r - kScrollbarGutter;
        const int rows_bottom = content_bottom - 26 - kHScrollbarH;
        lay.col_header = logical_rect(dpi, rows_l, content_top, rows_r, content_top + 34);
        lay.rows_area = logical_rect(dpi, rows_l, content_top + 34, rows_r, rows_bottom);
        lay.list_hint = logical_rect(dpi, left_l + 12, content_bottom - 26, left_r - 12,
                                     content_bottom - 4);
        lay.scrollbar_v = logical_rect(dpi, rows_r + 2, content_top + 36, card_inner_r - 2,
                                       rows_bottom - 2);
        lay.scrollbar_h = logical_rect(dpi, rows_l, rows_bottom, rows_r,
                                       rows_bottom + kHScrollbarH);

        // Shared table column anchors (logical x); paint + hit-test both read
        // these. No auto-fill: every visible column keeps its explicit stored
        // width (ordered by col_order_, by id), leftover space stays empty to
        // the right, and overflow is panned horizontally by lay.hscroll_offset
        // (header and row cells read the same shifted col_l/col_r rects).
        const bool browse = browse_mode();
        lay.col_checkbox_x = browse ? 0 : rows_l + 8;
        lay.col_icon_x = browse ? rows_l + 8 : lay.col_checkbox_x + 18 + 10;
        const int name_l0 = browse ? lay.col_icon_x + 16 + 10 : lay.col_icon_x + 16 + 8;
        if (browse) {
            lay.col_remove_l = lay.col_remove_r = 0;
        } else {
            lay.col_remove_r = rows_r - 4;
            lay.col_remove_l = lay.col_remove_r - 24;
        }
        int cols[kColCount];
        int n = 0;
        for (int c = 0; c < kColCount; ++c) {
            lay.col_l[c] = lay.col_r[c] = 0;
            lay.col_vis[c] = false;
        }
        // Display order comes from col_order_ (drag-to-reorder); Packed/CRC32
        // only exist in browse mode. Name (id 0) is always visible.
        for (int i = 0; i < kColCount; ++i) {
            const int c = col_order_[i];
            if (!browse && (c == 2 || c == 5))
                continue;
            if (c == 0 || col_visible_[c])
                cols[n++] = c;
        }
        int fitted[kColCount] = {};
        int total = 0;
        for (int i = 0; i < n; ++i) {
            fitted[cols[i]] =
                std::clamp(col_width_[cols[i]], kColumnMinW[cols[i]], kColumnMaxW);
            total += fitted[cols[i]] + (i > 0 ? kColumnGap : 0);
        }
        const int viewport = std::max(0, rows_r - name_l0);
        lay.cols_view_l = name_l0;
        lay.cols_view_r = rows_r;
        lay.cols_total_w = total;
        lay.hscroll_max = std::max(0, total - viewport);
        lay.hscroll_offset = std::clamp(hscroll_offset_, 0, lay.hscroll_max);
        int x = name_l0 - lay.hscroll_offset;
        for (int i = 0; i < n; ++i) {
            const int c = cols[i];
            lay.col_l[c] = x;
            lay.col_r[c] = x + fitted[c];
            lay.col_vis[c] = true;
            x += fitted[c] + kColumnGap;
        }
        lay.col_name_l = lay.col_l[0];
        lay.col_name_r = lay.col_r[0];
        lay.col_size_l = lay.col_l[1];
        lay.col_size_r = lay.col_r[1];
        lay.col_packed_l = lay.col_l[2];
        lay.col_packed_r = lay.col_r[2];
        lay.col_type_l = lay.col_l[3];
        lay.col_type_r = lay.col_r[3];
        lay.col_mod_l = lay.col_l[4];
        lay.col_mod_r = lay.col_r[4];
        lay.col_crc_l = lay.col_l[5];
        lay.col_crc_r = lay.col_r[5];
    }

    // ---- Compression card (right, top): profile + format + output path ------
    {
        const int top = content_top;      // 136
        const int bottom = top + 208;     // 344
        const int l = right_l + kCardPad;
        const int r = right_r - kCardPad;
        lay.profile_card = logical_rect(dpi, right_l, top, right_r, bottom);
        lay.options_title = logical_rect(dpi, l, top + 14, r, top + 34);
        lay.profile_label = logical_rect(dpi, l, top + 42, r, top + 56);
        lay.profile_seg = logical_rect(dpi, l, top + 60, r, top + 90);
        const int seg_w = r - l;
        const int p_gap = 2;
        const int p_w = (seg_w - p_gap * 4) / 5;
        const int p_total = p_w * 5 + p_gap * 4;
        const int p_start = l + (seg_w - p_total) / 2;
        for (int i = 0; i < 5; ++i) {
            const int bx = p_start + i * (p_w + p_gap);
            lay.profile_btn[i] = logical_rect(dpi, bx, top + 60, bx + p_w, top + 90);
        }
        lay.fmt_label = logical_rect(dpi, l, top + 100, r, top + 114);
        lay.fmt_seg = logical_rect(dpi, l, top + 118, r, top + 148);
        const int f_gap = 4;
        const int f_w = (seg_w - f_gap) / 2;
        lay.btn_fmt_lcp = logical_rect(dpi, l, top + 118, l + f_w, top + 148);
        lay.btn_fmt_zip = logical_rect(dpi, r - f_w, top + 118, r, top + 148);
        lay.output_label = logical_rect(dpi, l, top + 160, r, top + 174);
        lay.output_text = logical_rect(dpi, l, top + 176, r, top + 198);
        lay.output_field = RECT{0, 0, 0, 0};
    }

    // ---- Progress card (right, middle) ------------------------------------
    {
        const int comp_bottom = content_top + 208;
        const int top = comp_bottom + 12;  // 356
        const int bottom = top + 136;      // 492
        const int l = right_l + kCardPad;
        const int r = right_r - kCardPad;
        lay.progress_card = logical_rect(dpi, right_l, top, right_r, bottom);
        lay.progress_title = logical_rect(dpi, l, top + 14, r, top + 34);
        {
            const int text_px = text_measure(font_button_, L"Cancel").cx;
            int cw = text_px > 0 ? (text_px * 96 + dpi - 1) / dpi : 40;
            cw = std::max(64, cw + 24);
            lay.btn_cancel = logical_rect(dpi, r - cw, top + 8, r, top + 40);
        }
        lay.progress_bar = logical_rect(dpi, l, top + 48, r, top + 54);
        lay.progress_text = logical_rect(dpi, l, top + 64, r, top + 98);
        lay.progress_file = logical_rect(dpi, l, top + 100, r, top + 120);
    }

    // ---- Summary card (right, bottom) -------------------------------------
    {
        const int prog_bottom = content_top + 208 + 12 + 136;  // 492
        const int top = prog_bottom + 12;                      // 504
        const int l = right_l + kCardPad;
        const int r = right_r - kCardPad;
        lay.summary_box = logical_rect(dpi, right_l, top, right_r, content_bottom);
        lay.summary_text = logical_rect(dpi, l, top + 30, r, top + 50);
    }

    // ---- Status bar --------------------------------------------------------
    lay.status_bar = logical_rect(dpi, 0, status_top, W, H);
    lay.status_text = logical_rect(dpi, inner_l, status_top + 4, W - 320, H - 4);
    return lay;
}

RECT MainWindow::row_rect(int visible_index) const
{
    const Layout lay = layout();
    const int top = rect_top_logical(lay.rows_area, dpi_) + visible_index * kRowPitch;
    const int left = MulDiv(lay.rows_area.left, 96, dpi_);
    const int right = MulDiv(lay.rows_area.right, 96, dpi_);
    return logical_rect(dpi_, left, top, right, top + kRowHeight);
}

RECT MainWindow::row_remove_rect(int visible_index) const
{
    const Layout lay = layout();
    const int top = rect_top_logical(lay.rows_area, dpi_) + visible_index * kRowPitch;
    return logical_rect(dpi_, lay.col_remove_l, top + 4, lay.col_remove_r,
                        top + kRowHeight - 4);
}

int MainWindow::visible_row_count() const
{
    const Layout lay = layout();
    const int height_logical = MulDiv(lay.rows_area.bottom - lay.rows_area.top, 96, dpi_);
    return std::max(0, (height_logical + (kRowPitch - kRowHeight)) / kRowPitch);
}

int MainWindow::active_count() const
{
    return browse_mode() ? static_cast<int>(browse_view_entries_.size())
                         : static_cast<int>(folder_rows_.size());
}

int& MainWindow::active_scroll()
{
    return browse_mode() ? browse_scroll_ : scroll_offset_;
}

int MainWindow::active_scroll() const
{
    return browse_mode() ? browse_scroll_ : scroll_offset_;
}

int MainWindow::row_at(POINT pt) const
{
    const Layout lay = layout();
    if (!pt_in(lay.rows_area, pt))
        return -1;
    const int local_y = pt.y - lay.rows_area.top;
    const int row_pitch = S(kRowPitch, dpi_);
    const int index = active_scroll() + local_y / row_pitch;
    if (index < 0 || index >= active_count())
        return -1;
    // Reject clicks in the 8px gap between rows.
    const int within = local_y % row_pitch;
    if (within >= S(kRowHeight, dpi_))
        return -1;
    return index;
}

// ---- Model ------------------------------------------------------------------

void MainWindow::pick_and_add_files()
{
    wchar_t buffer[65536] = {};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFilter = L"All files\0*.*\0";
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT |
                   OFN_HIDEREADONLY;
    dialog.lpstrTitle = L"Add files";
    if (GetOpenFileNameW(&dialog)) {
        std::vector<std::wstring> paths;
        if (dialog.nFileOffset == 0) {
            paths.push_back(buffer);
        } else {
            // Multi-select: first string is the directory, rest names.
            const std::wstring dir(buffer);
            for (const wchar_t* q = buffer + wcslen(buffer) + 1; *q != L'\0';
                 q += wcslen(q) + 1) {
                paths.push_back(join_path(dir, q));
            }
        }
        add_paths(paths);
    }
}

void MainWindow::add_paths(const std::vector<std::wstring>& paths)
{
    if (running_)
        return;
    bool changed = false;
    std::wstring first_parent;
    for (const std::wstring& path : paths) {
        if (path.empty() || path.size() >= MAX_PATH)
            continue;
        bool duplicate = false;
        for (const ListItem& item : items_) {
            if (item.path == path) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        ListItem item;
        item.path = path;
        item.is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.name = base_name(path);
        item.size = file_size_of(path, item.is_dir);
        item.modified = format_modified(path);
        item.is_archive = !item.is_dir && looks_like_archive(path);
        items_.push_back(std::move(item));
        changed = true;
        if (first_parent.empty())
            first_parent = parent_dir(path);
    }
    if (changed && !browse_mode() && !first_parent.empty() &&
        _wcsicmp(first_parent.c_str(), current_dir_.c_str()) != 0) {
        // Follow staged files: browse their folder (staging from other
        // folders is preserved in items_).
        navigate_folder(first_parent);
    }
    if (changed) {
        if (selected_index_ < 0 && !items_.empty())
            selected_index_ = 0;
        if (!output_dir_.empty()) {
            // Keep the persisted output dir; derivation falls back to it.
        }
        // scroll_offset_ is the FOLDER view scroll; staging never shrinks it.
        if (scroll_offset_ > static_cast<int>(folder_rows_.size()))
            scroll_offset_ = std::max(0, static_cast<int>(folder_rows_.size()) - 1);
        set_status(std::to_wstring(items_.size()) + L" item(s) ready.",
                   false);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::remove_item(int index)
{
    if (index < 0 || index >= static_cast<int>(items_.size()))
        return;
    items_.erase(items_.begin() + index);
    if (selected_index_ == index)
        selected_index_ = items_.empty()
                              ? -1
                              : std::min(index, static_cast<int>(items_.size()) - 1);
    else if (selected_index_ > index)
        --selected_index_;
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::clear_items()
{
    if (running_)
        return;
    items_.clear();
    selected_index_ = -1;
    scroll_offset_ = 0;
    set_status(L"List cleared.", false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---- Folder browsing ---------------------------------------------------------

bool MainWindow::folder_at_root() const
{
    if (current_dir_.empty())
        return true;
    std::wstring dir = current_dir_;
    while (dir.size() > 3 && dir.back() == L'\\')
        dir.pop_back();
    if (dir.size() <= 3 && dir.size() >= 2 && dir[1] == L':')
        return true;
    return parent_dir(dir) == dir;
}

static std::int64_t filetime_to_unix(const FILETIME& ft)
{
    const std::int64_t v =
        (static_cast<std::int64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    const std::int64_t epoch = 11644473600LL * 10000000LL;
    return v > epoch ? (v - epoch) / 10000000LL : 0;
}

static std::wstring lower_of(const std::wstring& s)
{
    std::wstring out = s;
    for (wchar_t& c : out)
        c = static_cast<wchar_t>(towlower(c));
    return out;
}

void MainWindow::refresh_folder_view()
{
    folder_rows_.clear();
    if (current_dir_.empty())
        return;
    std::vector<FolderRow> dirs;
    std::vector<FolderRow> rest;
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = join_path(current_dir_, L"*");
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
                continue;
            if (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)
                continue;
            if (data.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM)
                continue;
            FolderRow row;
            row.name = data.cFileName;
            row.path = join_path(current_dir_, row.name);
            const bool is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            row.size = is_dir ? 0
                              : (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32 |
                                 data.nFileSizeLow);
            row.modified_unix = filetime_to_unix(data.ftLastWriteTime);
            row.modified = format_modified(row.path);
            if (is_dir) {
                row.kind = FolderRowKind::Folder;
                dirs.push_back(std::move(row));
            } else {
                row.is_archive = looks_like_archive(row.path);
                row.kind = row.is_archive ? FolderRowKind::Archive : FolderRowKind::File;
                rest.push_back(std::move(row));
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    auto key_cmp = [&](const FolderRow& a, const FolderRow& b) {
        int cmp = 0;
        switch (sort_key_) {
        case SortKey::Size:
            cmp = a.size < b.size ? -1 : (a.size > b.size ? 1 : 0);
            break;
        case SortKey::Date:
            cmp = a.modified_unix < b.modified_unix ? -1
                : (a.modified_unix > b.modified_unix ? 1 : 0);
            break;
        case SortKey::Type: {
            const std::wstring ta = type_label(a.kind == FolderRowKind::Folder,
                                               a.is_archive, a.path);
            const std::wstring tb = type_label(b.kind == FolderRowKind::Folder,
                                               b.is_archive, b.path);
            cmp = lower_of(ta).compare(lower_of(tb));
            break;
        }
        case SortKey::Name:
        default:
            cmp = lower_of(a.name).compare(lower_of(b.name));
            break;
        }
        if (cmp == 0)
            cmp = lower_of(a.name).compare(lower_of(b.name));
        return sort_ascending_ ? cmp < 0 : cmp > 0;
    };
    std::sort(dirs.begin(), dirs.end(), key_cmp);
    std::sort(rest.begin(), rest.end(), key_cmp);
    // Explorer-style: folders and files only; parent navigation lives on the Up
    // button/Backspace instead of a ".." row inside the list.
    folder_rows_.insert(folder_rows_.end(), dirs.begin(), dirs.end());
    folder_rows_.insert(folder_rows_.end(), rest.begin(), rest.end());
    // Row indexes change meaning across a rebuild (navigation/sort), so the
    // selection set is rebuilt empty rather than pointing at wrong rows.
    folder_selected_flags_.assign(folder_rows_.size(), 0);
    folder_selected_ = -1;
    folder_anchor_ = -1;
    if (scroll_offset_ > static_cast<int>(folder_rows_.size()))
        scroll_offset_ = std::max(0, static_cast<int>(folder_rows_.size()) - 1);
}

std::wstring MainWindow::folder_summary_text() const
{
    std::uint64_t folders = 0, files = 0, bytes = 0;
    for (const FolderRow& r : folder_rows_) {
        if (r.kind == FolderRowKind::Folder)
            ++folders;
        else if (r.kind == FolderRowKind::File || r.kind == FolderRowKind::Archive) {
            ++files;
            bytes += r.size;
        }
    }
    return L"Total " + std::to_wstring(folders) +
           (folders == 1 ? L" folder and " : L" folders and ") +
           std::to_wstring(files) + (files == 1 ? L" file · " : L" files · ") +
           format_size(bytes);
}

void MainWindow::navigate_folder(const std::wstring& dir_in)
{
    std::wstring dir = dir_in;
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
        dir.pop_back();
    for (wchar_t& c : dir)
        if (c == L'/')
            c = L'\\';
    if (dir.empty())
        return;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        set_status(L"Folder not found: " + dir, true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    current_dir_ = dir;
    folder_selected_ = -1;
    folder_anchor_ = -1;
    folder_selected_flags_.clear();
    scroll_offset_ = 0;
    cancel_pointer_drag();
    refresh_folder_view();
    set_status(items_.empty() ? folder_summary_text()
                              : std::to_wstring(items_.size()) + L" item(s) ready.",
               false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::folder_go_up()
{
    if (!folder_at_root())
        navigate_folder(parent_dir(current_dir_));
}

int MainWindow::staged_index_of(const std::wstring& path) const
{
    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
        if (_wcsicmp(items_[i].path.c_str(), path.c_str()) == 0)
            return i;
    return -1;
}

bool MainWindow::row_is_staged(const std::wstring& path) const
{
    return staged_index_of(path) >= 0;
}

void MainWindow::toggle_staged_row(int row)
{
    if (row < 0 || row >= static_cast<int>(folder_rows_.size()))
        return;
    const FolderRow& r = folder_rows_[row];
    if (r.kind == FolderRowKind::Up)
        return;
    const std::wstring path = r.path;
    const int idx = staged_index_of(path);
    // Checkbox clicks toggle staging ONLY; the selection highlight and the
    // focus row are deliberately left untouched.
    if (idx >= 0) {
        remove_item(idx);
        set_status(items_.empty() ? folder_summary_text()
                                  : std::to_wstring(items_.size()) + L" item(s) ready.",
                   false);
    } else {
        add_paths({path});
        const int ni = staged_index_of(path);
        if (ni >= 0)
            selected_index_ = ni;
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---- Selection model (Explorer/WinRAR parity) --------------------------------
// Selection (highlight) and staging (items_) are independent: plain click
// selects, Ctrl+click toggles selection, Shift+click extends from the
// anchor, and only the checkbox square / Space / "Add files to archive"
// ever touch staging.

bool MainWindow::folder_row_selected(int row) const
{
    return row >= 0 && row < static_cast<int>(folder_selected_flags_.size()) &&
           folder_selected_flags_[row] != 0;
}

bool MainWindow::folder_has_selection() const
{
    for (char f : folder_selected_flags_)
        if (f)
            return true;
    return false;
}

void MainWindow::folder_select_only(int row)
{
    folder_selected_flags_.assign(folder_rows_.size(), 0);
    if (row >= 0 && row < static_cast<int>(folder_rows_.size()))
        folder_selected_flags_[row] = 1;
    folder_selected_ = row;
    folder_anchor_ = row;
}

void MainWindow::folder_select_range(int lo, int hi, bool clear_first)
{
    if (folder_selected_flags_.size() != folder_rows_.size())
        folder_selected_flags_.assign(folder_rows_.size(), 0);
    if (clear_first)
        std::fill(folder_selected_flags_.begin(), folder_selected_flags_.end(), 0);
    lo = std::max(0, std::min(lo, static_cast<int>(folder_rows_.size()) - 1));
    hi = std::max(0, std::min(hi, static_cast<int>(folder_rows_.size()) - 1));
    for (int r = std::min(lo, hi); r <= std::max(lo, hi); ++r)
        folder_selected_flags_[r] = 1;
    folder_selected_ = hi;
}

int MainWindow::folder_target_row() const
{
    for (int i = 0; i < static_cast<int>(folder_selected_flags_.size()); ++i)
        if (folder_selected_flags_[i])
            return i;
    return folder_selected_;
}

std::vector<std::wstring> MainWindow::folder_selection_paths() const
{
    std::vector<std::wstring> out;
    for (int i = 0; i < static_cast<int>(folder_rows_.size()); ++i) {
        if (folder_row_selected(i) && folder_rows_[i].kind != FolderRowKind::Up)
            out.push_back(folder_rows_[i].path);
    }
    return out;
}

void MainWindow::stage_folder_selection()
{
    std::vector<std::wstring> paths = folder_selection_paths();
    if (paths.empty()) {
        const int t = folder_target_row();
        if (t >= 0 && t < static_cast<int>(folder_rows_.size()) &&
            folder_rows_[t].kind != FolderRowKind::Up)
            paths.push_back(folder_rows_[t].path);
    }
    if (!paths.empty())
        add_paths(paths);
}

RECT MainWindow::row_checkbox_rect(int row) const
{
    const Layout lay = layout();
    const int v = row - active_scroll();
    const int row_top = rect_top_logical(row_rect(v), dpi_);
    const int x = lay.col_checkbox_x;
    return logical_rect(dpi_, x, row_top + (kRowHeight - 18) / 2, x + 18,
                        row_top + (kRowHeight + 18) / 2);
}

int MainWindow::nearest_row_at(POINT pt) const
{
    const Layout lay = layout();
    if (active_count() == 0 || !pt_in(lay.rows_area, pt))
        return -1;
    const int local_y = pt.y - lay.rows_area.top;
    const int row_pitch = S(kRowPitch, dpi_);
    const int index = active_scroll() + local_y / row_pitch;
    return std::clamp(index, 0, active_count() - 1);
}

void MainWindow::browse_select_only(int row)
{
    std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
    for (int e : browse_entries_for_row(row)) {
        if (e >= 0 && e < static_cast<int>(browse_selected_.size()))
            browse_selected_[e] = 1;
    }
    browse_anchor_ = row;
}

void MainWindow::folder_activate_row(int row)
{
    if (row < 0 || row >= static_cast<int>(folder_rows_.size()))
        return;
    const FolderRow& r = folder_rows_[row];
    if (r.kind == FolderRowKind::Up || r.kind == FolderRowKind::Folder)
        navigate_folder(r.path);
    else if (r.kind == FolderRowKind::Archive)
        open_archive(r.path);
    else
        shell_open(r.path);
}

void MainWindow::cancel_pointer_drag()
{
    drag_armed_ = false;
    drag_select_active_ = false;
    drag_select_add_ = false;
    drag_select_anchor_ = -1;
    if (hwnd_ && GetCapture() == hwnd_)
        ReleaseCapture();
}

void MainWindow::browse_activate_row(int row)
{
    if (row < 0 || row >= static_cast<int>(browse_view_entries_.size()))
        return;
    if (browse_view_is_dir_[row]) {
        browse_descend(browse_view_names_[row]);
        return;
    }
    // File entry: temp-extract this single entry and open the extracted
    // file itself with its associated app (never its containing folder).
    // Selection is left untouched.
    const int ei = browse_view_entries_[row];
    if (ei < 0 || ei >= static_cast<int>(browse_entries_.size()))
        return;
    const std::vector<std::wstring> names{
        normalized_entry_name(browse_entries_[ei].name)};
    std::wstring temp_dir;
    std::vector<std::wstring> exact;
    if (!extract_names_to_temp(names, &temp_dir, exact)) {
        set_status(L"Could not extract this entry to view.", true);
    } else {
        for (const std::wstring& p : exact)
            shell_open(p);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ensure_staged_row(int row)
{
    if (row < 0 || row >= static_cast<int>(folder_rows_.size()))
        return;
    const FolderRow& r = folder_rows_[row];
    if (r.kind == FolderRowKind::Up || row_is_staged(r.path))
        return;
    add_paths({r.path});
    const int ni = staged_index_of(r.path);
    if (ni >= 0)
        selected_index_ = ni;
}

std::vector<MainWindow::PathSegment> MainWindow::path_segments() const
{
    std::vector<PathSegment> segs;
    if (browse_mode() || current_dir_.empty())
        return segs;
    const int dpi = dpi_ > 0 ? dpi_ : 96;
    const Layout lay = layout();
    // Segments start AFTER the Up chip (>=8px gap) or after the folder icon
    // slot at the left edge; they never slide under the chip. The paint code
    // draws a "›" separator BETWEEN segments (labels carry no backslash).
    // Inside the pill, after the folder glyph slot (pill_left + 36); the
    // Up chip is outside the pill so it can never overlap a segment.
    const int start_x = MulDiv(lay.path_bar.left, 96, dpi) + 36;
    const int right_logical = MulDiv(lay.path_bar.right, 96, dpi) - 12;
    const int bar_top = MulDiv(lay.path_bar.top, 96, dpi);
    const int bar_bottom = MulDiv(lay.path_bar.bottom, 96, dpi);
    // Split into cumulative components ("C:", "C:\Users", ...); labels are
    // the bare components, targets keep the trailing-backslash form.
    std::vector<std::pair<std::wstring, std::wstring>> parts;  // label, cumulative
    std::wstring cur;
    size_t i = 0;
    if (current_dir_.size() >= 2 && current_dir_[1] == L':') {
        cur = current_dir_.substr(0, 2) + L"\\";
        parts.emplace_back(current_dir_.substr(0, 2), cur);
        i = 2;
        while (i < current_dir_.size() && current_dir_[i] == L'\\')
            ++i;
    }
    while (i < current_dir_.size()) {
        const size_t slash = current_dir_.find(L'\\', i);
        const std::wstring comp =
            current_dir_.substr(i, slash == std::wstring::npos ? slash : slash - i);
        if (!comp.empty()) {
            if (cur.empty() || cur.back() != L'\\')
                cur += L'\\';
            cur += comp;
            parts.emplace_back(comp, cur + L"\\");
        }
        if (slash == std::wstring::npos)
            break;
        i = slash + 1;
    }
    const int pad = S(4, dpi);
    const int sep_w = text_measure(font_label_, L" \u203A ").cx;
    auto seg_width_px = [&](const std::wstring& label) {
        int w = text_measure(font_label_, label.c_str()).cx + pad * 2;
        if (w <= 0)
            w = S(32, dpi) + static_cast<int>(label.size()) * S(7, dpi);
        return w;
    };
    // Ellipsization: if the full breadcrumb does not fit, drop leading
    // segments behind a "…" segment and keep the trailing (deepest) ones
    // that fit. Paint and hit-testing share this same segment list, so the
    // drawn rects are always the clickable rects.
    size_t first_shown = 0;
    {
        const int avail_px = S(right_logical - start_x, dpi);
        int total = 0;
        for (size_t n = 0; n < parts.size(); ++n) {
            total += seg_width_px(parts[n].first);
            if (n + 1 < parts.size())
                total += sep_w;
        }
        if (total > avail_px && parts.size() > 1) {
            int used = seg_width_px(L"…") + sep_w;
            size_t keep_from = parts.size();
            for (size_t n = parts.size(); n-- > 0;) {
                const int w = seg_width_px(parts[n].first);
                const int extra = (keep_from < parts.size() ? sep_w : 0) + w;
                if (used + extra > avail_px)
                    break;
                used += extra;
                keep_from = n;
            }
            first_shown = keep_from < parts.size() ? keep_from : parts.size() - 1;
        }
    }
    int x = start_x;
    auto emit = [&](const std::wstring& label, const std::wstring& target,
                    bool last) {
        int w = seg_width_px(label);
        // A single over-long segment at minimum width: ellipsize its label
        // to the available width instead of overflowing the path bar.
        const int avail_px = S(right_logical - x, dpi);
        std::wstring shown = label;
        if (w > avail_px && avail_px > pad * 2) {
            while (!shown.empty() && seg_width_px(shown + L"…") > avail_px)
                shown.pop_back();
            shown += L"…";
            w = seg_width_px(shown);
        }
        PathSegment seg;
        seg.rect = logical_rect(dpi, x, bar_top, x + MulDiv(w, 96, dpi), bar_bottom);
        seg.target = target;
        seg.label = shown;
        segs.push_back(std::move(seg));
        x += MulDiv(w, 96, dpi);
        if (!last)
            x += MulDiv(sep_w, 96, dpi);
    };
    if (first_shown > 0) {
        emit(L"…", parts[first_shown].second, first_shown + 1 >= parts.size());
        for (size_t n = first_shown; n < parts.size(); ++n)
            emit(parts[n].first, parts[n].second, n + 1 >= parts.size());
    } else {
        for (size_t n = 0; n < parts.size(); ++n)
            emit(parts[n].first, parts[n].second, n + 1 >= parts.size());
    }
    return segs;
}

namespace {

// Longest-suffix match of a writable foreign extension on a file name.
// Returns the extension (lowercase, with dot) or empty when unknown.
std::wstring known_write_ext_of(const std::wstring& path) {
    static const wchar_t* const kExts[] = {
        L".tar.gz", L".tar.bz2", L".tar.xz", L".tar.zst", L".tar.lz4",
        L".tar.br", L".zipx", L".lcp",  L".zip",  L".tgz",  L".tar",
        L".7z",   L".cab",  L".gz",   L".bz2",  L".xz",   L".zst",
        L".lz4",  L".br",
    };
    std::wstring low = path;
    for (auto& c : low)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    for (const wchar_t* suf : kExts) {
        const std::wstring s(suf);
        if (low.size() > s.size() &&
            low.compare(low.size() - s.size(), s.size(), s) == 0)
            return s;
    }
    return {};
}

}  // namespace

std::wstring MainWindow::effective_format_ext() const
{
    if (!format_ext_.empty()) return format_ext_;
    return use_zip_ ? L".zip" : L".lcp";
}

std::wstring MainWindow::derived_archive_path() const
{
    if (items_.empty())
        return {};
    std::wstring dir = output_dir_;
    if (dir.empty())
        dir = parent_dir(items_.front().path);
    std::wstring base;
    if (items_.size() == 1) {
        base = items_.front().name;
        const size_t dot = base.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0)
            base = base.substr(0, dot);
    } else {
        base = L"Archive";
    }
    if (base.empty())
        base = L"Archive";
    return join_path(dir, base + effective_format_ext());
}

std::wstring MainWindow::archive_path_for_extract() const
{
    for (const ListItem& item : items_) {
        if (item.is_archive)
            return item.path;
    }
    return {};
}

std::wstring MainWindow::selected_archive_path() const
{
    if (selected_index_ >= 0 && selected_index_ < static_cast<int>(items_.size()) &&
        items_[selected_index_].is_archive)
        return items_[selected_index_].path;
    // Fallback when nothing suitable is staged: the archive under the
    // folder selection (first selected archive row, else the focus row).
    if (!browse_mode()) {
        for (int i = 0; i < static_cast<int>(folder_rows_.size()); ++i) {
            if (folder_row_selected(i) &&
                folder_rows_[i].kind == FolderRowKind::Archive)
                return folder_rows_[i].path;
        }
        const int t = folder_selected_;
        if (t >= 0 && t < static_cast<int>(folder_rows_.size()) &&
            folder_rows_[t].kind == FolderRowKind::Archive)
            return folder_rows_[t].path;
    }
    return archive_path_for_extract();
}

std::wstring MainWindow::extract_dest_for(const std::wstring& archive) const
{
    std::wstring dir = parent_dir(archive);
    return dir.empty() ? L"." : dir;
}

// ---- Browse mode -------------------------------------------------------------

bool MainWindow::open_archive(const std::wstring& archive)
{
    if (archive.empty() || running_)
        return false;
    lc::JobOptions opts;
    opts.archive_path = archive;
    std::vector<lc::ArchiveEntryInfo> entries;
    std::wstring error;
    if (!lc::list_archive(opts, entries, error)) {
        set_status(error.empty() ? L"Could not open this archive." : error, true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return false;
    }
    browse_entries_.clear();
    browse_entries_.reserve(entries.size());
    for (const lc::ArchiveEntryInfo& entry : entries) {
        EntryItem item;
        item.name = entry.name;
        item.size = entry.size;
        item.compressed_size = entry.compressed_size;
        item.is_dir = entry.is_dir;
        item.modified_unix = entry.modified_unix;
        item.crc32 = entry.crc32;
        item.method = entry.method;
        browse_entries_.push_back(std::move(item));
    }
    browse_archive_ = archive;
    {
        const std::wstring parent = parent_dir(archive);
        if (!parent.empty()) {
            current_dir_ = parent;
            refresh_folder_view();
        }
    }
    browse_selected_.assign(browse_entries_.size(), 0);
    browse_anchor_ = -1;
    browse_scroll_ = 0;
    browse_prefix_.clear();
    cancel_pointer_drag();
    mode_ = ViewMode::Browse;
    refresh_browse_view();
    set_status(L"Opened " + base_name(archive) + L" — " +
                   std::to_wstring(browse_entries_.size()) + L" entries.",
               false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

std::vector<int> MainWindow::browse_entries_for_row(int row) const
{
    std::vector<int> out;
    if (row < 0 || row >= static_cast<int>(browse_view_entries_.size()))
        return out;
    const int ei = browse_view_entries_[row];
    if (ei >= 0) {
        out.push_back(ei);
        return out;
    }
    const std::wstring pre = browse_prefix_ + browse_view_names_[row] + L"/";
    for (int i = 0; i < static_cast<int>(browse_entries_.size()); ++i) {
        if (normalized_entry_name(browse_entries_[i].name).rfind(pre, 0) == 0)
            out.push_back(i);
    }
    return out;
}

void MainWindow::refresh_browse_view()
{
    browse_view_entries_.clear();
    browse_view_names_.clear();
    browse_view_is_dir_.clear();
    // A rebuilt level starts with an empty selection: folder rows select
    // their contained entries, so a stale selection would light up the
    // whole new level as selected.
    browse_selected_.assign(browse_entries_.size(), 0);
    browse_anchor_ = -1;
    if (!browse_mode() && browse_archive_.empty())
        return;
    std::vector<std::wstring> seen_folders;
    for (int i = 0; i < static_cast<int>(browse_entries_.size()); ++i) {
        std::wstring name = normalized_entry_name(browse_entries_[i].name);
        if (name.rfind(browse_prefix_, 0) != 0)
            continue;
        std::wstring rel = name.substr(browse_prefix_.size());
        if (rel.empty())
            continue;
        const std::size_t slash = rel.find(L'/');
        if (slash != std::wstring::npos && slash + 1 < rel.size()) {
            const std::wstring seg = rel.substr(0, slash);
            bool seen = false;
            for (const std::wstring& f : seen_folders)
                seen |= f == seg;
            if (!seen) {
                seen_folders.push_back(seg);
                browse_view_entries_.push_back(-1);
                browse_view_names_.push_back(seg);
                browse_view_is_dir_.push_back(1);
            }
            continue;
        }
        // Leaf row (file, explicit dir entry, or trailing-slash dir).
        if (!rel.empty() && rel.back() == L'/')
            rel.pop_back();
        if (rel.empty())
            continue;
        const bool leaf_is_dir =
            browse_entries_[i].is_dir || name.back() == L'/';
        if (leaf_is_dir) {
            // An explicit dir entry represents the same folder row a
            // synthetic parent would produce: emit it once only.
            bool seen = false;
            for (const std::wstring& f : seen_folders)
                seen |= f == rel;
            if (seen)
                continue;
            seen_folders.push_back(rel);
        }
        browse_view_entries_.push_back(i);
        browse_view_names_.push_back(rel);
        browse_view_is_dir_.push_back(leaf_is_dir ? 1 : 0);
    }
    if (browse_scroll_ > static_cast<int>(browse_view_entries_.size()))
        browse_scroll_ = static_cast<int>(browse_view_entries_.size());
}

void MainWindow::browse_go_up()
{
    if (browse_prefix_.empty())
        return;
    std::wstring p = browse_prefix_;
    while (!p.empty() && p.back() == L'/')
        p.pop_back();
    const std::size_t slash = p.rfind(L'/');
    browse_prefix_ = slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1);
    browse_scroll_ = 0;
    cancel_pointer_drag();
    refresh_browse_view();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::browse_descend(const std::wstring& segment)
{
    browse_prefix_ += segment + L"/";
    browse_scroll_ = 0;
    cancel_pointer_drag();
    refresh_browse_view();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::close_browse()
{
    const std::wstring archive_parent = parent_dir(browse_archive_);
    mode_ = ViewMode::Compress;
    if (!archive_parent.empty())
        current_dir_ = archive_parent;
    refresh_folder_view();
    browse_archive_.clear();
    browse_entries_.clear();
    browse_selected_.clear();
    browse_anchor_ = -1;
    browse_scroll_ = 0;
    browse_prefix_.clear();
    browse_view_entries_.clear();
    browse_view_names_.clear();
    browse_view_is_dir_.clear();
    cancel_pointer_drag();
    hover_row_ = -1;
    set_status(items_.empty() ? folder_summary_text()
                              : std::to_wstring(items_.size()) + L" item(s) ready.",
               false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

std::vector<std::wstring> MainWindow::selected_entry_names() const
{
    std::vector<std::wstring> names;
    for (size_t i = 0; i < browse_entries_.size(); ++i) {
        if (i < browse_selected_.size() && browse_selected_[i])
            names.push_back(browse_entries_[i].name);
    }
    return names;
}

std::wstring MainWindow::browse_extract_all_dest() const
{
    // WinRAR semantics: a subfolder named after the archive base name
    // next to the archive ("<parent>\<stem>\").
    std::wstring stem = stem_of(browse_archive_);
    if (stem.empty())
        stem = base_name(browse_archive_);
    return join_path(extract_dest_for(browse_archive_), stem);
}

void MainWindow::start_extract_all_browse()
{
    if (!browse_mode() || browse_archive_.empty())
        return;
    start_extract_to(browse_archive_, browse_extract_all_dest(), JobMode::Extract, {});
}

void MainWindow::start_extract_selected_browse()
{
    if (!browse_mode() || browse_archive_.empty())
        return;
    std::vector<std::wstring> names = selected_entry_names();
    if (names.empty()) {
        set_status(L"Select at least one entry to extract.", true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    start_extract_to(browse_archive_, browse_extract_all_dest(),
                     JobMode::ExtractSelected, names);
}

void MainWindow::start_extract_to_folder()
{
    if (!browse_mode() || browse_archive_.empty())
        return;
    const std::wstring dest = pick_folder(hwnd_, L"Extract to folder");
    if (dest.empty()) {
        set_status(L"Extraction cancelled.", false);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    // Selected entries go to the folder when there is a selection,
    // otherwise the whole archive does.
    std::vector<std::wstring> names = selected_entry_names();
    if (names.empty())
        start_extract_to(browse_archive_, dest, JobMode::Extract, {});
    else
        start_extract_to(browse_archive_, dest, JobMode::ExtractSelected, names);
}

void MainWindow::start_drag_out()
{
    // Extract the selected entries to a fresh temp folder on a worker
    // thread, then hand them to Explorer via DoDragDrop (CF_HDROP,
    // DROPEFFECT_COPY). The temp folder is intentionally left behind
    // afterwards: cleaning files another process may still be copying
    // is riskier than a few leftovers under %TEMP%.
    drag_armed_ = false;
    if (!browse_mode() || running_)
        return;
    std::vector<std::wstring> names = selected_entry_names();
    if (names.empty())
        return;
    const std::wstring temp_dir = make_drag_temp_dir();
    if (temp_dir.empty()) {
        set_status(L"Could not create a temporary folder for drag-out.", true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    set_status(L"Preparing extracted files for drag…", false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);

    lc::JobOptions opts;
    opts.archive_path = browse_archive_;
    opts.dest_dir = temp_dir;
    std::wstring error;
    bool ok = false;
    const lc::ProgressFn no_progress = [](const lc::Progress&) { return true; };
    std::thread extract_thread(
        [&] { ok = lc::extract_entries(opts, names, no_progress, error); });
    extract_thread.join();
    if (!ok) {
        set_status(error.empty() ? L"Drag-out extraction failed." : error, true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Drop targets: the first path component of each selected entry,
    // de-duplicated (a selected folder drops as one unit).
    std::vector<std::wstring> drop_paths;
    for (const std::wstring& name : names) {
        const std::wstring full = join_path(temp_dir, first_component(name));
        if (std::find(drop_paths.begin(), drop_paths.end(), full) == drop_paths.end())
            drop_paths.push_back(full);
    }

    const HRESULT init_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)init_hr;  // already-initialized / changed-mode are both usable here
    ReleaseCapture();
    auto* data_object = new (std::nothrow) DropDataObject(drop_paths);
    if (!data_object) {
        set_status(L"Could not start drag-out.", true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    DWORD effect = DROPEFFECT_NONE;
    const HRESULT hr = DoDragDrop(data_object, nullptr, DROPEFFECT_COPY, &effect);
    data_object->Release();
    if (FAILED(hr) || effect != DROPEFFECT_COPY) {
        // Fallback: show the extracted files instead of losing the drag.
        shell_open(temp_dir);
        set_status(L"Drag cancelled — extracted files opened in Explorer.", false);
    } else {
        set_status(L"Copied extracted files.", false);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

bool MainWindow::shell_open(const std::wstring& path)
{
    if (path.empty())
        return false;
    if (shell_execute_seam_)
        return shell_execute_seam_(L"open", path);
    if (lc_dev_mode()) {
        set_status(L"DEV sandbox: opening files with external apps is blocked.", true);
        return false;
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.hwnd = hwnd_;
    sei.lpVerb = L"open";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        set_status(L"Could not open " + base_name(path) +
                       L" with its associated app.",
                   true);
        return false;
    }
    return true;
}

bool MainWindow::extract_names_to_temp(const std::vector<std::wstring>& names_in,
                                       std::wstring* temp_dir_out,
                                       std::vector<std::wstring>& exact_paths)
{
    exact_paths.clear();
    if (!browse_mode() || browse_archive_.empty() || names_in.empty())
        return false;
    std::vector<std::wstring> names;
    for (const std::wstring& raw : names_in) {
        std::wstring n = normalized_entry_name(raw);
        while (n.size() > 1 && n.front() == L'/')
            n.erase(0, 1);
        while (n.size() > 1 && n.back() == L'/')
            n.pop_back();
        if (n.empty() || n.front() == L'/' ||
            (n.size() > 1 && n[1] == L':'))
            return false;
        // Reject traversal components before touching the temp dir.
        size_t start = 0;
        while (start <= n.size()) {
            const size_t slash = n.find(L'/', start);
            const std::wstring comp =
                n.substr(start, slash == std::wstring::npos ? std::wstring::npos
                                                            : slash - start);
            if (comp == L"..")
                return false;
            if (slash == std::wstring::npos)
                break;
            start = slash + 1;
        }
        names.push_back(std::move(n));
    }
    if (names.empty())
        return false;
    const std::wstring temp_dir = make_drag_temp_dir();
    if (temp_dir.empty())
        return false;
    lc::JobOptions opts;
    opts.archive_path = browse_archive_;
    opts.dest_dir = temp_dir;
    std::wstring error;
    const lc::ProgressFn no_progress = [](const lc::Progress&) { return true; };
    if (!lc::extract_entries(opts, names, no_progress, error))
        return false;
    for (const std::wstring& name : names) {
        std::wstring rel = name;
        for (wchar_t& c : rel)
            if (c == L'/')
                c = L'\\';
        const std::wstring full = join_path(temp_dir, rel);
        if (std::find(exact_paths.begin(), exact_paths.end(), full) ==
            exact_paths.end())
            exact_paths.push_back(full);
    }
    if (temp_dir_out)
        *temp_dir_out = temp_dir;
    return !exact_paths.empty();
}

bool MainWindow::extract_selected_to_temp(std::vector<std::wstring>& top_paths)
{
    top_paths.clear();
    if (!browse_mode() || browse_archive_.empty())
        return false;
    const std::vector<std::wstring> names = selected_entry_names();
    if (names.empty())
        return false;
    std::wstring temp_dir;
    std::vector<std::wstring> exact;
    if (!extract_names_to_temp(names, &temp_dir, exact))
        return false;
    for (const std::wstring& name : names) {
        const std::wstring full = join_path(temp_dir, first_component(name));
        if (std::find(top_paths.begin(), top_paths.end(), full) == top_paths.end())
            top_paths.push_back(full);
    }
    return !top_paths.empty();
}

bool MainWindow::copy_text_to_clipboard(const std::wstring& text)
{
    if (!OpenClipboard(hwnd_))
        return false;
    EmptyClipboard();
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    bool ok = false;
    if (memory) {
        auto* data = static_cast<wchar_t*>(GlobalLock(memory));
        if (data) {
            memcpy(data, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(memory);
            ok = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
        }
        if (!ok)
            GlobalFree(memory);
    }
    CloseClipboard();
    return ok;
}

bool MainWindow::copy_files_to_clipboard(const std::vector<std::wstring>& paths)
{
    if (paths.empty() || !OpenClipboard(hwnd_))
        return false;
    EmptyClipboard();
    size_t bytes = sizeof(DROPFILES);
    for (const std::wstring& p : paths)
        bytes += (p.size() + 1) * sizeof(wchar_t);
    bytes += sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    bool ok = false;
    if (memory) {
        auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
        if (files) {
            files->pFiles = sizeof(DROPFILES);
            files->fWide = TRUE;
            wchar_t* cursor = reinterpret_cast<wchar_t*>(
                reinterpret_cast<BYTE*>(files) + sizeof(DROPFILES));
            for (const std::wstring& p : paths) {
                memcpy(cursor, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
                cursor += p.size() + 1;
            }
            *cursor = L'\0';
            GlobalUnlock(memory);
            ok = SetClipboardData(CF_HDROP, memory) != nullptr;
        }
        if (!ok)
            GlobalFree(memory);
    }
    CloseClipboard();
    return ok;
}

void MainWindow::ctx_run()
{
    if (running_)
        return;
    if (browse_mode()) {
        if (!selected_entry_names().empty()) {
            ctx_view_file();
            return;
        }
        set_status(L"Select a file to run.", true);
    } else {
        const int target = folder_target_row();
        if (target < 0 || target >= static_cast<int>(folder_rows_.size())) {
            set_status(L"Select a file first.", true);
        } else {
            const FolderRow& r = folder_rows_[target];
            if (r.kind == FolderRowKind::Up || r.kind == FolderRowKind::Folder)
                navigate_folder(r.path);
            else if (r.kind == FolderRowKind::Archive)
                open_archive(r.path);
            else
                shell_open(r.path);
            return;
        }
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_view_file()
{
    if (running_)
        return;
    if (browse_mode()) {
        std::wstring temp_dir;
        std::vector<std::wstring> exact;
        if (!extract_names_to_temp(selected_entry_names(), &temp_dir, exact)) {
            set_status(L"Select an entry to view.", true);
        } else {
            for (const std::wstring& p : exact)
                shell_open(p);
            return;
        }
    } else if (folder_target_row() >= 0 &&
               folder_target_row() < static_cast<int>(folder_rows_.size())) {
        const FolderRow& r = folder_rows_[folder_target_row()];
        if (r.kind == FolderRowKind::Up || r.kind == FolderRowKind::Folder) {
            navigate_folder(r.path);
            return;
        }
        if (r.kind == FolderRowKind::Archive) {
            open_archive(r.path);
            return;
        }
        // View a copy from a temp folder (read-only semantics).
        const std::wstring temp_dir = make_drag_temp_dir();
        if (!temp_dir.empty()) {
            const std::wstring copy = join_path(temp_dir, r.name);
            if (CopyFileW(r.path.c_str(), copy.c_str(), TRUE)) {
                shell_open(copy);
                return;
            }
        }
        shell_open(r.path);
        return;
    } else {
        set_status(L"Select a file to view.", true);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_select_all()
{
    if (running_)
        return;
    if (browse_mode()) {
        std::fill(browse_selected_.begin(), browse_selected_.end(), 1);
        set_status(std::to_wstring(browse_entries_.size()) + L" entries selected.", false);
    } else {
        // Ctrl+A selects ROWS (highlight only); staging is untouched.
        folder_selected_flags_.assign(folder_rows_.size(), 1);
        if (!folder_rows_.empty() && folder_selected_ < 0)
            folder_selected_ = 0;
        set_status(std::to_wstring(folder_rows_.size()) + L" rows selected.", false);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_copy_files()
{
    if (running_)
        return;
    bool ok = false;
    if (browse_mode()) {
        std::vector<std::wstring> tops;
        ok = extract_selected_to_temp(tops) && copy_files_to_clipboard(tops);
        if (!ok)
            set_status(L"Select an entry to copy.", true);
    } else if (!folder_selection_paths().empty() ||
               (folder_target_row() >= 0 &&
                folder_target_row() < static_cast<int>(folder_rows_.size()) &&
                folder_rows_[folder_target_row()].kind != FolderRowKind::Up)) {
        std::vector<std::wstring> paths = folder_selection_paths();
        if (paths.empty())
            paths.push_back(folder_rows_[folder_target_row()].path);
        ok = copy_files_to_clipboard(paths);
        if (!ok)
            set_status(L"Could not copy the file.", true);
    } else {
        set_status(L"Select a file first.", true);
    }
    if (ok)
        set_status(L"Copied to clipboard.", false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_copy_names()
{
    if (running_)
        return;
    std::wstring text;
    if (browse_mode()) {
        const std::vector<std::wstring> names = selected_entry_names();
        for (const std::wstring& n : names)
            text += n + L"\r\n";
        if (text.empty() && browse_archive_.empty() == false) {
            // Fall back to the currently viewed rows' entry names.
            for (int e : browse_view_entries_)
                if (e >= 0)
                    text += browse_entries_[e].name + L"\r\n";
        }
    } else if (!folder_selection_paths().empty()) {
        for (const std::wstring& p : folder_selection_paths())
            text += p + L"\r\n";
    } else if (folder_target_row() >= 0 &&
               folder_target_row() < static_cast<int>(folder_rows_.size())) {
        text = folder_rows_[folder_target_row()].path + L"\r\n";
    } else {
        for (const ListItem& item : items_)
            text += item.path + L"\r\n";
    }
    if (text.empty()) {
        set_status(L"Nothing to copy.", true);
    } else if (copy_text_to_clipboard(text)) {
        set_status(L"Copied full names to clipboard.", false);
    } else {
        set_status(L"Could not copy the names.", true);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_add_to_archive()
{
    if (running_)
        return;
    if (browse_mode()) {
        set_status(L"Already inside an archive — close it to add files.", true);
    } else {
        // Selection feeds staging here (and only here / checkbox / Space):
        // stage the selected rows (or the focus row), then open the dialog.
        stage_folder_selection();
        if (items_.empty())
            set_status(L"Select a file to add to an archive.", true);
        else if (show_compress_dialog())
            start_compress();
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::ctx_delete_selection()
{
    if (running_)
        return;
    if (browse_mode()) {
        // Remove-from-staging only: deselect (never touches disk).
        std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
        browse_anchor_ = -1;
        set_status(L"Selection cleared.", false);
    } else if (folder_target_row() >= 0 ||
               folder_has_selection()) {
        // Unstage every staged row in the selection (or the focus row when
        // nothing is selected). Never touches disk.
        std::vector<int> staged;
        for (int i = 0; i < static_cast<int>(folder_rows_.size()); ++i) {
            const bool in_scope =
                folder_has_selection() ? folder_row_selected(i) : i == folder_target_row();
            if (in_scope && folder_rows_[i].kind != FolderRowKind::Up &&
                row_is_staged(folder_rows_[i].path))
                staged.push_back(staged_index_of(folder_rows_[i].path));
        }
        if (staged.empty()) {
            set_status(L"Select a staged file to remove it from the list.", true);
        } else {
            std::sort(staged.begin(), staged.end(), std::greater<int>());
            for (int idx : staged)
                remove_item(idx);
            set_status(items_.empty() ? folder_summary_text()
                                      : std::to_wstring(items_.size()) + L" item(s) ready.",
                       false);
        }
    } else {
        set_status(L"Select a staged file to remove it from the list.", true);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_context_menu(POINT pt)
{
    if (running_ || !hwnd_)
        return;
    enum : UINT {
        kRun = 2001, kSelectAll = 2002, kCopyFiles = 2003, kCopyNames = 2004,
        kAddArchive = 2005, kDelete = 2006, kView = 2007,
        kSortName = 2101, kSortSize = 2102, kSortDate = 2103, kSortType = 2104,
        kSortAsc = 2105,
    };
    const bool browse = browse_mode();
    const bool has_row = !browse && folder_selected_ >= 0 &&
                         folder_selected_ < static_cast<int>(folder_rows_.size());
    const bool has_row_nonup =
        has_row && folder_rows_[folder_selected_].kind != FolderRowKind::Up;
    // Selection first, focus (cursor) row as the fallback target.
    const bool folder_sel_nonup = !folder_selection_paths().empty();
    const bool has_sel = browse ? !selected_entry_names().empty()
                                : (folder_sel_nonup || has_row_nonup);
    bool staged_sel = false;
    if (!browse) {
        for (int i = 0; i < static_cast<int>(folder_rows_.size()) && !staged_sel; ++i) {
            const bool in_scope =
                folder_has_selection() ? folder_row_selected(i)
                                       : i == folder_selected_;
            staged_sel = in_scope && folder_rows_[i].kind != FolderRowKind::Up &&
                         row_is_staged(folder_rows_[i].path);
        }
    }

    std::vector<MenuEntry> items;
    append_menu_item(items, kRun, L"Run", L"", browse ? has_sel : has_row, false);
    append_menu_separator(items);
    append_menu_item(items, kSelectAll, L"Select all", L"Ctrl+A",
                     browse ? !browse_entries_.empty() : !folder_rows_.empty(), false);
    append_menu_item(items, kCopyFiles, L"Copy files to clipboard", L"Ctrl+C", has_sel,
                     false);
    append_menu_item(items, kCopyNames, L"Copy full names to clipboard", L"",
                     browse ? (has_sel || !browse_view_entries_.empty())
                            : (has_sel || !items_.empty()),
                     false);
    append_menu_item(items, kAddArchive, L"Add files to archive", L"Alt+A",
                     !browse && (has_sel || !items_.empty()), false);
    append_menu_item(items, kDelete, L"Delete files", L"Del", browse ? has_sel : staged_sel,
                     false);
    append_menu_item(items, kView, L"View file", L"Alt+V", browse ? has_sel : has_row, false);
    append_menu_separator(items);
    // Deferred to a later round (explicitly not in this scope):
    // Create a new folder, Rename, and the View as submenu.
    {
        MenuEntry sort_entry;
        sort_entry.label = L"Sort by";
        append_menu_item(sort_entry.submenu, kSortName, L"Name", L"", !browse,
                         sort_key_ == SortKey::Name);
        append_menu_item(sort_entry.submenu, kSortSize, L"Size", L"", !browse,
                         sort_key_ == SortKey::Size);
        append_menu_item(sort_entry.submenu, kSortDate, L"Date", L"", !browse,
                         sort_key_ == SortKey::Date);
        append_menu_item(sort_entry.submenu, kSortType, L"Type", L"", !browse,
                         sort_key_ == SortKey::Type);
        append_menu_separator(sort_entry.submenu);
        append_menu_item(sort_entry.submenu, kSortAsc, L"Ascending", L"", !browse,
                         sort_ascending_);
        items.push_back(std::move(sort_entry));
    }

    POINT screen_pt = pt;
    ClientToScreen(hwnd_, &screen_pt);
    const UINT cmd = run_win11_menu(hwnd_, theme_, font_label_, font_control_,
                                    font_icon_small_, items, screen_pt, 240);
    switch (cmd) {
    case kRun: ctx_run(); break;
    case kSelectAll: ctx_select_all(); break;
    case kCopyFiles: ctx_copy_files(); break;
    case kCopyNames: ctx_copy_names(); break;
    case kAddArchive: ctx_add_to_archive(); break;
    case kDelete: ctx_delete_selection(); break;
    case kView: ctx_view_file(); break;
    case kSortName: sort_key_ = SortKey::Name; refresh_folder_view(); break;
    case kSortSize: sort_key_ = SortKey::Size; refresh_folder_view(); break;
    case kSortDate: sort_key_ = SortKey::Date; refresh_folder_view(); break;
    case kSortType: sort_key_ = SortKey::Type; refresh_folder_view(); break;
    case kSortAsc:
        sort_ascending_ = !sort_ascending_;
        refresh_folder_view();
        break;
    default: break;
    }
    if (hwnd_ && IsWindow(hwnd_))
        InvalidateRect(hwnd_, nullptr, FALSE);
}

int MainWindow::header_divider_at(POINT pt) const
{
    const Layout lay = layout();
    if (!pt_in(lay.col_header, pt))
        return -1;
    const int x = MulDiv(pt.x, 96, dpi_ > 0 ? dpi_ : 96);
    for (int i = 0; i < kColCount; ++i) {
        const int c = col_order_[i];
        if (!lay.col_vis[c])
            continue;
        if (lay.col_r[c] < lay.cols_view_l || lay.col_r[c] > lay.cols_view_r)
            continue;
        if (std::abs(x - lay.col_r[c]) <= 4)
            return c;
    }
    return -1;
}

bool MainWindow::splitter_at(POINT pt) const
{
    return pt_in(layout().splitter, pt);
}

void MainWindow::reset_columns_default()
{
    static const int kDefW[kColCount] = {170, 76, 76, 92, 104, 56};
    for (int i = 0; i < kColCount; ++i) {
        col_width_[i] = kDefW[i];
        col_visible_[i] = true;
        col_order_[i] = i;
    }
    hscroll_offset_ = 0;
    // Default = reset order/visibility/widths, then fit ALL visible columns
    // (including the last) to their content.
    auto_fit_all_columns();
    save_config();
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::auto_fit_column(int col)
{
    if (col < 0 || col >= kColCount)
        return;
    const UiFont& font = col == 0 ? font_label_ : font_small_;
    const int dpi = dpi_ > 0 ? dpi_ : 96;
    auto to_logical = [&](int px) { return (px * 96 + dpi - 1) / dpi; };
    int best = to_logical(text_measure(font_eyebrow_, kColumnSpecs[col].label).cx);
    if (!browse_mode() && (col == 0 || col == 1 || col == 3 || col == 4)) {
        const std::wstring sorted_header = std::wstring(kColumnSpecs[col].label) + L" \u25B2";
        best = std::max(best, to_logical(text_measure(font_eyebrow_, sorted_header).cx));
    }
    auto consider_col = [&](const std::wstring& s) {
        if (!s.empty())
            best = std::max(best, to_logical(text_measure(font, s).cx));
    };
    if (browse_mode()) {
        for (size_t i = 0; i < browse_view_entries_.size(); ++i) {
            const int ei = browse_view_entries_[i];
            if (col == 0) {
                consider_col(browse_view_names_[i]);
                continue;
            }
            if (ei < 0 || ei >= static_cast<int>(browse_entries_.size()))
                continue;
            const EntryItem& e = browse_entries_[ei];
            switch (col) {
            case 1: consider_col(format_number(e.size)); break;
            case 2: consider_col(e.is_dir ? L"—" : format_number(e.compressed_size)); break;
            case 3: consider_col(browse_type_label(e.is_dir, e.name)); break;
            case 4: consider_col(format_modified_unix(e.modified_unix)); break;
            case 5: consider_col(format_crc32(e.crc32)); break;
            default: break;
            }
        }
    } else {
        for (const FolderRow& r : folder_rows_) {
            const bool dir = r.kind == FolderRowKind::Folder || r.kind == FolderRowKind::Up;
            switch (col) {
            case 0: consider_col(r.name); break;
            case 1: consider_col(dir ? L"—" : format_size(r.size)); break;
            case 3:
                consider_col(r.kind == FolderRowKind::Up
                                 ? L"Up one level"
                                 : type_label(r.kind == FolderRowKind::Folder, r.is_archive, r.path));
                break;
            case 4: consider_col(r.modified.empty() ? L"—" : r.modified); break;
            default: break;
            }
        }
    }
    // Widest header (incl. sort indicator) / cell + horizontal margins.
    col_width_[col] = std::clamp(best + 16, kColumnMinW[col], kColumnMaxW);
    save_config();
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::auto_fit_all_columns()
{
    const bool browse = browse_mode();
    for (int i = 0; i < kColCount; ++i) {
        const int c = col_order_[i];
        if (!browse && (c == 2 || c == 5))
            continue;
        if (c != 0 && !col_visible_[c])
            continue;
        auto_fit_column(c);
    }
}

void MainWindow::set_hscroll_from_x(int px, const Layout& lay)
{
    if (lay.hscroll_max <= 0) {
        hscroll_offset_ = 0;
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    const int dpi = dpi_ > 0 ? dpi_ : 96;
    const int track_l = lay.scrollbar_h.left;
    const int track_w = std::max(1, static_cast<int>(lay.scrollbar_h.right - lay.scrollbar_h.left));
    const int view_w = S(std::max(1, lay.cols_view_r - lay.cols_view_l), dpi);
    const int total_w = std::max(1, S(lay.cols_total_w, dpi));
    const int thumb_w = std::max(S(24, dpi), track_w * view_w / total_w);
    const int travel = std::max(1, track_w - thumb_w);
    const int pos = std::clamp(px - track_l - thumb_w / 2, 0, travel);
    hscroll_offset_ = std::clamp(pos * lay.hscroll_max / travel, 0, lay.hscroll_max);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_header_menu(POINT pt)
{
    if (running_ || !hwnd_)
        return;
    enum : UINT { kDefault = 2299, kFitAll = 2298, kFitOne = 2297, kColBase = 2200 };
    static const wchar_t* const kLabels[kColCount] = {L"Name", L"Size", L"Packed",
                                                      L"Type", L"Modified", L"CRC32"};
    std::vector<MenuEntry> items;
    for (int i = 0; i < kColCount; ++i) {
        const int c = col_order_[i];
        if (!browse_mode() && (c == 2 || c == 5))
            continue;
        append_menu_item(items, kColBase + static_cast<UINT>(c), kLabels[c], L"", true,
                         col_visible_[c]);
    }
    append_menu_separator(items);
    append_menu_item(items, kFitOne, L"Size Column to Fit", L"", true, false);
    append_menu_item(items, kFitAll, L"Size All Columns to Fit", L"", true, false);
    append_menu_item(items, kDefault, L"Default (fit all columns)", L"", true, false);
    POINT screen_pt = pt;
    ClientToScreen(hwnd_, &screen_pt);
    const UINT cmd = run_win11_menu(hwnd_, theme_, font_label_, font_control_,
                                    font_icon_small_, items, screen_pt, 240);
    if (cmd == kDefault) {
        reset_columns_default();
        return;
    }
    if (cmd == kFitAll) {
        auto_fit_all_columns();
        return;
    }
    if (cmd == kFitOne) {
        const Layout lay = layout();
        const int x_log = MulDiv(pt.x, 96, dpi_ > 0 ? dpi_ : 96);
        int col = 0;
        for (int i = 0; i < kColCount; ++i) {
            const int c = col_order_[i];
            if (lay.col_vis[c] && x_log >= lay.col_l[c] && x_log < lay.col_r[c]) {
                col = c;
                break;
            }
        }
        auto_fit_column(col);
        return;
    }
    if (cmd >= kColBase && cmd < kColBase + static_cast<UINT>(kColCount)) {
        const int c = static_cast<int>(cmd - kColBase);
        if (c != 0)  // Name always stays visible
            col_visible_[c] = !col_visible_[c];
        save_config();
    }
    if (hwnd_ && IsWindow(hwnd_))
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::set_status(const std::wstring& text, bool error)
{
    status_text_ = text;
    status_is_error_ = error;
}

// ---- Config -----------------------------------------------------------------

void MainWindow::load_config()
{
    const std::wstring ini = config_file_path();
    if (ini.empty())
        return;
    wchar_t profile[64] = {};
    wchar_t format[16] = {};
    wchar_t output_dir[MAX_PATH] = {};
    GetPrivateProfileStringW(L"general", L"profile", L"Default", profile, 64,
                             ini.c_str());
    GetPrivateProfileStringW(L"general", L"format", L"lcp", format, 16,
                             ini.c_str());
    GetPrivateProfileStringW(L"general", L"output_dir", L"", output_dir,
                             MAX_PATH, ini.c_str());
    for (int i = 0; i < 5; ++i) {
        if (wcscmp(profile, kProfileNames[i]) == 0)
            profile_index_ = i;
    }
    use_zip_ = wcscmp(format, L"zip") == 0;
    output_dir_ = output_dir;
    // Resizable columns + pane split (validated; corrupt values fall back).
    wchar_t cols_w[128] = {};
    wchar_t cols_vis[32] = {};
    GetPrivateProfileStringW(L"general", L"columns_w", L"", cols_w, 128, ini.c_str());
    GetPrivateProfileStringW(L"general", L"columns_vis", L"", cols_vis, 32, ini.c_str());
    if (cols_w[0]) {
        int parsed[kColCount] = {};
        int count = swscanf_s(cols_w, L"%d,%d,%d,%d,%d,%d", &parsed[0], &parsed[1],
                              &parsed[2], &parsed[3], &parsed[4], &parsed[5]);
        if (count == kColCount) {
            for (int i = 0; i < kColCount; ++i)
                col_width_[i] = std::clamp(parsed[i], kColumnMinW[i], kColumnMaxW);
        }
    }
    hscroll_offset_ = 0;
    if (cols_vis[0]) {
        bool any = false;
        for (int i = 0; i < kColCount && cols_vis[i]; ++i) {
            col_visible_[i] = cols_vis[i] == L'1';
            any = any || col_visible_[i];
        }
        col_visible_[0] = true;
        if (!any)
            for (int i = 0; i < kColCount; ++i)
                col_visible_[i] = true;
    }
    const int split = static_cast<int>(GetPrivateProfileIntW(L"general", L"split_left", 0, ini.c_str()));
    split_left_ = (split >= 360 && split <= 2000) ? split : 0;
    window_placement_ = lc::placement::WindowPlacement{};
    wchar_t wx[32] = {};
    GetPrivateProfileStringW(L"general", L"window_x", L"", wx, 32, ini.c_str());
    wchar_t wy[32] = {};
    GetPrivateProfileStringW(L"general", L"window_y", L"", wy, 32, ini.c_str());
    wchar_t ww[32] = {};
    GetPrivateProfileStringW(L"general", L"window_w", L"", ww, 32, ini.c_str());
    wchar_t wh[32] = {};
    GetPrivateProfileStringW(L"general", L"window_h", L"", wh, 32, ini.c_str());
    if (wx[0] && wy[0] && ww[0] && wh[0]) {
        window_placement_.x = _wtoi(wx);
        window_placement_.y = _wtoi(wy);
        window_placement_.w = _wtoi(ww);
        window_placement_.h = _wtoi(wh);
        window_placement_.maximized =
            GetPrivateProfileIntW(L"general", L"window_maximized", 0, ini.c_str()) != 0;
        if (window_placement_.w > 0 && window_placement_.h > 0)
            window_placement_.position_set = true;
    }
    wchar_t cols_order[64] = {};
    GetPrivateProfileStringW(L"general", L"columns_order", L"", cols_order, 64, ini.c_str());
    if (cols_order[0]) {
        int parsed[kColCount] = {};
        const int count = swscanf_s(cols_order, L"%d,%d,%d,%d,%d,%d", &parsed[0],
                                    &parsed[1], &parsed[2], &parsed[3], &parsed[4],
                                    &parsed[5]);
        bool perm = count == kColCount;
        if (perm) {
            bool seen[kColCount] = {};
            for (int i = 0; i < kColCount; ++i) {
                if (parsed[i] < 0 || parsed[i] >= kColCount || seen[parsed[i]]) {
                    perm = false;
                    break;
                }
                seen[parsed[i]] = true;
            }
        }
        if (perm) {
            for (int i = 0; i < kColCount; ++i)
                col_order_[i] = parsed[i];
        }
    }
}

void MainWindow::save_config() const
{
    std::wstring cols_w;
    std::wstring cols_vis;
    std::wstring cols_order;
    for (int i = 0; i < kColCount; ++i) {
        if (i > 0) {
            cols_w += L",";
            cols_order += L",";
        }
        cols_w += std::to_wstring(col_width_[i]);
        cols_vis += col_visible_[i] ? L"1" : L"0";
        cols_order += std::to_wstring(col_order_[i]);
    }
    save_config_atomic(kProfileNames[profile_index_], use_zip_, output_dir_, cols_w,
                       cols_vis, split_left_, cols_order, &window_placement_);
}

// ---- Jobs -------------------------------------------------------------------

// ---- "Add to archive" dialog (WinRAR UX, Light theme window) ----------------

// (global scope: MainWindow declares this proc a friend)
static MainWindow* g_compact_owner = nullptr;
static bool g_compact_done = false;
static bool g_compact_ok = false;

// ---- Add-to-archive dialog (owner-drawn, themed; no stock child controls
// except the name EDIT, unthemed with WM_CTLCOLOREDIT). Rects are computed
// from the client size in logical units and shared by paint + hit testing.
static int g_compact_fmt_zip = 0;
static int g_compact_profile_sel = 2;
static std::wstring g_dlg_text;
static int g_dlg_caret = 0;
static std::size_t g_dlg_scroll = 0;
static bool g_dlg_caret_on = true;
static RECT g_dlg_rc_edit{};
static RECT g_dlg_rc_fmt[6]{};
static const wchar_t* const kDlgFormats[6] = {L".lcp", L".zip", L".zipx",
                                              L".7z", L".tar.zst", L".tar.xz"};
static const wchar_t* const kDlgFormatLabels[6] = {
    L".lcp (native)", L".zip (compatible)", L".zipx (zstd)",
    L".7z", L".tar.zst", L".tar.xz"};
static int g_compact_fmt = 0;
static RECT g_dlg_rc_prof[5]{};
static RECT g_dlg_rc_ok{};
static RECT g_dlg_rc_cancel{};
static RECT g_dlg_rc_close{};

static constexpr int kDlgLogicalW = 560;
static constexpr int kDlgLogicalH = 456;

static void dlg_compute_rects(HWND hwnd)
{
    const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    RECT client{};
    GetClientRect(hwnd, &client);
    const int cw = MulDiv(client.right - client.left, 96, dpi);
    const int ch = MulDiv(client.bottom - client.top, 96, dpi);
    (void)cw;
    (void)ch;
    auto R = [&](int l, int t, int r, int b) {
        return RECT{S(l), S(t), S(r), S(b)};
    };
    // Title strip close button (46x32 logical, centered in the 40 px strip).
    g_dlg_rc_close = R(kDlgLogicalW - 46, 4, kDlgLogicalW, 36);
    g_dlg_rc_edit = R(32, 110, kDlgLogicalW - 32, 146);
    const int grid_l = 32;
    const int grid_r = kDlgLogicalW - 32;
    const int col_w = (grid_r - grid_l - 16) / 3;
    for (int i = 0; i < 6; ++i) {
        const int x = grid_l + (i % 3) * (col_w + 8);
        const int y = 178 + (i / 3) * 36;
        g_dlg_rc_fmt[i] = R(x, y, x + col_w, y + 30);
    }
    for (int i = 0; i < 5; ++i) {
        const int x = grid_l + (i % 3) * (col_w + 8);
        const int y = 316 + (i / 3) * 36;
        g_dlg_rc_prof[i] = R(x, y, x + col_w, y + 30);
    }
    const int by = kDlgLogicalH - 16 - 36;
    const int btn_w = 96;
    g_dlg_rc_cancel = R(kDlgLogicalW - 32 - btn_w, by, kDlgLogicalW - 32, by + 36);
    g_dlg_rc_ok = R(kDlgLogicalW - 32 - btn_w * 2 - 8, by,
                    kDlgLogicalW - 32 - btn_w - 8, by + 36);
}

LRESULT CALLBACK compress_dialog_wndproc(HWND hwnd, UINT message, WPARAM wparam,
                                         LPARAM lparam)
{
    MainWindow* owner = g_compact_owner;
    auto finish = [&](bool ok) {
        if (ok && owner) {
            owner->compress_output_override_ = g_dlg_text;
            owner->use_zip_ = g_compact_fmt_zip != 0;
            owner->format_ext_ = kDlgFormats[g_compact_fmt];
            owner->profile_index_ = g_compact_profile_sel;
            owner->save_config();
            g_compact_ok = true;
        }
        g_compact_done = true;
        DestroyWindow(hwnd);
    };
    const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    switch (message) {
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
        ScreenToClient(hwnd, &pt);
        dlg_compute_rects(hwnd);
        if (PtInRect(&g_dlg_rc_close, pt))
            return HTCLIENT;
        if (pt.y >= 0 && pt.y < S(40))
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CREATE: {
        // Owner-drawn text field: same DirectWrite font as the main window,
        // vertically centered (a stock EDIT uses another font and top-aligns).
        g_dlg_text = owner ? (owner->compress_output_override_.empty()
                                 ? owner->derived_archive_path()
                                 : owner->compress_output_override_)
                           : std::wstring{};
        g_dlg_caret = static_cast<int>(g_dlg_text.size());
        g_dlg_scroll = 0;
        g_dlg_caret_on = true;
        SetTimer(hwnd, 1, 530, nullptr);
        SetFocus(hwnd);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        Canvas canvas;
        const Theme fallback{};
        const Theme& theme = owner ? owner->theme_ : fallback;
        if (!canvas.begin(dc, width, height, theme.bg, dpi)) {
            EndPaint(hwnd, &ps);
            return 0;
        }
        dlg_compute_rects(hwnd);
        const int dpi_scale = dpi > 0 ? dpi : 96;
        auto L = [&](int v) { return MulDiv(v, dpi_scale, 96); };
        auto R = [&](int l, int t, int r, int b) {
            return RECT{L(l), L(t), L(r), L(b)};
        };
        POINT cursor{};
        GetCursorPos(&cursor);
        ScreenToClient(hwnd, &cursor);
        auto hover = [&](const RECT& r) { return PtInRect(&r, cursor) != FALSE; };

        // Win11 custom dialog frame: Mica title strip with close caption button,
        // soft chrome body and elevated content cards.
        paint_mica_strip(canvas, theme, 0, 0, width, L(40), dpi);
        canvas.fill_rect(0, L(40) - std::max(1, L(1)), width, L(40), theme.title_edge);
        {
            const RECT ti = R(12, 10, 32, 30);
            UiFont fallback_icon_font;
            if (!owner)
                fallback_icon_font = make_icon_font(12, dpi);
            const UiFont& icon_small_font =
                owner ? owner->font_icon_small_ : fallback_icon_font;
            if (owner && owner->icon_) {
                DrawIconEx(canvas.dc(), ti.left, ti.top, owner->icon_, L(20), L(20), 0,
                           nullptr, DI_NORMAL);
                canvas.sync_gdi();
            } else {
                canvas.boxed(ti.left, ti.top, ti.right, ti.bottom, L(5), theme.accent,
                             theme.accent);
                canvas.text(icon_small_font, L"\uE7B8", ti, DT_CENTER | DT_VCENTER,
                            theme.on_accent);
            }
            const std::wstring title = std::wstring(L"Add to archive") + lc_title_suffix();
            if (owner)
                canvas.text(owner->font_status_, title, R(40, 8, kDlgLogicalW - 150, 32),
                            DT_LEFT | DT_VCENTER, theme.title_text_active);
            paint_caption_button(canvas, theme, g_dlg_rc_close, 2, hover(g_dlg_rc_close),
                                 false, false, dpi);
        }
        canvas.fill_rect(0, L(40), width, height, theme.chrome);

        auto card = [&](int t, int b) {
            const RECT r = R(16, t, kDlgLogicalW - 16, b);
            canvas.boxed(r.left, r.top, r.right, r.bottom, L(12), theme.card,
                         theme.card_border);
        };
        auto label = [&](const std::wstring& text, int x, int y, int w, bool section) {
            if (!owner)
                return;
            canvas.text(section ? owner->font_section_ : owner->font_eyebrow_, text,
                        R(x, y, x + w, y + (section ? 20 : 14)), DT_LEFT | DT_VCENTER,
                        section ? theme.text : theme.text2);
        };

        card(52, 260);
        label(L"Archive", 32, 62, 200, true);
        label(L"Archive name", 32, 90, 300, false);
        // Focused text field.
        canvas.boxed(g_dlg_rc_edit.left, g_dlg_rc_edit.top, g_dlg_rc_edit.right,
                     g_dlg_rc_edit.bottom, L(6), theme.field_focus_fill,
                     theme.control_focus_border);
        if (owner) {
            const int avail = (g_dlg_rc_edit.right - g_dlg_rc_edit.left) - L(20);
            if (g_dlg_scroll > g_dlg_text.size())
                g_dlg_scroll = g_dlg_text.size();
            if (static_cast<std::size_t>(g_dlg_caret) < g_dlg_scroll)
                g_dlg_scroll = static_cast<std::size_t>(g_dlg_caret);
            while (g_dlg_scroll < static_cast<std::size_t>(g_dlg_caret) &&
                   canvas.text_size(owner->font_label_,
                                    g_dlg_text.substr(g_dlg_scroll,
                                                      static_cast<std::size_t>(g_dlg_caret) -
                                                          g_dlg_scroll))
                           .cx > avail)
                ++g_dlg_scroll;
            const std::wstring shown = g_dlg_text.substr(g_dlg_scroll);
            canvas.text(owner->font_label_, shown,
                        RECT{g_dlg_rc_edit.left + L(10), g_dlg_rc_edit.top,
                             g_dlg_rc_edit.right - L(10), g_dlg_rc_edit.bottom},
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, theme.text);
            if (g_dlg_caret_on) {
                const int caret_x = g_dlg_rc_edit.left + L(10) +
                                    canvas.text_size(owner->font_label_,
                                                     g_dlg_text.substr(
                                                         g_dlg_scroll,
                                                         static_cast<std::size_t>(g_dlg_caret) -
                                                             g_dlg_scroll))
                                        .cx;
                canvas.fill_rect(caret_x, g_dlg_rc_edit.top + L(8), caret_x + std::max(1, L(1)),
                                 g_dlg_rc_edit.bottom - L(8), theme.text);
            }
        }
        label(L"Archive format", 32, 156, 300, false);
        auto radio_row = [&](const RECT& r, const wchar_t* text, bool selected) {
            const bool hov = hover(r);
            if (hov)
                canvas.round_fill(r.left, r.top, r.right, r.bottom, L(6), theme.cmd_hover);
            const int cy = (r.top + r.bottom) / 2;
            const int rad = L(9);
            const int cx = r.left + L(4) + rad;
            const RECT outer{cx - rad, cy - rad, cx + rad, cy + rad};
            if (selected) {
                canvas.boxed(outer.left, outer.top, outer.right, outer.bottom, rad,
                             theme.control, theme.accent);
                const int ir = L(4);
                canvas.round_fill(cx - ir, cy - ir, cx + ir, cy + ir, ir, theme.accent);
            } else {
                canvas.boxed(outer.left, outer.top, outer.right, outer.bottom, rad,
                             theme.control, theme.control_border);
            }
            if (owner)
                canvas.text(owner->font_label_, text,
                            RECT{r.left + L(30), r.top, r.right - L(4), r.bottom},
                            DT_LEFT | DT_VCENTER, theme.text);
        };
        for (int i = 0; i < 6; ++i)
            radio_row(g_dlg_rc_fmt[i], kDlgFormatLabels[i], g_compact_fmt == i);

        card(272, 396);
        label(L"Compression profile", 32, 282, 300, true);
        static const wchar_t* const kNames[5] = {L"Store", L"Fast", L"Default", L"Maximum",
                                                 L"Ultra"};
        for (int i = 0; i < 5; ++i)
            radio_row(g_dlg_rc_prof[i], kNames[i], g_compact_profile_sel == i);

        auto button = [&](const RECT& r, const wchar_t* text, bool accent) {
            const bool hov = hover(r);
            if (accent) {
                const bool pressed = hov && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
                const COLORREF fill = pressed ? theme.accent_pressed
                                              : (hov ? theme.accent_hover : theme.accent);
                canvas.boxed(r.left, r.top, r.right, r.bottom, L(6), fill, fill);
                if (owner)
                    canvas.text(owner->font_button_, text, r, DT_CENTER | DT_VCENTER,
                                theme.on_accent);
            } else {
                const bool pressed = hov && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
                const COLORREF fill = pressed ? theme.pressed
                                              : (hov ? theme.cmd_hover : theme.control);
                canvas.boxed(r.left, r.top, r.right, r.bottom, L(6), fill,
                             theme.control_border);
                if (owner)
                    canvas.text(owner->font_button_, text, r, DT_CENTER | DT_VCENTER,
                                theme.text);
            }
        };
        button(g_dlg_rc_cancel, L"Cancel", false);
        button(g_dlg_rc_ok, L"OK", true);
        canvas.end(0, 0);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (g_compact_owner) {
            g_compact_owner->apply_theme_mode(true);
            apply_window_theme(hwnd, g_compact_owner->theme_);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_TIMER:
        if (wparam == 1) {
            g_dlg_caret_on = !g_dlg_caret_on;
            InvalidateRect(hwnd, &g_dlg_rc_edit, FALSE);
        }
        break;
    case WM_CHAR: {
        const wchar_t ch = static_cast<wchar_t>(wparam);
        if (ch >= 32 && ch != 127) {
            g_dlg_text.insert(static_cast<std::size_t>(g_dlg_caret), 1, ch);
            ++g_dlg_caret;
            g_dlg_caret_on = true;
            InvalidateRect(hwnd, &g_dlg_rc_edit, FALSE);
        }
        break;
    }
    case WM_KEYDOWN: {
        bool changed = true;
        switch (wparam) {
        case VK_BACK:
            if (g_dlg_caret > 0) {
                g_dlg_text.erase(static_cast<std::size_t>(g_dlg_caret - 1), 1);
                --g_dlg_caret;
            }
            break;
        case VK_DELETE:
            if (g_dlg_caret < static_cast<int>(g_dlg_text.size()))
                g_dlg_text.erase(static_cast<std::size_t>(g_dlg_caret), 1);
            break;
        case VK_LEFT:
            if (g_dlg_caret > 0)
                --g_dlg_caret;
            break;
        case VK_RIGHT:
            if (g_dlg_caret < static_cast<int>(g_dlg_text.size()))
                ++g_dlg_caret;
            break;
        case VK_HOME:
            g_dlg_caret = 0;
            break;
        case VK_END:
            g_dlg_caret = static_cast<int>(g_dlg_text.size());
            break;
        case VK_RETURN:
            finish(true);
            return 0;
        case VK_ESCAPE:
            finish(false);
            return 0;
        default:
            changed = false;
            break;
        }
        if (changed) {
            g_dlg_caret_on = true;
            InvalidateRect(hwnd, &g_dlg_rc_edit, FALSE);
        }
        break;
    }
    case WM_MOUSEMOVE: {
        {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        dlg_compute_rects(hwnd);
        if (PtInRect(&g_dlg_rc_close, pt)) {
            finish(false);
            return 0;
        }
        if (PtInRect(&g_dlg_rc_edit, pt)) {
            SetFocus(hwnd);
            if (owner) {
                const int click_x = pt.x - g_dlg_rc_edit.left - S(10);
                int acc = 0;
                int best = static_cast<int>(g_dlg_scroll);
                int best_dist = click_x >= 0 ? click_x : -click_x;
                Canvas measure;
                HDC mdc = GetDC(hwnd);
                if (measure.begin(mdc, 1, 1, owner->theme_.bg, dpi)) {
                    for (std::size_t i = g_dlg_scroll; i < g_dlg_text.size(); ++i) {
                        acc += measure.text_size(owner->font_label_,
                                                 std::wstring(1, g_dlg_text[i]))
                                   .cx;
                        const int dist = click_x >= acc ? click_x - acc : acc - click_x;
                        if (dist < best_dist) {
                            best_dist = dist;
                            best = static_cast<int>(i) + 1;
                        }
                    }
                }
                ReleaseDC(hwnd, mdc);
                g_dlg_caret = best;
                g_dlg_caret_on = true;
                InvalidateRect(hwnd, &g_dlg_rc_edit, FALSE);
            }
            return 0;
        }
        for (int i = 0; i < 6; ++i) {
            if (PtInRect(&g_dlg_rc_fmt[i], pt)) {
                g_compact_fmt = i;
                g_compact_fmt_zip = (i == 1) ? 1 : 0;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        for (int i = 0; i < 5; ++i) {
            if (PtInRect(&g_dlg_rc_prof[i], pt)) {
                g_compact_profile_sel = i;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (PtInRect(&g_dlg_rc_ok, pt)) {
            finish(true);
            return 0;
        }
        if (PtInRect(&g_dlg_rc_cancel, pt)) {
            finish(false);
            return 0;
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wparam) == 1) {
            finish(true);
            return 0;
        }
        if (LOWORD(wparam) == 2) {
            finish(false);
            return 0;
        }
        break;
    case WM_CLOSE:
        g_compact_done = true;
        DestroyWindow(hwnd);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

bool MainWindow::show_compress_dialog()
{
    if (running_ || items_.empty()) {
        if (items_.empty())
            set_status(L"Add at least one file to compress.", true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return false;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = compress_dialog_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = lc_add_archive_class_name();
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(101));
        wc.hIconSm = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101),
                                                   IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                   GetSystemMetrics(SM_CYSMICON),
                                                   LR_DEFAULTCOLOR));
        wc.hbrBackground = nullptr;
        RegisterClassExW(&wc);
        registered = true;
    }
    const int dpi = GetDpiForWindow(hwnd_);
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    RECT parent_rect{};
    GetWindowRect(hwnd_, &parent_rect);
    const int w = S(560), h = S(456);
    const int ox = parent_rect.left + ((parent_rect.right - parent_rect.left) - w) / 2;
    const int oy = parent_rect.top + ((parent_rect.bottom - parent_rect.top) - h) / 2;
    g_compact_owner = this;
    g_compact_done = false;
    g_compact_ok = false;
    g_compact_fmt_zip = use_zip_ ? 1 : 0;
    g_compact_fmt = g_compact_fmt_zip;
    {
        const std::wstring ext = effective_format_ext();
        for (int i = 0; i < 6; ++i)
            if (ext == kDlgFormats[i]) g_compact_fmt = i;
    }
    g_compact_profile_sel = profile_index_;
    const std::wstring dlg_title = std::wstring(L"Add to archive") + lc_title_suffix();
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, lc_add_archive_class_name(),
                               dlg_title.c_str(),
                               WS_CAPTION | WS_SYSMENU | WS_POPUP, ox, oy, w, h, hwnd_,
                               nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) {
        g_compact_owner = nullptr;
        return false;
    }
    apply_window_theme(dlg, theme_);
    ShowWindow(dlg, SW_SHOW);
    EnableWindow(hwnd_, FALSE);
    MSG msg{};
    while (!g_compact_done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // No child controls exist (owner-drawn field): IsDialogMessageW would
        // swallow WM_CHAR instead of dispatching it to this wndproc.
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (!IsWindow(dlg))
            break;
    }
    EnableWindow(hwnd_, TRUE);
    SetForegroundWindow(hwnd_);
    g_compact_owner = nullptr;
    return g_compact_ok;
}

void MainWindow::show_overflow_menu(POINT pt)
{
    if (running_ || !hwnd_)
        return;
    enum : UINT {
        kAdd = 1001,
        kExtract = 1002,
        kTest = 1003,
        kClearClose = 1004,
        kCompress = 1005,
        kExtractTo = 1006,
        kExtractSelected = 1007,
        kOptions = 1008,
        kExit = 1009,
        kAbout = 1010,
        kShortcuts = 1011,
        kAddFolder = 1012,
    };
    // Single Win11 overflow menu ("…") replacing the classic File/Commands/Tools/
    // Options/Help menu bar; every action stays reachable with the same behavior.
    std::vector<MenuEntry> items;
    append_menu_item(items, kAdd, L"Add files…", L"", !browse_mode());
    append_menu_item(items, kAddFolder, L"Add folder…", L"", !browse_mode());
    append_menu_separator(items);
    if (browse_mode()) {
        append_menu_item(items, kExtract, L"Extract all", L"", !browse_entries_.empty());
        append_menu_item(items, kExtractTo, L"Extract to folder…", L"",
                         !browse_entries_.empty());
        append_menu_item(items, kExtractSelected, L"Extract selected", L"",
                         !selected_entry_names().empty());
        append_menu_item(items, kClearClose, L"Close archive");
    } else {
        append_menu_item(items, kExtract, L"Extract Here", L"",
                         !selected_archive_path().empty());
        append_menu_item(items, kCompress, L"Compress…", L"",
                         !items_.empty() || folder_has_selection());
        append_menu_item(items, kClearClose, L"Clear list", L"", !items_.empty());
    }
    append_menu_item(items, kTest, L"Test integrity", L"",
                     browse_mode() ? !browse_archive_.empty()
                                   : !selected_archive_path().empty());
    append_menu_separator(items);
    append_menu_item(items, kOptions, L"Options…");
    append_menu_separator(items);
    append_menu_item(items, kAbout, L"About LightCompressor");
    append_menu_item(items, kShortcuts, L"Keyboard shortcuts");
    append_menu_separator(items);
    append_menu_item(items, kExit, L"Exit");

    POINT screen_pt = pt;
    ClientToScreen(hwnd_, &screen_pt);
    const UINT cmd = run_win11_menu(hwnd_, theme_, font_label_, font_control_,
                                    font_icon_small_, items, screen_pt, 240);
    if (IsWindow(hwnd_))
        InvalidateRect(hwnd_, nullptr, FALSE);
    switch (cmd) {
    case kAdd:
        if (!browse_mode())
            pick_and_add_files();
        break;
    case kAddFolder:
        if (!browse_mode()) {
            const std::wstring dir = pick_folder(hwnd_, L"Add folder");
            if (!dir.empty())
                add_paths({dir});
        }
        break;
    case kExtract:
        if (browse_mode()) {
            start_extract_all_browse();
        } else {
            const std::wstring archive = selected_archive_path();
            if (archive.empty())
                set_status(L"Add an archive (.lcp / .zip) to extract.", true);
            else
                start_extract(archive);
            if (hwnd_)
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
        break;
    case kExtractTo:
        if (browse_mode())
            start_extract_to_folder();
        break;
    case kExtractSelected:
        if (browse_mode())
            start_extract_selected_browse();
        break;
    case kTest:
        start_test();
        break;
    case kClearClose:
        if (browse_mode())
            close_browse();
        else
            clear_items();
        break;
    case kCompress:
        if (!browse_mode()) {
            if (items_.empty())
                stage_folder_selection();
            if (show_compress_dialog())
                start_compress();
        }
        break;
    case kOptions:
        show_options_dialog(hwnd_);
        break;
    case kExit:
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        break;
    case kAbout:
        show_options_dialog(hwnd_, true);
        break;
    case kShortcuts:
        MessageBoxW(hwnd_,
                    L"Mouse wheel: scroll the file list\r\n"
                    L"Double-click: open archive / enter folder (browse)\r\n"
                    L"Ctrl/Shift-click: multi-select (browse)\r\n"
                    L"Drag selected entries out: copy them via Explorer\r\n"
                    L"Esc: close this dialog / archive",
                    L"Keyboard shortcuts", MB_OK | MB_ICONINFORMATION);
        break;
    default:
        break;
    }
}

void MainWindow::start_compress()
{
    if (running_ || items_.empty()) {
        if (items_.empty())
            set_status(L"Add at least one file to compress.", true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    std::wstring archive = compress_output_override_.empty()
                               ? derived_archive_path()
                               : compress_output_override_;
    if (!compress_output_override_.empty()) {
        // A known typed extension wins as-is; otherwise the chosen
        // format chip (or the .lcp/.zip toggle) decides the extension.
        const std::wstring typed_ext = known_write_ext_of(archive);
        if (!typed_ext.empty()) {
            format_ext_ = typed_ext;
            use_zip_ = typed_ext == L".zip";
        } else {
            const std::wstring want = effective_format_ext();
            const std::size_t slash = archive.find_last_of(L"\\/");
            const std::size_t dot = archive.rfind(L'.');
            if (dot != std::wstring::npos &&
                (slash == std::wstring::npos || dot > slash))
                archive = archive.substr(0, dot) + want;
            else
                archive += want;
        }
    }
    if (archive.empty()) {
        set_status(L"Could not derive an output archive path.", true);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    // DEV write wall: refuse (fail closed) when the output is outside the
    // injected sandbox root, before any prompt, config save or job start.
    if (!lc_dev_write_allowed(archive)) {
        set_status(L"DEV sandbox: archive output is outside the injected sandbox folder; "
                   L"refusing to write.",
                   true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (GetFileAttributesW(archive.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const std::wstring prompt = L"Overwrite existing archive?\r\n" + archive;
        if (MessageBoxW(hwnd_, prompt.c_str(), L"LightCompressor",
                        MB_ICONWARNING | MB_YESNO) != IDYES) {
            set_status(L"Compression cancelled.", false);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
    }
    output_dir_ = parent_dir(archive);
    save_config();

    std::vector<std::wstring> inputs;
    std::uint64_t total = 0;
    for (const ListItem& item : items_) {
        inputs.push_back(item.path);
        total += item.size;
    }
    lc::JobOptions opts;
    opts.profile = static_cast<lc::core::ProfileId>(profile_index_);
    opts.archive_path = archive;
    job_input_bytes_ = total;
    start_job(JobMode::Compress, inputs, opts);
}

void MainWindow::start_extract(const std::wstring& archive)
{
    if (running_ || archive.empty())
        return;
    start_extract_to(archive, extract_dest_for(archive), JobMode::Extract, {});
}

void MainWindow::start_extract_to(const std::wstring& archive,
                                  const std::wstring& dest, JobMode mode,
                                  const std::vector<std::wstring>& entry_names)
{
    if (running_ || archive.empty() || dest.empty())
        return;
    // DEV write wall: extraction destinations outside the injected sandbox
    // root are refused before any job starts.
    if (!lc_dev_write_allowed(dest)) {
        set_status(L"DEV sandbox: extraction destination is outside the injected sandbox "
                   L"folder; refusing to write.",
                   true);
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    lc::JobOptions opts;
    opts.profile = static_cast<lc::core::ProfileId>(profile_index_);
    opts.archive_path = archive;
    opts.dest_dir = dest;
    job_dest_dir_ = dest;
    start_job(mode, {archive}, opts, entry_names);
}

void MainWindow::start_test()
{
    if (running_)
        return;
    const std::wstring archive = browse_mode() ? browse_archive_
                                               : selected_archive_path();
    if (archive.empty()) {
        set_status(L"Add an archive (.lcp / .zip) to test it first.", true);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    lc::JobOptions opts;
    opts.archive_path = archive;
    start_job(JobMode::Test, {archive}, opts);
}

void MainWindow::start_job(JobMode mode, const std::vector<std::wstring>& inputs,
                           const lc::JobOptions& opts,
                           const std::vector<std::wstring>& entry_names)
{
    if (worker_.joinable())
        worker_.join();
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        progress_ = ProgressSnapshot{};
    }
    cancel_requested_ = false;
    close_requested_ = false;
    job_mode_ = mode;
    job_archive_path_ = opts.archive_path;
    running_ = true;
    extract_progress_.reset();
    if ((mode == JobMode::Extract || mode == JobMode::ExtractSelected) &&
        (hwnd_ || progress_sink_factory_)) {
        if (progress_sink_factory_)
            extract_progress_ = std::make_unique<lc::ui::ExtractionProgressSession>(
                progress_sink_factory_());
        else
            extract_progress_ = std::make_unique<lc::ui::ExtractionProgressSession>();
        extract_progress_->start(hwnd_, lc::ui::progress_extract_title(opts.archive_path));
        if (hwnd_)
            SetTimer(hwnd_, kExtractProgressTimer, 33, nullptr);
    }
    set_status(mode == JobMode::Compress ? L"Compressing…"
                                         : (mode == JobMode::Test
                                                ? L"Testing archive…"
                                                : L"Extracting…"),
               false);
    worker_ = std::thread(&MainWindow::run_job, this, mode, inputs, opts, entry_names);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::run_job(JobMode mode, const std::vector<std::wstring>& inputs,
                         lc::JobOptions opts,
                         const std::vector<std::wstring>& entry_names)
{
    const auto started = std::chrono::steady_clock::now();
    const lc::ProgressFn progress = [this](const lc::Progress& update) {
        const std::wstring current = widen_narrow(update.current_file);
        {
            std::lock_guard<std::mutex> lock(progress_mutex_);
            progress_.fraction = update.fraction;
            progress_.done_bytes = update.done_bytes;
            progress_.total_bytes = update.total_bytes;
            progress_.phase = widen_narrow(update.phase);
            progress_.current_file = current;
        }
        if (hwnd_)
            PostMessageW(hwnd_, WM_APP_PROGRESS, 0, 0);
        if (extract_progress_)
            extract_progress_->report(current, update.done_bytes, update.total_bytes);
        return !cancel_requested_.load() &&
               !(extract_progress_ && extract_progress_->cancelled());
    };

    bool ok = false;
    std::wstring error;
    if (mode == JobMode::Compress)
        ok = lc::compress_paths(inputs, opts, progress, error);
    else if (mode == JobMode::Test)
        ok = lc::test_archive(opts, progress, error);
    else if (mode == JobMode::ExtractSelected)
        ok = lc::extract_entries(opts, entry_names, progress, error);
    else
        ok = lc::extract_archive(opts, progress, error);

    const double elapsed = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - started)
                               .count();
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        progress_.finished = true;
        progress_.ok = ok;
        progress_.cancelled = cancel_requested_.load();
        progress_.error = error;
        progress_.elapsed_seconds = elapsed;
        if (ok)
            progress_.fraction = 1.0;
    }
    if (hwnd_)
        PostMessageW(hwnd_, WM_APP_JOB_DONE, 0, 0);
}

void MainWindow::on_job_done()
{
    if (worker_.joinable())
        worker_.join();
    running_ = false;
    if (hwnd_)
        KillTimer(hwnd_, kExtractProgressTimer);
    bool native_cancelled = false;
    if (extract_progress_) {
        extract_progress_->pump();
        extract_progress_->finish();
        native_cancelled = extract_progress_->cancelled();
        extract_progress_.reset();
    }

    ProgressSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        snapshot = progress_;
    }
    if (native_cancelled)
        snapshot.cancelled = true;

    if (snapshot.ok) {
        std::wstring text;
        if (job_mode_ == JobMode::Compress) {
            std::uint64_t out_size = 0;
            std::error_code ec;
            out_size = static_cast<std::uint64_t>(
                std::filesystem::file_size(job_archive_path_, ec));
            const std::uint64_t in_bytes =
                snapshot.total_bytes > 0 ? snapshot.total_bytes
                                         : job_input_bytes_;
            text = L"Done in " + format_duration(snapshot.elapsed_seconds) +
                   L" — " + format_size(in_bytes) + L" → " +
                   format_size(out_size);
            if (in_bytes > 0 && out_size > 0) {
                wchar_t ratio[32];
                swprintf(ratio, sizeof(ratio) / sizeof(ratio[0]), L" (%.1f%%)",
                         100.0 * static_cast<double>(out_size) /
                             static_cast<double>(in_bytes));
                text += ratio;
            }
        } else if (job_mode_ == JobMode::Test) {
            text = L"Archive OK — tested in " +
                   format_duration(snapshot.elapsed_seconds) + L" · " +
                   base_name(job_archive_path_);
        } else {
            text = L"Extracted in " +
                   format_duration(snapshot.elapsed_seconds) + L" to " +
                   (job_dest_dir_.empty() ? extract_dest_for(job_archive_path_)
                                          : job_dest_dir_);
        }
        set_status(text, false);
    } else if (snapshot.cancelled) {
        set_status(L"Cancelled.", false);
    } else {
        set_status(snapshot.error.empty()
                       ? L"The job failed. See the output for details."
                       : snapshot.error,
                   true);
    }

    const bool should_close = close_requested_;
    job_mode_ = JobMode::None;
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (should_close && hwnd_)
        DestroyWindow(hwnd_);
}

// ---- Text fitting -----------------------------------------------------------

std::wstring MainWindow::fit_text(const std::wstring& text, int max_width_px,
                                  const UiFont& font)
{
    if (max_width_px <= 0)
        return {};
    if (canvas_.text_size(font, text).cx <= max_width_px)
        return text;
    const std::wstring ellipsis = L"…";
    const int ellipsis_w = canvas_.text_size(font, ellipsis).cx;
    size_t count = text.size();
    while (count > 0) {
        --count;
        const std::wstring candidate = text.substr(0, count) + ellipsis;
        if (canvas_.text_size(font, candidate).cx <= max_width_px)
            return candidate;
    }
    return ellipsis_w <= max_width_px ? ellipsis : std::wstring{};
}

// ---- Window procedure -------------------------------------------------------

LRESULT CALLBACK MainWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    MainWindow* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<MainWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        // hwnd_ is only assigned once CreateWindowExW returns, but
        // handle_message (and its DefWindowProcW default) needs a valid
        // HWND already during WM_NCCREATE/WM_CREATE; passing nullptr
        // there makes DefWindowProcW fail and aborts window creation.
        if (!self->hwnd_)
            self->hwnd_ = hwnd;
        return self->handle_message(message, wparam, lparam);
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT MainWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_NCCREATE:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case WM_NCCALCSIZE:
        // Custom Win11 frame: the client spans the whole window rect (borderless
        // content with WS_THICKFRAME resize/snap behavior); maximized windows are
        // inset by the invisible frame thickness so content fills the work area.
        if (wparam == TRUE) {
            if (hwnd_ && IsZoomed(hwnd_)) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
                int fx = 0, fy = 0;
                frame_insets_for_dpi(monitor_dpi_ > 0 ? monitor_dpi_ : 96, fx, fy);
                params->rgrc[0].left += fx;
                params->rgrc[0].right -= fx;
                params->rgrc[0].top += fy;
                params->rgrc[0].bottom -= fy;
            }
            return 0;
        }
        break;
    case WM_NCPAINT:
        return 0;
    case WM_NCACTIVATE:
        window_active_ = wparam != FALSE;
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return TRUE;
    case WM_ACTIVATE:
        window_active_ = LOWORD(wparam) != WA_INACTIVE;
        if (hwnd_)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_NCHITTEST: {
        if (!hwnd_)
            break;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        POINT cp = pt;
        ScreenToClient(hwnd_, &cp);
        const Layout lay = layout();
        // Caption buttons own their full 46x32 rect flush to the top/right
        // edges, including the topmost border pixels (no resize hit stealing).
        if (pt_in(lay.caption_min, cp) || pt_in(lay.caption_max, cp) ||
            pt_in(lay.caption_close, cp))
            return HTCLIENT;
        if (!IsZoomed(hwnd_)) {
            const int border = std::max(4, MulDiv(6, monitor_dpi_ > 0 ? monitor_dpi_ : dpi_, 96));
            LRESULT hit = HTCLIENT;
            if (point_in_client_border(hwnd_, cp.x, cp.y, border, hit))
                return hit;
        }
        if (cp.y >= 0 && cp.y < S(kTitleStripH, dpi_))
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_THEMECHANGED:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        apply_theme_mode(true);
        return 0;
    case WM_PAINT:
        paint();
        return 0;
    case WM_PRINTCLIENT:
        // PrintWindow/PW_RENDERFULLCONTENT support: render the client
        // area into the caller's DC even when occluded (QA captures).
        paint(reinterpret_cast<HDC>(wparam));
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE: {
        // Resizable: layout()/paint() recompute from the client rect;
        // repaint synchronously when visible (Light resize rule).
        const bool was_maximized = window_placement_.maximized;
        if (!adjusting_window_)
            update_window_placement();
        if (wparam == SIZE_MAXIMIZED ||
            (wparam == SIZE_RESTORED && was_maximized && !window_placement_.maximized))
            save_config();
        InvalidateRect(hwnd_, nullptr, FALSE);
        if (IsWindowVisible(hwnd_))
            UpdateWindow(hwnd_);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        update_window_placement();
        save_config();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        const UINT dpi = dpi_ > 0 ? static_cast<UINT>(dpi_) : 96;
        info->ptMinTrackSize.x = MulDiv(940, dpi, 96);
        info->ptMinTrackSize.y = MulDiv(600, dpi, 96);
        HMONITOR mon = hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            info->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            info->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            info->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            info->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
            info->ptMaxTrackSize.x = info->ptMaxSize.x;
            info->ptMaxTrackSize.y = info->ptMaxSize.y;
        }
        return 0;
    }
    case WM_APP_PROGRESS:
        if (extract_progress_)
            extract_progress_->pump();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_TIMER:
        if (wparam == kExtractProgressTimer) {
            if (extract_progress_)
                extract_progress_->pump();
            return 0;
        }
        break;
    case WM_APP_JOB_DONE:
        on_job_done();
        return 0;
    case WM_SETTINGCHANGE:
        if (lparam &&
            lstrcmpiW(reinterpret_cast<const wchar_t*>(lparam), L"WorkArea") == 0) {
            sync_ui_scale(nullptr, false);
            return 0;
        }
        if (wparam == SPI_SETCLIENTAREAANIMATION || lparam == 0 ||
            (lparam && (wcsstr(reinterpret_cast<const wchar_t*>(lparam), L"ImmersiveColorSet") ||
                        wcsstr(reinterpret_cast<const wchar_t*>(lparam), L"Desktop"))))
            apply_theme_mode(true);
        return 0;
    case WM_DISPLAYCHANGE:
        sync_ui_scale(nullptr, true);
        return 0;
    case WM_MOVE:
        if (!adjusting_window_) {
            update_window_placement();
            if (last_monitor_) {
                const HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
                if (monitor && monitor != last_monitor_)
                    sync_ui_scale(nullptr, false);
            }
        }
        return 0;
    case WM_SETFOCUS:
        has_focus_ = true;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_KILLFOCUS:
        has_focus_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_MOUSELEAVE:
        hover_pt_ = POINT{-1, -1};
        hover_row_ = -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_CAPTURECHANGED:
        drag_armed_ = false;
        drag_select_active_ = false;
        splitter_drag_ = false;
        col_drag_index_ = -1;
        col_drag_next_ = -1;
        col_header_drag_id_ = -1;
        col_header_dragging_ = false;
        col_header_insert_x_ = -1;
        if (caption_pressed_ >= 0) {
            caption_pressed_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_DPICHANGED: {
        const int nd = HIWORD(wparam);
        if (nd > 0)
            monitor_dpi_ = nd;
        sync_ui_scale(reinterpret_cast<const RECT*>(lparam), false);
        return 0;
    }
    case WM_SETCURSOR: {
        if (col_header_dragging_) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (splitter_drag_ || (hover_pt_.x >= 0 && splitter_at(hover_pt_)) ||
            col_drag_index_ >= 0 || hover_col_divider_ >= 0) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
        }
        break;
    }
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        // Pane splitter drag: live relayout from the shared layout() rects.
        if (hscroll_drag_ && (wparam & MK_LBUTTON)) {
            set_hscroll_from_x(pt.x, layout());
            return 0;
        }
        if ((splitter_drag_ || col_drag_index_ >= 0) && (wparam & MK_LBUTTON)) {
            const int dpi = dpi_ > 0 ? dpi_ : 96;
            const int x_log = MulDiv(pt.x, 96, dpi);
            hover_pt_ = pt;
            if (splitter_drag_) {
                RECT client{};
                if (hwnd_)
                    GetClientRect(hwnd_, &client);
                const int cw_px = client.right - client.left;
                const int w_log = cw_px > 0 ? MulDiv(cw_px, 96, dpi) : kLogicalWidth;
                const int max_left = w_log - 24 - 12 - 260;
                const int want = splitter_start_left_ + (x_log - splitter_start_x_);
                split_left_ = max_left < 360 ? std::max(200, max_left)
                                              : std::clamp(want, 360, max_left);
            } else {
                // Drag changes ONLY this column's stored width (min..max
                // clamp); columns to the right shift, none are resized.
                const int c = col_drag_index_;
                const int dx = x_log - col_drag_start_x_;
                col_width_[c] = std::clamp(col_drag_start_w_ + dx, kColumnMinW[c],
                                           kColumnMaxW);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        hover_splitter_ = splitter_at(pt);
        hover_col_divider_ = header_divider_at(pt);
        // Header drag-to-reorder: past ~4px the dragged pill + insertion bar show.
        if (col_header_drag_id_ >= 0 && (wparam & MK_LBUTTON)) {
            const int dpi = dpi_ > 0 ? dpi_ : 96;
            if (!col_header_dragging_) {
                const int dx = pt.x - col_header_drag_start_.x;
                const int dy = pt.y - col_header_drag_start_.y;
                const int th_ship = S(4, dpi);
                if (dx * dx + dy * dy >= th_ship * th_ship)
                    col_header_dragging_ = true;
            }
            if (col_header_dragging_) {
                const Layout lay = layout();
                const int x_log = MulDiv(pt.x, 96, dpi);
                col_header_insert_x_ = -1;
                int last_r = -1;
                bool passed_last_mid = true;
                for (int i = 0; i < kColCount; ++i) {
                    const int c = col_order_[i];
                    if (!lay.col_vis[c] || c == col_header_drag_id_)
                        continue;
                    last_r = lay.col_r[c];
                    const int mid = (lay.col_l[c] + lay.col_r[c]) / 2;
                    if (x_log < mid) {
                        col_header_insert_x_ = lay.col_l[c];
                        passed_last_mid = false;
                        break;
                    }
                }
                if (passed_last_mid && last_r >= 0)
                    col_header_insert_x_ = last_r;
                hover_pt_ = pt;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            return 0;
        }
        // Rubber-band selection drag: the selection follows the drag
        // row-by-row (every intersected row between anchor and cursor);
        // with Ctrl held at drag start the prior selection is kept as base.
        if (drag_select_active_ && !running_ && (wparam & MK_LBUTTON)) {
            const int cur = nearest_row_at(pt);
            if (cur >= 0 && drag_select_anchor_ >= 0) {
                const int lo = std::min(drag_select_anchor_, cur);
                const int hi = std::max(drag_select_anchor_, cur);
                if (browse_mode()) {
                    browse_selected_.assign(browse_entries_.size(), 0);
                    if (drag_select_add_) {
                        for (size_t i = 0; i < browse_selected_.size() &&
                                          i < drag_select_before_.size();
                             ++i)
                            browse_selected_[i] = drag_select_before_[i];
                    }
                    for (int v = lo; v <= hi; ++v)
                        for (int e : browse_entries_for_row(v))
                            if (e >= 0 &&
                                e < static_cast<int>(browse_selected_.size()))
                                browse_selected_[e] = 1;
                    browse_anchor_ = cur;
                } else {
                    folder_selected_flags_.assign(folder_rows_.size(), 0);
                    if (drag_select_add_) {
                        for (size_t i = 0; i < folder_selected_flags_.size() &&
                                          i < drag_select_before_.size();
                             ++i)
                            folder_selected_flags_[i] = drag_select_before_[i];
                    }
                    for (int v = lo; v <= hi; ++v)
                        folder_selected_flags_[v] = 1;
                    folder_selected_ = cur;
                }
                hover_row_ = cur;
                hover_pt_ = pt;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        // Drag-out threshold (~6 logical px from the press point): past it,
        // the selected browse entries are extracted and offered to Explorer.
        if (drag_armed_ && !running_ && browse_mode() && (wparam & MK_LBUTTON)) {
            const int dx = pt.x - drag_start_pt_.x;
            const int dy = pt.y - drag_start_pt_.y;
            const int threshold = S(6, dpi_);
            if (dx * dx + dy * dy >= threshold * threshold) {
                hover_pt_ = pt;
                start_drag_out();
                return 0;
            }
        }
        {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            TrackMouseEvent(&tme);
        }
        const int row = (!running_ && pt_in(layout().rows_area, pt)) ? row_at(pt) : -1;
        if (pt.x != hover_pt_.x || pt.y != hover_pt_.y || row != hover_row_) {
            hover_pt_ = pt;
            hover_row_ = row;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        if (GET_KEYSTATE_WPARAM(wparam) & MK_SHIFT) {
            const Layout lay = layout();
            hscroll_offset_ =
                std::clamp(hscroll_offset_ - (delta / 120) * 32, 0, lay.hscroll_max);
        } else {
            const int max_offset =
                std::max(0, active_count() - visible_row_count());
            // Wheel up scrolls toward the top; wheel down toward the end.
            active_scroll() = std::clamp(active_scroll() - delta / 120, 0, max_offset);
        }
        hover_row_ = (!running_ && hover_pt_.x >= 0 && pt_in(layout().rows_area, hover_pt_))
                         ? row_at(hover_pt_)
                         : -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEHWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        const Layout lay = layout();
        hscroll_offset_ =
            std::clamp(hscroll_offset_ + (delta / 120) * 32, 0, lay.hscroll_max);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        if (hscroll_drag_) {
            hscroll_drag_ = false;
            if (GetCapture() == hwnd_)
                ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (col_header_drag_id_ >= 0) {
            POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            const int id = col_header_drag_id_;
            const bool was_dragging = col_header_dragging_;
            col_header_drag_id_ = -1;
            col_header_dragging_ = false;
            col_header_insert_x_ = -1;
            if (GetCapture() == hwnd_)
                ReleaseCapture();
            const Layout lay = layout();
            if (was_dragging) {
                const int dpi = dpi_ > 0 ? dpi_ : 96;
                const int x_log = MulDiv(pt.x, 96, dpi);
                int others[kColCount];
                int on = 0;
                for (int i = 0; i < kColCount; ++i) {
                    const int c = col_order_[i];
                    if (c != id && lay.col_vis[c])
                        others[on++] = c;
                }
                int k = 0;
                while (k < on && (lay.col_l[others[k]] + lay.col_r[others[k]]) / 2 <= x_log)
                    ++k;
                int full[kColCount];
                int fn = 0;
                for (int i = 0; i < kColCount; ++i)
                    if (col_order_[i] != id)
                        full[fn++] = col_order_[i];
                int at = fn;
                if (k < on) {
                    at = 0;
                    while (at < fn && full[at] != others[k])
                        ++at;
                } else if (on > 0) {
                    at = 0;
                    while (at < fn && full[at] != others[on - 1])
                        ++at;
                    ++at;
                }
                for (int i = fn; i > at; --i)
                    full[i] = full[i - 1];
                full[at] = id;
                for (int i = 0; i < kColCount; ++i)
                    col_order_[i] = full[i];
                save_config();
            } else if (!browse_mode() && pt_in(lay.col_header, pt)) {
                const int dpi = dpi_ > 0 ? dpi_ : 96;
                const int x_log = MulDiv(pt.x, 96, dpi);
                if (x_log >= lay.col_l[id] && x_log < lay.col_r[id]) {
                    SortKey key = sort_key_;
                    bool sortable = true;
                    switch (id) {
                    case 0: key = SortKey::Name; break;
                    case 1: key = SortKey::Size; break;
                    case 3: key = SortKey::Type; break;
                    case 4: key = SortKey::Date; break;
                    default: sortable = false; break;
                    }
                    if (sortable) {
                        if (sort_key_ == key)
                            sort_ascending_ = !sort_ascending_;
                        else {
                            sort_key_ = key;
                            sort_ascending_ = true;
                        }
                        refresh_folder_view();
                    }
                }
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (splitter_drag_ || col_drag_index_ >= 0) {
            splitter_drag_ = false;
            col_drag_index_ = -1;
            col_drag_next_ = -1;
            save_config();
            if (GetCapture() == hwnd_)
                ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        drag_armed_ = false;
        drag_select_active_ = false;
        if (caption_pressed_ >= 0) {
            POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            const Layout lay = layout();
            const int kind = caption_pressed_;
            caption_pressed_ = -1;
            if (GetCapture() == hwnd_)
                ReleaseCapture();
            if (kind == 0 && pt_in(lay.caption_min, pt))
                ShowWindow(hwnd_, SW_MINIMIZE);
            else if (kind == 1 && pt_in(lay.caption_max, pt))
                ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
            else if (kind == 2 && pt_in(lay.caption_close, pt))
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        // Row press set mouse capture for drag-select/drag-out; release it
        // when the button comes up so the next double-click/navigation does
        // not inherit a stale capture or rubber-band state.
        if (hwnd_ && GetCapture() == hwnd_)
            ReleaseCapture();
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const Layout lay = layout();
        if (!running_ && lay.hscroll_max > 0 && pt_in(lay.scrollbar_h, pt)) {
            hscroll_drag_ = true;
            set_hscroll_from_x(pt.x, lay);
            SetCapture(hwnd_);
            return 0;
        }
        // Pane splitter / column divider drags start here (shared rects).
        if (!running_ && splitter_at(pt)) {
            const int dpi = dpi_ > 0 ? dpi_ : 96;
            splitter_drag_ = true;
            splitter_start_x_ = MulDiv(pt.x, 96, dpi);
            splitter_start_left_ = MulDiv(lay.list_card.right - lay.list_card.left, 96, dpi);
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (!running_) {
            const int dc = header_divider_at(pt);
            if (dc >= 0) {
                const int dpi = dpi_ > 0 ? dpi_ : 96;
                col_drag_index_ = dc;
                col_drag_next_ = -1;
                col_drag_start_x_ = MulDiv(pt.x, 96, dpi);
                col_drag_start_w_ = std::clamp(col_width_[dc], kColumnMinW[dc], kColumnMaxW);
                col_drag_disp_left_ = lay.col_r[dc] - lay.col_l[dc];
                col_drag_next_start_w_ = 0;
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        // Header label press: potential drag-to-reorder (threshold in
        // WM_MOUSEMOVE); release without drag = click-to-sort.
        if (!running_ && pt_in(lay.col_header, pt)) {
            const int dpi = dpi_ > 0 ? dpi_ : 96;
            const int x_log = MulDiv(pt.x, 96, dpi);
            for (int i = 0; i < kColCount; ++i) {
                const int c = col_order_[i];
                if (lay.col_vis[c] && x_log >= lay.col_l[c] && x_log < lay.col_r[c]) {
                    col_header_drag_id_ = c;
                    col_header_dragging_ = false;
                    col_header_drag_start_ = pt;
                    col_header_insert_x_ = -1;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }
        // Custom Win11 caption buttons: press+release activates on the same button.
        {
            int kind = -1;
            if (pt_in(lay.caption_min, pt))
                kind = 0;
            else if (pt_in(lay.caption_max, pt))
                kind = 1;
            else if (pt_in(lay.caption_close, pt))
                kind = 2;
            if (kind >= 0) {
                caption_pressed_ = kind;
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        if (path_edit_active_ && !pt_in(lay.path_bar, pt))
            path_edit_active_ = false;
        if (pt_in(lay.btn_more, pt)) {
            if (!running_)
                show_overflow_menu(POINT{lay.btn_more.left, lay.btn_more.bottom});
            return 0;
        }
        if (running_) {
            if (pt_in(lay.btn_cancel, pt)) {
                cancel_requested_ = true;
                set_status(L"Cancelling…", false);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (browse_mode()) {
            if (pt_in(lay.btn_add_files, pt)) {  // Close archive
                close_browse();
                return 0;
            }
            if (pt_in(lay.btn_extract, pt)) {  // Extract all
                start_extract_all_browse();
                return 0;
            }
            if (pt_in(lay.btn_extract_to, pt)) {  // Extract to folder…
                start_extract_to_folder();
                return 0;
            }
            if (pt_in(lay.btn_extract_selected, pt)) {  // Extract selected
                start_extract_selected_browse();
                return 0;
            }
            if (pt_in(lay.btn_test, pt)) {
                start_test();
                return 0;
            }
        }
        if (pt_in(lay.btn_add_files, pt)) {
            pick_and_add_files();
            return 0;
        }
        if (!browse_mode() && lay.btn_add_folder.right > lay.btn_add_folder.left &&
            pt_in(lay.btn_add_folder, pt)) {
            const std::wstring dir = pick_folder(hwnd_, L"Add folder");
            if (!dir.empty())
                add_paths({dir});
            return 0;
        }
        if (pt_in(lay.btn_extract, pt)) {
            const std::wstring archive = selected_archive_path();
            if (archive.empty())
                set_status(L"Add an archive (.lcp / .zip) to extract.", true);
            else
                start_extract(archive);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (pt_in(lay.btn_test, pt)) {
            start_test();
            return 0;
        }
        if (pt_in(lay.btn_clear, pt)) {
            clear_items();
            return 0;
        }
        for (int i = 0; i < 5; ++i) {
            if (!browse_mode() && pt_in(lay.profile_btn[i], pt)) {
                profile_index_ = i;
                save_config();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        if (!browse_mode() && pt_in(lay.btn_fmt_lcp, pt)) {
            use_zip_ = false;
            format_ext_ = L".lcp";
            save_config();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (!browse_mode() && pt_in(lay.btn_fmt_zip, pt)) {
            use_zip_ = true;
            format_ext_ = L".zip";
            save_config();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (pt_in(lay.btn_compress, pt)) {
            // Staged items win; with nothing staged the selection feeds
            // staging first (Compress acts on the selection as fallback).
            if (items_.empty())
                stage_folder_selection();
            if (show_compress_dialog())
                start_compress();
            return 0;
        }
        if (browse_mode() && !browse_prefix_.empty() && pt_in(lay.btn_up, pt)) {
            browse_go_up();
            return 0;
        }
        if (!browse_mode() && lay.btn_up.right > lay.btn_up.left &&
            pt_in(lay.btn_up, pt)) {
            folder_go_up();
            return 0;
        }
        if (!browse_mode() && pt_in(lay.path_bar, pt)) {
            for (const PathSegment& seg : path_segments()) {
                if (pt_in(seg.rect, pt)) {
                    path_edit_active_ = false;
                    navigate_folder(seg.target);
                    return 0;
                }
            }
            // Explorer-style editable address: click empty field space to edit.
            path_edit_active_ = true;
            path_edit_text_ = current_dir_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        const int row = row_at(pt);
        if (browse_mode()) {
            if (row >= 0 && row < static_cast<int>(browse_view_entries_.size())) {
                // Map the view row to entry indexes (folder = contents).
                auto entries_for_row = [&](int r) {
                    std::vector<int> out;
                    const int ei = browse_view_entries_[r];
                    if (ei >= 0) {
                        out.push_back(ei);
                        return out;
                    }
                    const std::wstring pre =
                        browse_prefix_ + browse_view_names_[r] + L"/";
                    for (int i = 0; i < static_cast<int>(browse_entries_.size()); ++i) {
                        if (normalized_entry_name(browse_entries_[i].name)
                                .rfind(pre, 0) == 0)
                            out.push_back(i);
                    }
                    return out;
                };
                const bool ctrl = (wparam & MK_CONTROL) != 0;
                const bool shift = (wparam & MK_SHIFT) != 0;
                drag_select_before_ = browse_selected_;
                if (shift && browse_anchor_ >= 0 &&
                    browse_anchor_ < static_cast<int>(browse_view_entries_.size())) {
                    if (!ctrl)
                        std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
                    const int lo = std::min(browse_anchor_, row);
                    const int hi = std::max(browse_anchor_, row);
                    for (int v = lo; v <= hi; ++v)
                        for (int e : entries_for_row(v))
                            browse_selected_[e] = 1;
                } else if (ctrl) {
                    bool any = false;
                    for (int e : entries_for_row(row))
                        any |= browse_selected_[e] != 0;
                    for (int e : entries_for_row(row))
                        browse_selected_[e] = any ? 0 : 1;
                    browse_anchor_ = row;
                } else {
                    std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
                    for (int e : entries_for_row(row))
                        browse_selected_[e] = 1;
                    browse_anchor_ = row;
                }
                // Arm drag-out only from a selected row.
                drag_armed_ = false;
                for (int e : entries_for_row(row))
                    drag_armed_ |= browse_selected_[e] != 0;
                drag_start_pt_ = pt;
                if (drag_armed_) {
                    SetCapture(hwnd_);
                } else {
                    // Pressed row is not (or no longer) selected: dragging
                    // extends the selection rubber-band style instead.
                    drag_select_active_ = true;
                    drag_select_add_ = ctrl;
                    drag_select_anchor_ = row;
                    SetCapture(hwnd_);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pt_in(lay.rows_area, pt) && active_count() > 0) {
                // Empty-area press: rubber-band start (plain press clears).
                const bool ctrl = (wparam & MK_CONTROL) != 0;
                drag_select_before_ = browse_selected_;
                drag_select_active_ = true;
                drag_select_add_ = ctrl;
                drag_select_anchor_ = nearest_row_at(pt);
                drag_start_pt_ = pt;
                browse_anchor_ = drag_select_anchor_;
                if (!ctrl)
                    std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        // Folder view, Explorer model: a row click only SELECTS (plain /
        // Ctrl-toggle / Shift-range); staging is toggled solely by clicking
        // the checkbox square itself. The x chip on a staged row unstages.
        if (row >= 0 && row < static_cast<int>(folder_rows_.size())) {
            const FolderRow& fr = folder_rows_[row];
            if (fr.kind != FolderRowKind::Up && row_is_staged(fr.path) &&
                pt_in(row_remove_rect(row - scroll_offset_), pt)) {
                remove_item(staged_index_of(fr.path));
                set_status(items_.empty()
                               ? folder_summary_text()
                               : std::to_wstring(items_.size()) + L" item(s) ready.",
                           false);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (fr.kind != FolderRowKind::Up &&
                pt_in(row_checkbox_rect(row), pt)) {
                toggle_staged_row(row);  // staging only; selection untouched
                return 0;
            }
            const bool ctrl = (wparam & MK_CONTROL) != 0;
            const bool shift = (wparam & MK_SHIFT) != 0;
            drag_select_before_ = folder_selected_flags_;
            if (shift && folder_anchor_ >= 0 &&
                folder_anchor_ < static_cast<int>(folder_rows_.size())) {
                folder_select_range(folder_anchor_, row, !ctrl);
            } else if (ctrl) {
                if (folder_selected_flags_.size() != folder_rows_.size())
                    folder_selected_flags_.assign(folder_rows_.size(), 0);
                folder_selected_flags_[row] = folder_selected_flags_[row] ? 0 : 1;
                folder_selected_ = row;
                folder_anchor_ = row;
            } else {
                folder_select_only(row);
            }
            // Arm rubber-band selection: dragging across rows extends it.
            drag_select_active_ = true;
            drag_select_add_ = ctrl;
            drag_select_anchor_ = row;
            drag_start_pt_ = pt;
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        // Press on empty rows area: rubber-band selection start (a plain
        // click there also clears the selection, as in Explorer).
        if (pt_in(lay.rows_area, pt) && active_count() > 0) {
            const bool ctrl = (wparam & MK_CONTROL) != 0;
            drag_select_before_ = folder_selected_flags_;
            drag_select_active_ = true;
            drag_select_add_ = ctrl;
            drag_select_anchor_ = nearest_row_at(pt);
            drag_start_pt_ = pt;
            if (!ctrl) {
                folder_selected_flags_.assign(folder_rows_.size(), 0);
                folder_selected_ = -1;
                folder_anchor_ = drag_select_anchor_;
            }
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (!running_ && splitter_at(pt)) {
            splitter_drag_ = false;
            col_drag_index_ = -1;
            split_left_ = 0;
            save_config();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (!running_) {
            const int dc = header_divider_at(pt);
            if (dc >= 0) {
                splitter_drag_ = false;
                col_drag_index_ = -1;
                auto_fit_column(dc);
                return 0;
            }
        }
        const int row = row_at(pt);
        if (!running_ && browse_mode() && row >= 0 &&
            row < static_cast<int>(browse_view_entries_.size())) {
            // Folder descends; a file is viewed (temp extract + open).
            browse_activate_row(row);
        } else if (!running_ && !browse_mode() && row >= 0 &&
                   row < static_cast<int>(folder_rows_.size())) {
            // Folder enters, archive opens inside, regular file OPENS with
            // its associated app. Double-click never stages anything, and
            // a double-click landing on the checkbox square / remove chip
            // activates nothing (those squares have their own semantics).
            const FolderRow& fr = folder_rows_[row];
            const bool on_square =
                (fr.kind != FolderRowKind::Up &&
                 pt_in(row_checkbox_rect(row), pt)) ||
                (fr.kind != FolderRowKind::Up && row_is_staged(fr.path) &&
                 pt_in(row_remove_rect(row - scroll_offset_), pt));
            if (!on_square)
                folder_activate_row(row);
        }
        return 0;
    }
    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wparam);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
        std::vector<std::wstring> paths;
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            wchar_t buffer[MAX_PATH] = {};
            if (DragQueryFileW(drop, i, buffer, MAX_PATH))
                paths.emplace_back(buffer);
        }
        DragFinish(drop);
        if (running_)
            return 0;
        if (browse_mode()) {
            // Dropping files while browsing does not modify the archive:
            // close it and add the files to the pending compress list.
            close_browse();
            add_paths(paths);
            set_status(L"Archive closed — dropped files added to compress list.", false);
        } else {
            add_paths(paths);
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (!running_ && pt_in(layout().col_header, pt)) {
            show_header_menu(pt);
            return 0;
        }
        if (!running_) {
            const int row = row_at(pt);
            if (browse_mode() && row >= 0 &&
                row < static_cast<int>(browse_view_entries_.size())) {
                // Right-click: a row outside the selection becomes the only
                // selected row; a row inside it keeps the multi-selection.
                bool already = false;
                for (int e : browse_entries_for_row(row))
                    already |= e >= 0 &&
                               e < static_cast<int>(browse_selected_.size()) &&
                               browse_selected_[e] != 0;
                if (!already)
                    browse_select_only(row);
            } else if (!browse_mode() && row >= 0 &&
                       row < static_cast<int>(folder_rows_.size())) {
                if (!folder_row_selected(row))
                    folder_select_only(row);
                else
                    folder_selected_ = row;  // focus follows; selection kept
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            show_context_menu(pt);
        }
        return 0;
    }
    case WM_CHAR: {
        if (path_edit_active_ && !browse_mode()) {
            const wchar_t ch = static_cast<wchar_t>(wparam);
            if (ch >= 32 && ch != 127) {
                path_edit_text_.push_back(ch);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        break;
    }
    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (path_edit_active_ && !browse_mode()) {
            switch (wparam) {
            case VK_RETURN: {
                const std::wstring target = path_edit_text_;
                path_edit_active_ = false;
                navigate_folder(target);
                InvalidateRect(hwnd_, nullptr, FALSE);
                break;
            }
            case VK_ESCAPE:
                path_edit_active_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
                break;
            case VK_BACK:
                if (!path_edit_text_.empty()) {
                    path_edit_text_.pop_back();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                break;
            default:
                break;
            }
            return 0;
        }
        if (wparam == VK_ESCAPE) {
            if (!running_ && browse_mode())
                close_browse();
            return 0;
        }
        if (wparam == VK_BACK) {
            if (!running_) {
                if (browse_mode())
                    browse_go_up();
                else
                    folder_go_up();
            }
            return 0;
        }
        if (wparam == VK_UP || wparam == VK_DOWN) {
            if (!running_ && active_count() > 0) {
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const int dir = wparam == VK_UP ? -1 : 1;
                auto ensure_visible = [&](int row) {
                    const int vis = visible_row_count();
                    if (vis <= 0)
                        return;
                    if (row < active_scroll())
                        active_scroll() = row;
                    else if (row >= active_scroll() + vis)
                        active_scroll() = row - vis + 1;
                };
                if (browse_mode()) {
                    int focus = browse_anchor_;
                    if (focus < 0 || focus >= active_count())
                        focus = 0;
                    const int nf = std::clamp(focus + dir, 0, active_count() - 1);
                    if (ctrl) {
                        browse_anchor_ = nf;  // move focus only
                    } else if (shift) {
                        if (!browse_selected_.empty() &&
                            std::all_of(browse_selected_.begin(),
                                        browse_selected_.end(),
                                        [](char f) { return f == 0; }))
                            browse_select_only(focus);
                        const int anchor = browse_anchor_;
                        std::fill(browse_selected_.begin(), browse_selected_.end(), 0);
                        for (int v = std::min(anchor, nf);
                             v <= std::max(anchor, nf); ++v)
                            for (int e : browse_entries_for_row(v))
                                browse_selected_[e] = 1;
                        browse_anchor_ = nf;
                    } else {
                        browse_select_only(nf);
                    }
                    ensure_visible(nf);
                } else {
                    int focus = folder_selected_;
                    if (focus < 0 || focus >= active_count())
                        focus = 0;
                    const int nf = std::clamp(focus + dir, 0, active_count() - 1);
                    if (ctrl) {
                        folder_selected_ = nf;  // move focus only
                    } else if (shift) {
                        if (!folder_has_selection())
                            folder_select_only(focus);
                        const int anchor = folder_anchor_ >= 0 ? folder_anchor_ : focus;
                        folder_select_range(anchor, nf, true);
                        folder_anchor_ = anchor;
                        folder_selected_ = nf;
                    } else {
                        folder_select_only(nf);
                    }
                    ensure_visible(nf);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (wparam == VK_SPACE) {
            if (!running_) {
                if (browse_mode()) {
                    // No staging in browse: Space toggles row selection.
                    const int focus = browse_anchor_;
                    if (focus >= 0 && focus < active_count()) {
                        bool any = false;
                        for (int e : browse_entries_for_row(focus))
                            any |= browse_selected_[e] != 0;
                        for (int e : browse_entries_for_row(focus))
                            browse_selected_[e] = any ? 0 : 1;
                    }
                } else {
                    // Explorer checkbox-mode convention: Space toggles
                    // staging on the focus row (selection unchanged).
                    const int focus = folder_selected_ >= 0 ? folder_selected_
                                                            : folder_target_row();
                    if (focus >= 0)
                        toggle_staged_row(focus);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (wparam == VK_RETURN) {
            if (!running_) {
                if (browse_mode()) {
                    const int focus = browse_anchor_;
                    if (focus >= 0)
                        browse_activate_row(focus);
                } else {
                    const int focus = folder_selected_ >= 0 ? folder_selected_
                                                            : folder_target_row();
                    if (focus >= 0)
                        folder_activate_row(focus);
                }
            }
            return 0;
        }
        if (wparam == VK_DELETE) {
            ctx_delete_selection();
            return 0;
        }
        if (ctrl && wparam == 'A') {
            ctx_select_all();
            return 0;
        }
        if (ctrl && wparam == 'C') {
            ctx_copy_files();
            return 0;
        }
        break;
    }
    case WM_SYSKEYDOWN: {
        if (wparam == VK_BACK) {
            if (!running_) {
                if (browse_mode())
                    browse_go_up();
                else
                    folder_go_up();
            }
            return 0;
        }
        if (wparam == 'A') {
            ctx_add_to_archive();
            return 0;
        }
        if (wparam == 'V') {
            ctx_view_file();
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (running_) {
            cancel_requested_ = true;
            close_requested_ = true;
            set_status(L"Cancelling…", false);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case WM_DESTROY:
        update_window_placement();
        save_config();
        cancel_requested_ = true;
        if (worker_.joinable())
            worker_.join();
        clear_icon_cache();
        canvas_.discard();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
    return DefWindowProcW(hwnd_, message, wparam, lparam);
}

// ---- Win11 popup menu (flat surface, hairline border, accent chevrons, fade+slide) ----

namespace {

const wchar_t* win11_menu_class_name()
{
    static std::wstring name = std::wstring(lc_main_window_class_name()) + L".Menu";
    return name.c_str();
}

struct MenuPopupState {
    HWND owner = nullptr;
    const Theme* theme = nullptr;
    const UiFont* label_font = nullptr;
    const UiFont* accel_font = nullptr;
    const UiFont* icon_small_font = nullptr;
    const std::vector<MenuEntry>* items = nullptr;
    std::vector<RECT> hit_rects;
    int width = 0;
    int height = 0;
    int dpi = 96;
    int hover = -1;
    int pressed = -1;
    bool child_open = false;
    bool done = false;
    UINT result = 0;
    bool animating = false;
    uint64_t anim_start = 0;
    int anim_from_y = 0;
    int anim_to_y = 0;
    bool layered = false;
    HWND hwnd = nullptr;
    bool capturing = false;

    int scale(int logical) const { return MulDiv(logical, dpi, 96); }

    int item_at(POINT pt) const
    {
        if (!items)
            return -1;
        for (size_t i = 0; i < hit_rects.size() && i < items->size(); ++i) {
            const RECT& r = hit_rects[i];
            if (r.right <= r.left)
                continue;
            if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom)
                return static_cast<int>(i);
        }
        return -1;
    }

    int first_enabled() const
    {
        if (!items)
            return -1;
        for (size_t i = 0; i < items->size(); ++i)
            if (!(*items)[i].separator && (*items)[i].enabled)
                return static_cast<int>(i);
        return -1;
    }

    int step_enabled(int from, int dir) const
    {
        if (!items || items->empty())
            return -1;
        const int n = static_cast<int>(items->size());
        int i = from < 0 ? (dir > 0 ? -1 : n) : from;
        for (int step = 0; step < n; ++step) {
            i = (i + dir + n) % n;
            if (!(*items)[i].separator && (*items)[i].enabled)
                return i;
        }
        return -1;
    }
};

void menu_layout(const std::vector<MenuEntry>& items, int dpi, const UiFont& label_font,
                 const UiFont& accel_font, int min_width, int& width, int& height,
                 std::vector<RECT>& rects)
{
    auto sc = [dpi](int v) { return MulDiv(v, dpi, 96); };
    const int row_h = sc(32);
    const int sep_h = sc(8);
    const int pad_y = sc(4);
    int max_w = sc(min_width);
    for (const MenuEntry& e : items) {
        if (e.separator)
            continue;
        int w = sc(kMenuLabelX) + text_measure(label_font, e.label).cx + sc(kMenuRightPad);
        if (!e.accel.empty())
            w += sc(20) + text_measure(accel_font, e.accel).cx;
        if (e.has_submenu())
            w += sc(28);
        max_w = std::max(max_w, w);
    }
    width = max_w;
    rects.assign(items.size(), RECT{0, 0, 0, 0});
    int y = pad_y;
    for (size_t i = 0; i < items.size(); ++i) {
        const MenuEntry& e = items[i];
        const int h = e.separator ? sep_h : row_h;
        if (!e.separator)
            rects[i] = RECT{sc(4), y, width - sc(4), y + h};
        y += h;
    }
    height = y + pad_y;
}

void menu_paint_window(HWND hwnd, MenuPopupState& st)
{
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    if (!dc)
        return;
    Canvas canvas;
    if (!canvas.begin(dc, st.width, st.height, st.theme->menu_bg, st.dpi)) {
        EndPaint(hwnd, &ps);
        return;
    }
    const Theme& th = *st.theme;
    auto sc = [&](int v) { return MulDiv(v, st.dpi, 96); };
    const int radius = sc(6);
    // Flat popup surface with 1 px hairline border.
    canvas.boxed(0, 0, st.width, st.height, radius, th.menu_bg, th.menu_border);
    const UiFont& label_font = *st.label_font;
    const UiFont& accel_font = *st.accel_font;
    const UiFont& icon_font = *st.icon_small_font;
    for (size_t i = 0; i < st.items->size(); ++i) {
        const MenuEntry& e = (*st.items)[i];
        const RECT& row = st.hit_rects[i];
        if (e.separator) {
            const int cy = (row.top + row.bottom) / 2;
            (void)cy;
            // Separators have no hit rect; recompute from the vertical rhythm.
            int sep_top = sc(4);
            for (size_t j = 0; j < i; ++j)
                sep_top += (*st.items)[j].separator ? sc(8) : sc(32);
            const int mid = sep_top + sc(4);
            canvas.fill_rect(sc(16), mid, st.width - sc(16), mid + std::max(1, sc(1)),
                             th.menu_sep);
            continue;
        }
        const bool hovered = static_cast<int>(i) == st.hover && e.enabled;
        if (hovered) {
            canvas.round_fill(row.left, row.top + sc(2), row.right, row.bottom - sc(2),
                              sc(4), th.menu_hover);
        }
        const COLORREF ink = e.enabled ? th.menu_text : th.menu_disabled;
        if (e.checked) {
            RECT check_rect{sc(kMenuGlyphX), row.top, sc(kMenuGlyphX + kMenuGlyphW),
                            row.bottom};
            canvas.text(icon_font, L"\uE73E", check_rect, DT_CENTER | DT_VCENTER,
                        th.menu_check);
        }
        int right_reserve = sc(12);
        if (!e.accel.empty())
            right_reserve = sc(16) + text_measure(accel_font, e.accel).cx + sc(16);
        else if (e.has_submenu())
            right_reserve = sc(34);
        RECT label_rect{sc(kMenuLabelX), row.top, st.width - right_reserve, row.bottom};
        canvas.text(label_font, e.label, label_rect, DT_LEFT | DT_VCENTER, ink);
        if (!e.accel.empty()) {
            RECT accel_rect{row.left, row.top, st.width - sc(16), row.bottom};
            canvas.text(accel_font, e.accel, accel_rect, DT_RIGHT | DT_VCENTER,
                        e.enabled ? th.menu_shortcut : th.menu_disabled);
        }
        if (e.has_submenu()) {
            RECT chev{st.width - sc(26), row.top, st.width - sc(8), row.bottom};
            canvas.text(icon_font, L"\uE76C", chev, DT_CENTER | DT_VCENTER,
                        th.menu_check);
        }
    }
    canvas.end(0, 0);
    EndPaint(hwnd, &ps);
}

void menu_activate_submenu(HWND hwnd, MenuPopupState& st, int index)
{
    if (!st.items || index < 0 || index >= static_cast<int>(st.items->size()))
        return;
    const MenuEntry& e = (*st.items)[index];
    if (!e.has_submenu())
        return;
    const RECT& row = st.hit_rects[index];
    POINT screen_left{0, 0};
    ClientToScreen(hwnd, &screen_left);
    POINT anchor{screen_left.x + st.width - st.scale(2), screen_left.y + row.top - st.scale(4)};
    st.child_open = true;
    const UINT child_cmd = run_win11_menu(st.owner, *st.theme, *st.label_font, *st.accel_font,
                                          *st.icon_small_font, e.submenu, anchor, 160);
    st.child_open = false;
    if (child_cmd != 0) {
        st.result = child_cmd;
        st.done = true;
    } else {
        // Submenu dismissed (Esc / click outside): close the whole menu like Win11.
        st.done = true;
        st.result = 0;
    }
    if (IsWindow(hwnd))
        DestroyWindow(hwnd);
}

LRESULT CALLBACK win11_menu_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    MenuPopupState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        st = static_cast<MenuPopupState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<MenuPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st)
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    switch (msg) {
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        menu_paint_window(hwnd, *st);
        return 0;
    case WM_TIMER: {
        if (wparam != 1 || !st->animating)
            return 0;
        const uint64_t elapsed = GetTickCount64() - st->anim_start;
        const double t = std::min(1.0, static_cast<double>(elapsed) / 150.0);
        const double ease = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
        const int alpha = std::clamp(1 + static_cast<int>(254.0 * ease + 0.5), 1, 255);
        const int y = st->anim_from_y +
                      static_cast<int>((st->anim_to_y - st->anim_from_y) * ease + 0.5);
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        SetWindowPos(hwnd, nullptr, wr.left, y, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(alpha), LWA_ALPHA);
        if (t >= 1.0) {
            KillTimer(hwnd, 1);
            st->animating = false;
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        // Mouse capture suppresses WM_SETCURSOR; keep the popup arrow pinned.
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        if (st->child_open)
            return 0;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int idx = st->item_at(pt);
        const int hover = (idx >= 0 && (*st->items)[idx].enabled) ? idx : -1;
        if (hover != st->hover) {
            st->hover = hover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        if (st->child_open)
            return 0;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int idx = st->item_at(pt);
        if (msg == WM_RBUTTONDOWN || idx < 0 || !(*st->items)[idx].enabled ||
            (*st->items)[idx].separator) {
            st->done = true;
            st->result = 0;
            DestroyWindow(hwnd);
            return 0;
        }
        st->pressed = idx;
        st->hover = idx;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        if (st->child_open)
            return 0;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int idx = st->item_at(pt);
        if (st->pressed >= 0 && idx == st->pressed && idx >= 0 &&
            (*st->items)[idx].enabled) {
            if ((*st->items)[idx].has_submenu()) {
                menu_activate_submenu(hwnd, *st, idx);
                return 0;
            }
            st->result = (*st->items)[idx].id;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        st->pressed = -1;
        return 0;
    }
    case WM_KEYDOWN:
        if (st->child_open)
            return 0;
        switch (wparam) {
        case VK_ESCAPE:
            st->done = true;
            st->result = 0;
            DestroyWindow(hwnd);
            return 0;
        case VK_UP:
        case VK_DOWN: {
            st->hover = st->step_enabled(st->hover, wparam == VK_DOWN ? 1 : -1);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case VK_RIGHT:
            if (st->hover >= 0 && st->hover < static_cast<int>(st->items->size()) &&
                (*st->items)[st->hover].has_submenu())
                menu_activate_submenu(hwnd, *st, st->hover);
            return 0;
        case VK_LEFT:
            st->done = true;
            st->result = 0;
            DestroyWindow(hwnd);
            return 0;
        case VK_RETURN:
            if (st->hover >= 0 && st->hover < static_cast<int>(st->items->size()) &&
                (*st->items)[st->hover].enabled) {
                if ((*st->items)[st->hover].has_submenu()) {
                    menu_activate_submenu(hwnd, *st, st->hover);
                } else {
                    st->result = (*st->items)[st->hover].id;
                    st->done = true;
                    DestroyWindow(hwnd);
                }
            }
            return 0;
        default:
            return 0;
        }
    case WM_CAPTURECHANGED:
        if (!st->child_open && !st->done) {
            st->done = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wparam) == WA_INACTIVE && !st->child_open && !st->done) {
            st->done = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    case WM_CLOSE:
        st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        st->done = true;
        st->hwnd = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void ensure_win11_menu_class()
{
    static bool registered = false;
    if (registered)
        return;
    WNDCLASSW wc{};
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = win11_menu_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = win11_menu_class_name();
    RegisterClassW(&wc);
    registered = true;
}

UINT run_win11_menu(HWND owner, const Theme& theme, const UiFont& label_font,
                    const UiFont& accel_font, const UiFont& icon_small_font,
                    const std::vector<MenuEntry>& items, POINT screen_pt, int min_width)
{
    if (items.empty())
        return 0;
    ensure_win11_menu_class();
    int dpi = owner ? static_cast<int>(GetDpiForWindow(owner)) : static_cast<int>(GetDpiForSystem());
    if (dpi <= 0)
        dpi = 96;
    MenuPopupState st;
    st.owner = owner;
    st.theme = &theme;
    st.label_font = &label_font;
    st.accel_font = &accel_font;
    st.icon_small_font = &icon_small_font;
    st.items = &items;
    st.dpi = dpi;
    menu_layout(items, dpi, label_font, accel_font, min_width, st.width, st.height,
                st.hit_rects);

    HMONITOR mon = MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT bounds{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (mon && GetMonitorInfoW(mon, &mi))
        bounds = mi.rcMonitor;
    int x = screen_pt.x;
    int y = screen_pt.y;
    // Tray/near-edge popups open in front of the taskbar: use full monitor
    // bounds (not work area), flip left/up anchored at the cursor on overflow,
    // then clamp safely to the monitor.
    if (x + st.width > bounds.right)
        x = screen_pt.x - st.width;
    if (y + st.height > bounds.bottom)
        y = screen_pt.y - st.height;
    if (x + st.width > bounds.right)
        x = std::max(bounds.left, bounds.right - st.width);
    if (y + st.height > bounds.bottom)
        y = std::max(bounds.top, bounds.bottom - st.height);
    if (x < bounds.left)
        x = bounds.left;
    if (y < bounds.top)
        y = bounds.top;

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, win11_menu_class_name(), L"",
                                WS_POPUP, x, y, st.width, st.height, owner, nullptr,
                                GetModuleHandleW(nullptr), &st);
    if (!hwnd)
        return 0;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    apply_window_theme(hwnd, theme);
    const bool animate = system_animations_enabled();
    if (animate) {
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        st.layered = true;
        st.anim_to_y = y;
        st.anim_from_y = y - MulDiv(4, dpi, 96);
        st.anim_start = GetTickCount64();
        st.animating = true;
        SetWindowPos(hwnd, nullptr, x, st.anim_from_y, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetLayeredWindowAttributes(hwnd, 0, 1, LWA_ALPHA);
        ShowWindow(hwnd, SW_SHOWNA);
        SetTimer(hwnd, 1, 15, nullptr);
    } else {
        ShowWindow(hwnd, SW_SHOWNA);
    }
    SetCapture(hwnd);
    SetFocus(hwnd);
    // Captured windows receive no WM_SETCURSOR: pin the arrow explicitly.
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    MSG msg{};
    while (!st.done && IsWindow(hwnd)) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) {
            if (got == 0)
                PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(hwnd)) {
        if (st.animating)
            KillTimer(hwnd, 1);
        DestroyWindow(hwnd);
    }
    return st.result;
}

void append_menu_separator(std::vector<MenuEntry>& items)
{
    MenuEntry sep;
    sep.separator = true;
    items.push_back(std::move(sep));
}

void append_menu_item(std::vector<MenuEntry>& items, UINT id, const wchar_t* label,
                      const wchar_t* accel, bool enabled, bool checked)
{
    MenuEntry e;
    e.id = id;
    e.label = label;
    e.accel = accel;
    e.enabled = enabled;
    e.checked = checked;
    items.push_back(std::move(e));
}

} // namespace

// ---- Painting ---------------------------------------------------------------
// Windows 11 Explorer-family composition: Mica title strip with caption buttons, command
// bar with ghost commands plus a solid accent primary action, address row, white/dark file
// card, compression + progress cards on the right and a slim status bar. All colours come
// from the theme tokens (no RGB literals here).

void MainWindow::paint(HDC target)
{
    PAINTSTRUCT ps{};
    HDC dc = target ? target : BeginPaint(hwnd_, &ps);
    if (!dc)
        return;

    RECT client{};
    GetClientRect(hwnd_, &client);
    int width = client.right - client.left;
    int height = client.bottom - client.top;
    // Windowless render seam (tests only): paint(target) with no HWND falls
    // back to the logical client size, mirroring layout().
    if ((width <= 0 || height <= 0) && target && !hwnd_) {
        width = S(kLogicalWidth, dpi_);
        height = S(kLogicalHeight, dpi_);
    }
    if (width <= 0 || height <= 0 || !canvas_.begin(dc, width, height, theme_.bg, dpi_)) {
        if (!target)
            EndPaint(hwnd_, &ps);
        return;
    }

    const Theme& th = theme_;
    const int dpi = dpi_ > 0 ? dpi_ : 96;
    const Layout lay = layout();
    const bool busy = running_.load();
    const int radius_card = S(kCardRadius, dpi);
    const int radius_ctrl = S(kControlRadius, dpi);
    const int radius_inner = S(4, dpi);

    auto fit_px = [&](const std::wstring& text, int max_px, const UiFont& font) {
        return fit_text(text, max_px, font);
    };
    auto rect_w = [](const RECT& r) { return std::max<int>(0, r.right - r.left); };
    auto card = [&](const RECT& r) {
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_card, th.card, th.card_border);
    };
    auto neutral_button = [&](const RECT& r, bool enabled, bool hovered) {
        const bool hover = enabled && hovered;
        const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        COLORREF fill = th.control;
        if (!enabled)
            fill = th.seg_bg;
        else if (pressed)
            fill = th.pressed;
        else if (hover)
            fill = th.cmd_hover;
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      enabled ? th.control_border : th.separator);
    };

    // ---- 1. Title strip: Mica wash + app identity + caption buttons --------
    {
        const int strip_h = S(kTitleStripH, dpi);
        paint_mica_strip(canvas_, th, 0, 0, width, strip_h, dpi);
        canvas_.fill_rect(0, strip_h - std::max(1, S(1, dpi)), width, strip_h, th.title_edge);

        const RECT ti = lay.title_icon;
        if (icon_) {
            const int isz = S(20, dpi);
            DrawIconEx(canvas_.dc(), ti.left, ti.top, icon_, isz, isz, 0, nullptr, DI_NORMAL);
            canvas_.sync_gdi();
        } else {
            canvas_.boxed(ti.left, ti.top, ti.right, ti.bottom, S(5, dpi), th.accent, th.accent);
            canvas_.text(font_icon_small_, L"\uE7B8", ti, DT_CENTER | DT_VCENTER, th.on_accent);
        }
        canvas_.text(font_section_, L"LightCompressor", lay.title_text, DT_LEFT | DT_VCENTER,
                     window_active_ ? th.title_text_active : th.title_text_inactive);

        const bool maximized = hwnd_ && IsZoomed(hwnd_);
        paint_caption_button(canvas_, th, lay.caption_min, 0,
                             pt_in(lay.caption_min, hover_pt_), caption_pressed_ == 0,
                             maximized, dpi);
        paint_caption_button(canvas_, th, lay.caption_max, 1,
                             pt_in(lay.caption_max, hover_pt_), caption_pressed_ == 1,
                             maximized, dpi);
        paint_caption_button(canvas_, th, lay.caption_close, 2,
                             pt_in(lay.caption_close, hover_pt_), caption_pressed_ == 2,
                             maximized, dpi);
    }

    // ---- 2. Nav row: Up button + white rounded address field ----------------
    {
        const int nav_top = S(kTitleStripH, dpi);
        const int nav_bottom = S(kTitleStripH + kCommandBarH, dpi);
        canvas_.fill_rect(0, nav_top, width, nav_bottom, th.chrome);
        canvas_.fill_rect(0, nav_bottom - std::max(1, S(1, dpi)), width, nav_bottom,
                          th.cmd_divider);

        if (lay.btn_up.right > lay.btn_up.left) {
            const bool up_hover = !busy && pt_in(lay.btn_up, hover_pt_);
            if (up_hover)
                canvas_.round_fill(lay.btn_up.left, lay.btn_up.top, lay.btn_up.right,
                                   lay.btn_up.bottom, radius_ctrl, th.cmd_hover);
            canvas_.text(font_icon_, L"\uE74A", lay.btn_up, DT_CENTER | DT_VCENTER,
                         busy ? th.cmd_disabled_icon : th.cmd_icon);
        }

        const int pb_l = MulDiv(lay.path_bar.left, 96, dpi);
        const int pb_t = MulDiv(lay.path_bar.top, 96, dpi);
        const int pb_r = MulDiv(lay.path_bar.right, 96, dpi);
        const int pb_b = MulDiv(lay.path_bar.bottom, 96, dpi);
        const RECT field = lay.path_bar;
        const bool editing = path_edit_active_ && !browse_mode();
        // Explorer-style rounded white/near-white field with a hairline border.
        canvas_.boxed(field.left, field.top, field.right, field.bottom, S(6, dpi),
                      editing ? th.field_focus_fill : th.field_fill,
                      editing ? th.control_focus_border : th.control_border);
        const RECT icon_rect = logical_rect(dpi, pb_l + 10, pb_t, pb_l + 26, pb_b);
        canvas_.text(font_icon_, browse_mode() ? L"\uE7B8" : L"\uE8B7", icon_rect,
                     DT_CENTER | DT_VCENTER, th.cmd_icon);

        if (editing) {
            const RECT text_rect = logical_rect(dpi, pb_l + 36, pb_t, pb_r - 10, pb_b);
            const int avail = rect_w(text_rect);
            std::wstring shown = path_edit_text_;
            while (!shown.empty() &&
                   canvas_.text_size(font_label_, shown).cx > std::max(0, avail - S(6, dpi)))
                shown.erase(shown.begin());
            canvas_.text(font_label_, shown, text_rect, DT_LEFT | DT_VCENTER, th.text);
            const int tw = canvas_.text_size(font_label_, shown).cx;
            const int caret_x =
                std::min<int>(text_rect.right - S(2, dpi), text_rect.left + tw + S(1, dpi));
            canvas_.fill_rect(caret_x, field.top + S(8, dpi), caret_x + std::max(1, S(1, dpi)),
                              field.bottom - S(8, dpi), th.text);
        } else if (browse_mode()) {
            std::wstring path_value = browse_archive_;
            if (!browse_prefix_.empty()) {
                std::wstring shown = browse_prefix_;
                for (wchar_t& c : shown)
                    if (c == L'/')
                        c = L'\\';
                while (!shown.empty() && shown.back() == L'\\')
                    shown.pop_back();
                path_value += L"  \u203A  " + shown;
            }
            const RECT text_rect = logical_rect(dpi, pb_l + 36, pb_t, pb_r - 10, pb_b);
            canvas_.text(font_label_, fit_px(path_value, rect_w(text_rect), font_label_),
                         text_rect, DT_LEFT | DT_VCENTER, th.text);
        } else {
            const std::vector<PathSegment> segs = path_segments();
            bool fits = !segs.empty();
            for (const PathSegment& seg : segs) {
                if (seg.rect.right > field.right - S(10, dpi))
                    fits = false;
            }
            if (fits) {
                for (const PathSegment& seg : segs) {
                    if (pt_in(seg.rect, hover_pt_))
                        canvas_.round_fill(seg.rect.left, seg.rect.top + S(4, dpi),
                                           seg.rect.right, seg.rect.bottom - S(4, dpi),
                                           radius_inner, th.cmd_hover);
                    canvas_.text(font_label_, seg.label,
                                 RECT{seg.rect.left + S(4, dpi), seg.rect.top,
                                      seg.rect.right - S(4, dpi), seg.rect.bottom},
                                 DT_LEFT | DT_VCENTER, th.text);
                }
                for (size_t s = 1; s < segs.size(); ++s) {
                    const RECT gap{segs[s - 1].rect.right, segs[s].rect.top,
                                   segs[s].rect.left, segs[s].rect.bottom};
                    if (gap.right > gap.left)
                        canvas_.text(font_icon_small_, L"\uE76C", gap,
                                     DT_CENTER | DT_VCENTER, th.text2);
                }
            } else {
                std::wstring path_value = current_dir_;
                const bool placeholder = path_value.empty();
                if (path_value.empty())
                    path_value = L"Add files or drop them here to choose a target folder";
                const RECT text_rect = logical_rect(dpi, pb_l + 36, pb_t, pb_r - 10, pb_b);
                canvas_.text(font_label_, fit_px(path_value, rect_w(text_rect), font_label_),
                             text_rect, DT_LEFT | DT_VCENTER,
                             placeholder ? th.text2 : th.text);
            }
        }
    }

    // ---- 3. Command bar ----------------------------------------------------
    {
        const int bar_top = S(kTitleStripH + kCommandBarH, dpi);
        const int bar_bottom = S(kTitleStripH + kCommandBarH * 2, dpi);
        canvas_.fill_rect(0, bar_top, width, bar_bottom, th.command_bar);
        canvas_.fill_rect(0, bar_bottom - std::max(1, S(1, dpi)), width, bar_bottom,
                          th.cmd_divider);

        auto sep = [&](int x) {
            const int t = bar_top + S(11, dpi);
            const int b = bar_bottom - S(11, dpi);
            canvas_.fill_rect(x, t, x + std::max(1, S(1, dpi)), b, th.cmd_sep);
        };

        // Command button: secondary ghost, primary accent (subtle tinted pill),
        // or ghost with accent icon.
        auto command_button = [&](const RECT& r, const wchar_t* glyph, const wchar_t* label,
                                  bool enabled, bool primary, bool accent_icon,
                                  const UiFont& label_font) {
            const bool hover = enabled && pt_in(r, hover_pt_);
            const bool pressed = hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
            COLORREF ink = th.cmd_text;
            COLORREF icon_ink = th.cmd_icon;
            if (primary && enabled) {
                COLORREF fill = blend_color(th.command_bar, th.accent, 0.10);
                if (pressed)
                    fill = blend_color(th.command_bar, th.accent, 0.22);
                else if (hover)
                    fill = blend_color(th.command_bar, th.accent, 0.17);
                canvas_.round_fill(r.left, r.top, r.right, r.bottom, radius_ctrl, fill);
                ink = th.accent;
                icon_ink = th.accent;
            } else if (hover) {
                canvas_.round_fill(r.left, r.top, r.right, r.bottom, radius_ctrl,
                                   pressed ? th.pressed : th.cmd_hover);
            }
            if (!enabled) {
                ink = th.text_disabled;
                icon_ink = th.cmd_disabled_icon;
            } else if (accent_icon && !primary) {
                icon_ink = th.accent;
            }
            const int icon_w = canvas_.text_size(font_icon_, glyph).cx;
            const int label_w = canvas_.text_size(label_font, label).cx;
            const int gap = S(6, dpi);
            const int total = icon_w + gap + label_w;
            const int start_x = r.left + (rect_w(r) - total) / 2;
            RECT icon_rect{start_x, r.top, start_x + icon_w, r.bottom};
            RECT label_rect{start_x + icon_w + gap, r.top, r.right, r.bottom};
            canvas_.text(font_icon_, glyph, icon_rect, DT_CENTER | DT_VCENTER, icon_ink);
            canvas_.text(label_font, label, label_rect, DT_LEFT | DT_VCENTER, ink);
        };

        if (browse_mode()) {
            const bool has_selection = !selected_entry_names().empty();
            const bool has_entries = !browse_entries_.empty();
            command_button(lay.btn_extract, L"\uE838", L"Extract all",
                           !busy && has_entries, true, false, font_button_);
            sep(lay.btn_extract.right + S(6, dpi));
            command_button(lay.btn_extract_to, L"\uE838", L"Extract to folder…",
                           !busy && has_entries, false, false, font_label_);
            command_button(lay.btn_extract_selected, L"\uE8A5", L"Extract selected",
                           !busy && has_selection, false, false, font_label_);
            sep(lay.btn_extract_selected.right + S(6, dpi));
            command_button(lay.btn_test, L"\uE73E", L"Test",
                           !busy && !browse_archive_.empty(), false, false, font_label_);
            command_button(lay.btn_add_files, L"\uE72B", L"Close archive", !busy, false,
                           false, font_label_);
        } else {
            const bool can_extract = !busy && !selected_archive_path().empty();
            command_button(lay.btn_compress, L"\uE7B8", L"Compress",
                           !busy && (!items_.empty() || folder_has_selection()), true, false,
                           font_button_);
            sep(lay.btn_compress.right + S(6, dpi));
            command_button(lay.btn_add_files, L"\uE710", L"Add files…", !busy, false, true,
                           font_label_);
            command_button(lay.btn_add_folder, L"\uE8B7", L"Add folder…", !busy, false, true,
                           font_label_);
            sep(lay.btn_add_folder.right + S(6, dpi));
            command_button(lay.btn_extract, L"\uE838", L"Extract Here", can_extract, false,
                           false, font_label_);
            command_button(lay.btn_test, L"\uE73E", L"Test", can_extract, false, false,
                           font_label_);
            command_button(lay.btn_clear, L"\uE74D", L"Clear", !busy && !items_.empty(),
                           false, false, font_label_);
        }
        // Right: divider + overflow "…" ghost icon button (Win11 pattern).
        sep(lay.btn_more.left - S(7, dpi));
        {
            const RECT& r = lay.btn_more;
            const bool hover = !busy && pt_in(r, hover_pt_);
            if (hover)
                canvas_.round_fill(r.left, r.top, r.right, r.bottom, radius_ctrl, th.cmd_hover);
            canvas_.text(font_icon_, L"\uE712", r, DT_CENTER | DT_VCENTER,
                         busy ? th.cmd_disabled_icon : th.cmd_icon);
        }
    }

    // ---- 4. File card (left) ------------------------------------------------
    {
        card(lay.list_card);

        const int hdr_top = MulDiv(lay.col_header.top, 96, dpi);
        const int hdr_bot = MulDiv(lay.col_header.bottom, 96, dpi);
        auto col_text = [&](int l, int r, const std::wstring& label, UINT align) {
            const int cl = std::max(l, lay.cols_view_l);
            const int cr = std::min(r, lay.cols_view_r);
            if (cr <= cl)
                return;
            const RECT tr = logical_rect(dpi, cl, hdr_top, cr, hdr_bot);
            canvas_.text(font_eyebrow_, fit_px(label, rect_w(tr), font_eyebrow_), tr,
                         align | DT_VCENTER, th.text2);
        };
        {
            // Sort indicator travels with its column id (folder view only).
            auto sort_key_for = [](int c) {
                switch (c) {
                case 0: return SortKey::Name;
                case 1: return SortKey::Size;
                case 3: return SortKey::Type;
                case 4: return SortKey::Date;
                default: return SortKey::Name;
                }
            };
            for (int i = 0; i < kColCount; ++i) {
                const int c = col_order_[i];
                if (!lay.col_vis[c])
                    continue;
                std::wstring label = kColumnSpecs[c].label;
                if (!browse_mode() && (c == 0 || c == 1 || c == 3 || c == 4) &&
                    sort_key_for(c) == sort_key_)
                    label += sort_ascending_ ? L" \u25B2" : L" \u25BC";
                col_text(lay.col_l[c], lay.col_r[c], label, column_align_flag(c));
            }
        }
        // Column separators: subtle thin 1-logical-px lines at every boundary
        // (Explorer style), INCLUDING the right edge of the last column.
        // Accent while hovered/dragged. Hit zone ±4 logical px on boundaries.
        {
            const int dc = col_drag_index_ >= 0 ? col_drag_index_ : hover_col_divider_;
            const COLORREF sep_ink = blend_color(th.text2, th.card, 0.72);
            for (int i = 0; i < kColCount; ++i) {
                const int c = col_order_[i];
                if (!lay.col_vis[c])
                    continue;
                if (lay.col_r[c] < lay.cols_view_l || lay.col_r[c] >= lay.cols_view_r)
                    continue;
                const RECT dr = logical_rect(dpi, lay.col_r[c], hdr_top + 3,
                                             lay.col_r[c] + 1, hdr_bot - 3);
                canvas_.fill_rect(dr.left, dr.top, dr.right, dr.bottom,
                                  c == dc ? th.accent : sep_ink);
            }
        }
        // Header drag-to-reorder feedback: accent-tinted dragged pill + insertion bar.
        if (col_header_dragging_ && col_header_drag_id_ >= 0 &&
            lay.col_vis[col_header_drag_id_]) {
            const int c = col_header_drag_id_;
            const int cl = std::max(lay.col_l[c], lay.cols_view_l);
            const int cr = std::min(lay.col_r[c], lay.cols_view_r);
            if (cr > cl) {
                const RECT cell = logical_rect(dpi, cl, hdr_top + 2, cr, hdr_bot - 2);
                canvas_.boxed(cell.left + S(2, dpi), cell.top, cell.right - S(2, dpi),
                              cell.bottom, radius_inner, th.sel_fill, th.sel_border);
            }
            if (col_header_insert_x_ >= lay.cols_view_l &&
                col_header_insert_x_ <= lay.cols_view_r) {
                const RECT bar = logical_rect(dpi, col_header_insert_x_ - 1, hdr_top + 1,
                                              col_header_insert_x_ + 2, hdr_bot - 1);
                canvas_.fill_rect(bar.left, bar.top, bar.right, bar.bottom, th.accent);
            }
        }
        {
            const int line_y = lay.col_header.bottom;
            canvas_.fill_rect(lay.list_card.left + S(12, dpi), line_y,
                              lay.list_card.right - S(12, dpi),
                              line_y + std::max(1, S(1, dpi)), th.separator);
        }

        if (active_count() == 0) {
            const int ra_top = rect_top_logical(lay.rows_area, dpi_);
            const int ra_bot = MulDiv(lay.rows_area.bottom, 96, dpi);
            const int mid = (ra_top + ra_bot) / 2;
            const int rows_l = MulDiv(lay.rows_area.left, 96, dpi);
            const int rows_r = MulDiv(lay.rows_area.right, 96, dpi);
            const int mid_px = S(mid, dpi);
            const int tile = S(64, dpi);
            const RECT t_rect{rows_l + (rows_r - rows_l - tile) / 2,
                              mid_px - S(78, dpi),
                              rows_l + (rows_r - rows_l + tile) / 2,
                              mid_px - S(14, dpi)};
            canvas_.round_fill(t_rect.left, t_rect.top, t_rect.right, t_rect.bottom,
                               S(14, dpi), th.field_fill);
            canvas_.text(font_icon_large_, browse_mode() ? L"\uE7B8" : L"\uE8B7", t_rect,
                         DT_CENTER | DT_VCENTER, th.text3);
            const RECT title_rect{rows_l, mid_px + S(2, dpi), rows_r, mid_px + S(26, dpi)};
            canvas_.text(font_section_,
                         browse_mode() ? L"This archive is empty" : L"This folder is empty",
                         title_rect, DT_CENTER | DT_VCENTER, th.text);
            const RECT hint_rect{rows_l, mid_px + S(30, dpi), rows_r, mid_px + S(48, dpi)};
            canvas_.text(font_small_,
                         browse_mode()
                             ? L"No entries to show."
                             : L"Drop files here, or choose Add files… to stage them.",
                         hint_rect, DT_CENTER | DT_VCENTER, th.text2);
        } else {
            static const wchar_t kGlyphDocument[] = L"\uE8A5";
            static const wchar_t kGlyphFolderRow[] = L"\uE8B7";
            const int visible = visible_row_count();
            for (int v = 0; v < visible; ++v) {
                const int index = active_scroll() + v;
                if (index >= active_count())
                    break;
                std::wstring row_name;
                std::wstring row_type;
                std::wstring row_modified;
                std::wstring row_packed;
                std::wstring row_crc;
                std::uint64_t row_size = 0;
                bool row_is_dir = false;
                bool row_selected = false;
                bool row_staged = false;
                bool row_is_up = false;
                std::wstring row_icon_name;
                std::wstring row_icon_path;
                if (browse_mode()) {
                    const int entry_index = browse_view_entries_[index];
                    row_name = browse_view_names_[index];
                    row_is_dir = browse_view_is_dir_[index] != 0;
                    row_icon_name = row_name == L".." ? L".." : row_name;
                    if (entry_index >= 0) {
                        const EntryItem& entry = browse_entries_[entry_index];
                        row_icon_name = entry.name;
                        row_size = entry.size;
                        row_type = browse_type_label(entry.is_dir, entry.name);
                        row_modified = format_modified_unix(entry.modified_unix);
                        row_packed = entry.is_dir ? L"—" : format_number(entry.compressed_size);
                        row_crc = format_crc32(entry.crc32);
                        row_selected =
                            entry_index < static_cast<int>(browse_selected_.size()) &&
                            browse_selected_[entry_index] != 0;
                    } else {
                        row_type = L"File folder";
                        row_modified = L"—";
                        row_packed = L"—";
                        row_crc = L"—";
                        const std::wstring pre = browse_prefix_ + row_name + L"/";
                        for (size_t i = 0; i < browse_entries_.size() && !row_selected; ++i) {
                            if (i >= browse_selected_.size() || !browse_selected_[i])
                                continue;
                            if (normalized_entry_name(browse_entries_[i].name).rfind(pre, 0) == 0)
                                row_selected = true;
                        }
                    }
                } else {
                    const FolderRow& item = folder_rows_[index];
                    row_name = item.name;
                    row_size = item.size;
                    row_is_dir = item.kind == FolderRowKind::Folder;
                    row_is_up = item.kind == FolderRowKind::Up;
                    row_type = row_is_up ? L"Up one level"
                                         : type_label(item.kind == FolderRowKind::Folder,
                                                      item.is_archive, item.path);
                    row_modified = item.modified.empty() ? L"—" : item.modified;
                    row_staged = !row_is_up && row_is_staged(item.path);
                    row_selected = folder_row_selected(index);
                    row_icon_path = item.path;
                    row_icon_name = item.name;
                }
                const RECT row = row_rect(v);
                const int row_top = rect_top_logical(row, dpi_);
                const bool selected = row_selected;
                const bool hovered = !busy && !selected && index == hover_row_;
                if (selected) {
                    const COLORREF fill = has_focus_ ? th.sel_fill : th.sel_inactive_fill;
                    const COLORREF edge = has_focus_ ? th.sel_border : th.sel_inactive_border;
                    canvas_.boxed(row.left, row.top + 1, row.right, row.bottom - 1,
                                  radius_ctrl, fill, edge);
                } else if (hovered) {
                    canvas_.round_fill(row.left, row.top + 1, row.right, row.bottom - 1,
                                       radius_ctrl, th.hover);
                }
                const COLORREF primary_ink = th.text;
                const COLORREF secondary_ink = th.text2;

                if (!browse_mode() && !row_is_up) {
                    const RECT box = row_checkbox_rect(index);
                    if (row_staged) {
                        canvas_.boxed(box.left, box.top, box.right, box.bottom, S(4, dpi),
                                      th.accent, th.accent);
                        canvas_.text(font_icon_small_, L"\uE73E", box,
                                     DT_CENTER | DT_VCENTER, th.on_accent);
                    } else {
                        canvas_.boxed(box.left, box.top, box.right, box.bottom, S(4, dpi),
                                      th.control, th.control_border);
                    }
                }

                const RECT icon_rect = logical_rect(dpi, lay.col_icon_x,
                                                    row_top + (kRowHeight - 16) / 2,
                                                    lay.col_icon_x + 16,
                                                    row_top + (kRowHeight + 16) / 2);
                const bool icon_is_dir = row_is_dir || row_is_up || row_name == L"..";
                const HICON row_hicon = browse_mode()
                                            ? icon_for_name(row_icon_name, icon_is_dir)
                                            : icon_for_path(row_icon_path, icon_is_dir);
                if (row_hicon) {
                    // icon_rect is already centered in the row; center the glyph
                    // inside it only (the old extra row-centering shifted it down).
                    const int isz = S(16, dpi);
                    DrawIconEx(canvas_.dc(),
                               icon_rect.left + (rect_w(icon_rect) - isz) / 2,
                               icon_rect.top + (icon_rect.bottom - icon_rect.top - isz) / 2,
                               row_hicon,
                               isz, isz, 0, nullptr, DI_NORMAL);
                    canvas_.sync_gdi();
                } else {
                    canvas_.text(font_icon_, icon_is_dir ? kGlyphFolderRow : kGlyphDocument,
                                 icon_rect, DT_CENTER | DT_VCENTER, secondary_ink);
                }

                // +1 logical px optical nudge: DirectWrite's centered line box
                // sits a hair high vs. the checkbox/icon centerline.
                auto col_rect = [&](int l, int r) {
                    return logical_rect(dpi, l, row_top, r, row_top + kRowHeight);
                };
                auto col_text_at = [&](int c, const std::wstring& value, const UiFont& font,
                                       UINT align, COLORREF ink) {
                    if (!lay.col_vis[c])
                        return;
                    const int cl = std::max(lay.col_l[c], lay.cols_view_l);
                    const int cr_r = std::min(lay.col_r[c], lay.cols_view_r);
                    if (cr_r <= cl)
                        return;
                    RECT cr = col_rect(cl, cr_r);
                    cr.top += S(1, dpi);
                    cr.bottom += S(1, dpi);
                    canvas_.text(font, fit_px(value, rect_w(cr), font), cr, align, ink);
                };
                auto col_align = [&](int c, const std::wstring& value, const UiFont& font,
                                     COLORREF ink) {
                    col_text_at(c, value, font, column_align_flag(c) | DT_VCENTER, ink);
                };
                if (browse_mode()) {
                    col_align(0, row_name, font_label_, primary_ink);
                    col_align(1, format_number(row_size), font_small_, secondary_ink);
                    col_align(2, row_packed, font_small_, secondary_ink);
                    col_align(3, row_type, font_small_, secondary_ink);
                    col_align(4, row_modified, font_small_, secondary_ink);
                    col_align(5, row_crc, font_small_, secondary_ink);
                } else {
                    if (row_is_up && !row_hicon)
                        canvas_.text(font_button_, L"..", icon_rect, DT_CENTER | DT_VCENTER,
                                     primary_ink);
                    col_align(0, row_name, font_label_, primary_ink);
                    const std::wstring size_text =
                        (row_is_dir || row_is_up) ? std::wstring(L"—") : format_size(row_size);
                    col_align(1, size_text, font_small_, secondary_ink);
                    col_align(3, row_type, font_small_, secondary_ink);
                    col_align(4, row_modified, font_small_, secondary_ink);
                }

                if (!browse_mode() && row_staged) {
                    const RECT remove = row_remove_rect(v);
                    const bool remove_hover = !busy && pt_in(remove, hover_pt_);
                    if (remove_hover)
                        canvas_.round_fill(remove.left, remove.top, remove.right,
                                           remove.bottom, radius_inner, th.cmd_hover);
                    canvas_.text(font_icon_small_, L"\uE711", remove,
                                 DT_CENTER | DT_VCENTER,
                                 busy ? th.text_disabled : th.text2);
                }
            }

            if (active_count() > visible) {
                const RECT& tr = lay.scrollbar_v;
                const int track_l = tr.left;
                const int track_r = tr.right;
                const int track_t = tr.top;
                const int track_b = tr.bottom;
                canvas_.round_fill(track_l, track_t, track_r, track_b, S(2, dpi), th.track);
                const int range = active_count();
                const int thumb_h = std::max(S(24, dpi),
                                             (track_b - track_t) * visible / std::max(1, range));
                const int max_scroll = std::max(1, range - visible);
                const int thumb_t = track_t + (track_b - track_t - thumb_h) *
                                                  std::clamp(active_scroll(), 0, max_scroll) /
                                                  max_scroll;
                canvas_.round_fill(track_l, thumb_t, track_r, thumb_t + thumb_h, S(3, dpi),
                                   th.scrollbar);
            }
            if (lay.hscroll_max > 0) {
                const RECT& hb = lay.scrollbar_h;
                const int track_w = std::max(1, static_cast<int>(hb.right - hb.left));
                const int view_w = std::max(1, S(lay.cols_view_r - lay.cols_view_l, dpi));
                const int total_w = std::max(1, S(lay.cols_total_w, dpi));
                const int thumb_w = std::max(S(24, dpi), track_w * view_w / total_w);
                const int travel = std::max(1, track_w - thumb_w);
                const int thumb_l =
                    hb.left + travel * std::clamp(lay.hscroll_offset, 0, lay.hscroll_max) /
                                  std::max(1, lay.hscroll_max);
                const int cy0 = (hb.top + hb.bottom) / 2;
                canvas_.round_fill(hb.left, cy0 - S(2, dpi), hb.right, cy0 + S(2, dpi),
                                   S(2, dpi), th.track);
                canvas_.round_fill(thumb_l, cy0 - S(3, dpi), thumb_l + thumb_w,
                                   cy0 + S(3, dpi), S(3, dpi), th.scrollbar);
            }
        }

        {
            std::wstring hint;
            const int visible = visible_row_count();
            const bool more = active_count() > visible;
            if (browse_mode()) {
                hint = more
                           ? L"Scroll for more · Double-click a folder to open it · Ctrl/Shift-click to select."
                           : L"Double-click a folder to open it · Ctrl/Shift-click to select · Drag entries out to copy them.";
            } else {
                hint = more
                           ? L"Scroll for more · Click to select · Tick the checkbox to stage · Double-click to open."
                           : L"Click to select · Tick the checkbox to stage · Double-click a folder or archive to open it.";
            }
            canvas_.text(font_small_, fit_px(hint, rect_w(lay.list_hint), font_small_),
                         lay.list_hint, DT_LEFT | DT_VCENTER, th.text2);
        }
    }

    // Pane splitter: hairline in the gap, accent while hovered/dragged.
    {
        const RECT& sp = lay.splitter;
        const int mid = (sp.left + sp.right) / 2;
        const int t = std::max(1, S(1, dpi));
        const bool hot = splitter_drag_ || hover_splitter_;
        canvas_.fill_rect(mid - t / 2, sp.top + S(16, dpi), mid - t / 2 + t,
                          sp.bottom - S(16, dpi), hot ? th.accent : th.separator);
    }

    // Rubber-band selection outline.
    if (drag_select_active_ && hover_pt_.x >= 0) {
        const int bl = std::max({std::min(drag_start_pt_.x, hover_pt_.x), lay.rows_area.left});
        const int br = std::min({std::max(drag_start_pt_.x, hover_pt_.x), lay.rows_area.right});
        const int bt = std::max({std::min(drag_start_pt_.y, hover_pt_.y), lay.rows_area.top});
        const int bb = std::min({std::max(drag_start_pt_.y, hover_pt_.y), lay.rows_area.bottom});
        if (br > bl + S(2, dpi) && bb > bt + S(2, dpi)) {
            const int t = std::max(1, S(1, dpi));
            canvas_.fill_rect(bl, bt, br, bt + t, th.accent);
            canvas_.fill_rect(bl, bb - t, br, bb, th.accent);
            canvas_.fill_rect(bl, bt, bl + t, bb, th.accent);
            canvas_.fill_rect(br - t, bt, br, bb, th.accent);
        }
    }

    // ---- 5. Compression card (right, top) ----------------------------------
    {
        card(lay.profile_card);
        canvas_.text(font_section_, L"Compression", lay.options_title, DT_LEFT | DT_VCENTER,
                     th.text);
        canvas_.text(font_eyebrow_, L"Profile", lay.profile_label, DT_LEFT | DT_VCENTER,
                     th.text2);

        canvas_.boxed(lay.profile_seg.left, lay.profile_seg.top, lay.profile_seg.right,
                      lay.profile_seg.bottom, radius_ctrl, th.seg_bg, th.control_border);
        static const wchar_t* const kNames[5] = {L"Store", L"Fast", L"Default", L"Max",
                                                 L"Ultra"};
        for (int i = 0; i < 5; ++i) {
            const RECT& r = lay.profile_btn[i];
            const bool selected = profile_index_ == i;
            const bool hover = pt_in(r, hover_pt_);
            if (selected) {
                canvas_.boxed(r.left + S(2, dpi), r.top + S(2, dpi), r.right - S(2, dpi),
                              r.bottom - S(2, dpi), radius_inner, th.seg_selected,
                              th.seg_selected_border);
            } else if (hover && !busy) {
                canvas_.round_fill(r.left + S(2, dpi), r.top + S(2, dpi), r.right - S(2, dpi),
                                   r.bottom - S(2, dpi), radius_inner, th.cmd_hover);
            }
            canvas_.text(selected ? font_button_ : font_control_,
                         fit_px(kNames[i], rect_w(r), selected ? font_button_ : font_control_),
                         r, DT_CENTER | DT_VCENTER, selected ? th.on_accent : th.text);
        }

        canvas_.text(font_eyebrow_, L"Format", lay.fmt_label, DT_LEFT | DT_VCENTER, th.text2);
        const std::wstring eff_ext = effective_format_ext();
        if (eff_ext != L".lcp" && eff_ext != L".zip") {
            canvas_.text(font_eyebrow_, eff_ext, lay.fmt_label, DT_RIGHT | DT_VCENTER,
                         th.accent);
        }
        canvas_.boxed(lay.fmt_seg.left, lay.fmt_seg.top, lay.fmt_seg.right, lay.fmt_seg.bottom,
                      radius_ctrl, th.seg_bg, th.control_border);
        {
            auto fmt_seg = [&](const RECT& r, const wchar_t* label, bool selected) {
                const bool hover = pt_in(r, hover_pt_) && !busy;
                if (selected)
                    canvas_.boxed(r.left + S(2, dpi), r.top + S(2, dpi), r.right - S(2, dpi),
                                  r.bottom - S(2, dpi), radius_inner, th.seg_selected,
                                  th.seg_selected_border);
                else if (hover)
                    canvas_.round_fill(r.left + S(2, dpi), r.top + S(2, dpi),
                                       r.right - S(2, dpi), r.bottom - S(2, dpi), radius_inner,
                                       th.cmd_hover);
                const RECT inner{r.left + S(6, dpi), r.top, r.right - S(6, dpi), r.bottom};
                canvas_.text(selected ? font_button_ : font_control_,
                             fit_px(label, rect_w(inner), selected ? font_button_ : font_control_),
                             inner, DT_CENTER | DT_VCENTER, selected ? th.on_accent : th.text);
            };
            fmt_seg(lay.btn_fmt_lcp, L".lcp  (native)", eff_ext == L".lcp");
            fmt_seg(lay.btn_fmt_zip, L".zip  (compatible)", eff_ext == L".zip");
        }

        // Hairline divider + clean output archive path row (no nested box).
        {
            const int line_y = lay.fmt_seg.bottom + S(6, dpi);
            canvas_.fill_rect(lay.profile_card.left + kCardPad * dpi / 96, line_y,
                              lay.profile_card.right - kCardPad * dpi / 96,
                              line_y + std::max(1, S(1, dpi)), th.separator);
        }
        canvas_.text(font_eyebrow_, L"Output archive", lay.output_label, DT_LEFT | DT_VCENTER,
                     th.text2);
        {
            const std::wstring out_path = compress_output_override_.empty()
                                              ? derived_archive_path()
                                              : compress_output_override_;
            const std::wstring shown =
                fit_px(out_path, rect_w(lay.output_text), font_label_);
            canvas_.text(font_label_, shown.empty() ? L"—" : shown, lay.output_text,
                         DT_LEFT | DT_VCENTER, th.text);
        }
    }

    // ---- 6. Progress card (right, middle) ----------------------------------
    {
        card(lay.progress_card);
        canvas_.text(font_section_, L"Progress", lay.progress_title, DT_LEFT | DT_VCENTER,
                     th.text);
        ProgressSnapshot snapshot;
        {
            std::lock_guard<std::mutex> lock(progress_mutex_);
            snapshot = progress_;
        }
        if (busy) {
            const bool cancel_hover = pt_in(lay.btn_cancel, hover_pt_);
            neutral_button(lay.btn_cancel, true, cancel_hover);
            canvas_.text(font_button_, L"Cancel", lay.btn_cancel, DT_CENTER | DT_VCENTER,
                         th.text);
        }

        {
            const RECT& track = lay.progress_bar;
            const int track_r =
                std::max(S(3, dpi), static_cast<int>((track.bottom - track.top) / 2));
            canvas_.round_fill(track.left, track.top, track.right, track.bottom, track_r,
                               th.track);
            const double fraction = std::clamp(snapshot.fraction, 0.0, 1.0);
            if (fraction > 0.0) {
                const int fill_right =
                    track.left + static_cast<int>((track.right - track.left) * fraction);
                const int min_w =
                    std::max(S(8, dpi), static_cast<int>(track.bottom - track.top));
                canvas_.round_fill(track.left, track.top,
                                   std::max<int>(fill_right, track.left + min_w),
                                   track.bottom, track_r, th.accent);
            }
        }

        if (busy) {
            wchar_t percent[32] = {};
            const double fraction = std::clamp(snapshot.fraction, 0.0, 1.0);
            swprintf(percent, sizeof(percent) / sizeof(percent[0]), L"%d%%",
                     static_cast<int>(fraction * 100.0 + 0.5));
            const int pct_px = canvas_.text_size(font_title_, percent).cx;
            const RECT pct_rect{lay.progress_text.left, lay.progress_text.top,
                                lay.progress_text.left + pct_px + S(4, dpi),
                                lay.progress_text.bottom};
            canvas_.text(font_title_, percent, pct_rect, DT_LEFT | DT_VCENTER, th.accent);
            std::wstring phase = snapshot.phase;
            if (snapshot.total_bytes > 0) {
                if (!phase.empty())
                    phase += L" · ";
                phase += format_size(snapshot.done_bytes) + L" / " +
                         format_size(snapshot.total_bytes);
            }
            const RECT phase_rect{lay.progress_text.left + pct_px + S(12, dpi),
                                  lay.progress_text.top, lay.progress_text.right,
                                  lay.progress_text.bottom};
            canvas_.text(font_control_, fit_px(phase, rect_w(phase_rect), font_control_),
                         phase_rect, DT_LEFT | DT_VCENTER, th.text2);
            std::wstring current;
            if (snapshot.finished && snapshot.ok)
                current = L"Finished.";
            else if (!snapshot.current_file.empty())
                current = base_name(snapshot.current_file);
            if (!current.empty())
                canvas_.text(font_small_, fit_px(current, rect_w(lay.progress_file), font_small_),
                             lay.progress_file, DT_LEFT | DT_VCENTER, th.text2);
        } else {
            const COLORREF status_ink = status_is_error_ ? th.bad : th.text;
            canvas_.text(font_section_,
                         fit_px(status_text_, rect_w(lay.progress_text), font_section_),
                         lay.progress_text, DT_LEFT | DT_VCENTER, status_ink);
            std::wstring secondary;
            if (snapshot.finished && snapshot.ok) {
                secondary = L"Finished";
                if (snapshot.elapsed_seconds > 0.0)
                    secondary += L" in " + format_duration(snapshot.elapsed_seconds);
                secondary += L".";
            } else if (active_count() == 0) {
                secondary = browse_mode() ? L"This archive is empty."
                                          : L"Nothing to compress yet.";
            } else if (!items_.empty()) {
                secondary = L"Ready — Compress opens the archive settings.";
            } else {
                secondary = browse_mode() ? L"Select an entry to extract or test."
                                          : L"Tick a checkbox to stage files for the archive.";
            }
            canvas_.text(font_small_, fit_px(secondary, rect_w(lay.progress_file), font_small_),
                         lay.progress_file, DT_LEFT | DT_VCENTER, th.text2);
        }
    }

    // ---- 7. Summary card (right, bottom) -----------------------------------
    {
        card(lay.summary_box);
        const int left = MulDiv(lay.summary_box.left, 96, dpi) + kCardPad;
        const int right = MulDiv(lay.summary_box.right, 96, dpi) - kCardPad;
        const int top = MulDiv(lay.summary_box.top, 96, dpi);
        const int h = MulDiv(lay.summary_box.bottom - lay.summary_box.top, 96, dpi);
        canvas_.text(font_section_, L"Summary",
                     logical_rect(dpi, left, top + 14, right, top + 34),
                     DT_LEFT | DT_VCENTER, th.text);

        std::uint64_t total_bytes = 0;
        std::wstring summary;
        if (browse_mode()) {
            for (const EntryItem& entry : browse_entries_)
                total_bytes += entry.size;
            summary = std::to_wstring(browse_entries_.size()) +
                      (browse_entries_.size() == 1 ? L" entry · " : L" entries · ") +
                      format_size(total_bytes);
        } else if (!items_.empty()) {
            for (const ListItem& item : items_)
                total_bytes += item.size;
            summary = std::to_wstring(items_.size()) +
                      (items_.size() == 1 ? L" item staged · " : L" items staged · ") +
                      format_size(total_bytes);
        } else {
            summary = folder_summary_text();
        }
        canvas_.text(font_label_, fit_px(summary, rect_w(lay.summary_text), font_label_),
                     lay.summary_text, DT_LEFT | DT_VCENTER, th.text);
        if (h >= 80) {
            std::wstring hint;
            if (browse_mode()) {
                hint = L"Browsing " + base_name(browse_archive_);
            } else if (!items_.empty()) {
                hint = L"Archive: " + base_name(derived_archive_path());
            } else {
                hint = L"Drop files or folders above to stage them.";
            }
            const RECT hint_rect = logical_rect(dpi, left, top + 54, right, top + 72);
            canvas_.text(font_small_, fit_px(hint, rect_w(hint_rect), font_small_), hint_rect,
                         DT_LEFT | DT_VCENTER, th.text2);
        }
    }

    // ---- 8. Status bar ------------------------------------------------------
    {
        const int top = lay.status_bar.top;
        canvas_.fill_rect(0, top, width, height, th.status_bg);
        canvas_.fill_rect(0, top, width, top + std::max(1, S(1, dpi)), th.cmd_divider);
        std::wstring line = status_text_;
        if (busy) {
            ProgressSnapshot snap;
            {
                std::lock_guard<std::mutex> lock(progress_mutex_);
                snap = progress_;
            }
            wchar_t pct[16] = {};
            swprintf(pct, sizeof(pct) / sizeof(pct[0]), L"%d%%",
                     static_cast<int>(std::clamp(snap.fraction, 0.0, 1.0) * 100.0 + 0.5));
            line += L"  ·  ";
            line += pct;
        }
        canvas_.text(font_small_, fit_px(line, rect_w(lay.status_text), font_small_),
                     lay.status_text, DT_LEFT | DT_VCENTER,
                     status_is_error_ ? th.bad : (busy ? th.accent : th.text2));
        const std::wstring version = std::wstring(L"LightCompressor v") +
                                     LIGHTCOMPRESSOR_VERSION_WIDE;
        const RECT ver_rect{lay.status_bar.left + S(kContentPad, dpi), lay.status_bar.top,
                            lay.status_bar.right - S(kContentPad, dpi),
                            lay.status_bar.bottom};
        canvas_.text(font_small_, version, ver_rect, DT_RIGHT | DT_VCENTER, th.text2);
    }

    canvas_.end(0, 0);
    if (!target)
        EndPaint(hwnd_, &ps);
}
