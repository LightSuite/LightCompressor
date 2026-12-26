// SPDX-License-Identifier: MIT
#include "main_window.h"

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <cwctype>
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

#include "../app_version.h"
#include "options_window.h"

namespace {

int S(int logical, int dpi)
{
    return MulDiv(logical, dpi, 96);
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
    static const wchar_t* const kExts[] = {
        L".lcp", L".zip", L".zipx", L".7z", L".rar", L".tar", L".gz", L".tgz",
        L".bz2", L".xz", L".zst", L".lz4", L".cab", L".iso", L".lzh", L".001",
    };
    const std::wstring ext = lower_ext(path);
    for (const wchar_t* candidate : kExts) {
        if (ext == candidate)
            return true;
    }
    return false;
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
    if (!SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buffer))
        return buffer;
    return join_path(buffer, L"LightCompressor");
}

std::wstring config_file_path()
{
    return join_path(config_dir_path(), L"config.ini");
}

void save_config_atomic(const std::wstring& profile_text, bool use_zip,
                          const std::wstring& output_dir)
{
    const std::wstring dir = config_dir_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::wstring ini = config_file_path();
    const std::wstring tmp = ini + L".tmp";

    const std::wstring body = L"[general]\r\nprofile=" + profile_text +
                              L"\r\nformat=" + (use_zip ? L"zip" : L"lcp") +
                              L"\r\noutput_dir=" + output_dir + L"\r\n";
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

// Unique drag-out temp directory: %TEMP%\LightCompressorDrag\<pid>-<tick>\.
std::wstring make_drag_temp_dir()
{
    wchar_t buffer[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, buffer))
        return {};
    wchar_t sub[96];
    swprintf(sub, sizeof(sub) / sizeof(sub[0]), L"LightCompressorDrag\\%lu-%llu",
             static_cast<unsigned long>(GetCurrentProcessId()),
             static_cast<unsigned long long>(GetTickCount64()));
    const std::wstring dir = join_path(buffer, sub);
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
    wc.style = CS_HREDRAW | CS_VREDRAW;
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
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    theme_ = load_theme();
    dpi_ = GetDpiForSystem();
    if (dpi_ <= 0)
        dpi_ = 96;
    rebuild_fonts();
    load_config();

    const int width = S(kLogicalWidth, dpi_);
    const int height = S(kLogicalHeight, dpi_);
    // Resizable like WinRAR: maximize + size grip; the layout recomputes
    // from the client rect on every WM_SIZE/paint.
    DWORD style = WS_OVERLAPPEDWINDOW | WS_SYSMENU;
    RECT window_rect{0, 0, width, height};
    AdjustWindowRectEx(&window_rect, style, FALSE, 0);

    const std::wstring title = std::wstring(L"LightCompressor v") + LIGHTCOMPRESSOR_VERSION_WIDE;
    hwnd_ = CreateWindowExW(0, kClassName, title.c_str(), style,
                            CW_USEDEFAULT, CW_USEDEFAULT,
                            window_rect.right - window_rect.left,
                            window_rect.bottom - window_rect.top,
                            nullptr, nullptr, instance, this);
    if (!hwnd_)
        return false;

    DragAcceptFiles(hwnd_, TRUE);
    apply_window_theme(hwnd_, theme_);
    // Pin the class icons as explicit window icons: Explorer reads these for
    // the taskbar button / Alt-Tab and falls back to a generic icon otherwise.
    if (wc.hIconSm)
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    if (wc.hIcon)
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    return true;
}

void MainWindow::show(int cmd_show)
{
    if (!hwnd_)
        return;
    ShowWindow(hwnd_, cmd_show);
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
    const wchar_t* display_face = L"Segoe UI Variable Display";
    const wchar_t* text_face = L"Segoe UI Variable Text";
    font_title_ = make_ui_font(22, 600, display_face, dpi_);
    font_section_ = make_ui_font(13, 600, text_face, dpi_);
    font_eyebrow_ = make_ui_font(11, 600, text_face, dpi_);
    font_label_ = make_ui_font(12, 400, text_face, dpi_);
    font_small_ = make_ui_font(11, 400, text_face, dpi_);
    font_status_ = make_ui_font(12, 600, text_face, dpi_);
    font_button_ = make_ui_font(12, 600, text_face, dpi_);
    font_icon_ = make_icon_font(16, dpi_);
}

void MainWindow::apply_theme_mode()
{
    theme_ = load_theme();
    apply_window_theme(hwnd_, theme_);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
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
//   Compress: Name (icon 40..56, text 60..336) | Size 344..432 (right) |
//     Type 440..548 | Modified 556..648 | remove 656..684
//   Browse: Name (icon 40..56, text 60..236) | Size 244..324 (right) |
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
    const int w = MulDiv(client.right - client.left, 96, dpi_);
    const int h = MulDiv(client.bottom - client.top, 96, dpi_);
    const int W = w > 0 ? w : kLogicalWidth;
    const int H = h > 0 ? h : kLogicalHeight;
    // WinRAR-style chrome in Light clothing: menu bar, icon toolbar,
    // address bar, full-height table, slim progress band, status bar.
    // All bands are computed from the dynamic client size so the window
    // can be resized freely (min 640x560 logical).
    const int inner_l = 16, inner_r = W - 16;
    lay.header_icon = logical_rect(dpi_, 16, 24, 48, 56);
    lay.header_title = logical_rect(dpi_, 64, 18, W - 72, 42);
    lay.header_subtitle = logical_rect(dpi_, 64, 42, W - 72, 58);
    lay.btn_gear = logical_rect(dpi_, W - 36, 4, W - 8, 28);
    {
        const int widths[5] = {48, 76, 48, 64, 48};
        int x = 16;
        for (int i = 0; i < 5; ++i) {
            lay.menu_items[i] = logical_rect(dpi_, x, 4, x + widths[i], 28);
            x += widths[i] + 4;
        }
    }

    {
        // Compact toolbar: 32px tall (band center unchanged at y=62),
        // widths sized to icon + label + 12px side padding, 8px gaps.
        // Compress / browse Test stay right-anchored at the inner edge.
        const int ty0 = 46, ty1 = 78;
        const int dpi = dpi_ > 0 ? dpi_ : 96;
        auto btn_w = [&](const wchar_t* glyph, const wchar_t* label) {
            int icon_px = text_measure(font_icon_, glyph).cx;
            int label_px = text_measure(font_button_, label).cx;
            if (icon_px <= 0)
                icon_px = S(16, dpi);
            if (label_px <= 0)
                label_px = S(static_cast<int>(wcslen(label)) * 7, dpi);
            const int total_px = S(12, dpi) * 2 + icon_px + S(8, dpi) + label_px;
            return (total_px * 96 + dpi - 1) / dpi;  // logical px, rounded up
        };
        static const wchar_t kGlyphAdd[] = L"\uE710";
        static const wchar_t kGlyphFolderOpen[] = L"\uE838";
        static const wchar_t kGlyphCheck[] = L"\uE73E";
        static const wchar_t kGlyphDelete[] = L"\uE74D";
        static const wchar_t kGlyphCompress[] = L"\uE8B7";
        static const wchar_t kGlyphBack[] = L"\uE72B";
        static const wchar_t kGlyphExtractSelected[] = L"\uE8A5";
        int x = 16;
        auto place = [&](RECT& r, const wchar_t* glyph, const wchar_t* label) {
            const int w = btn_w(glyph, label);
            r = logical_rect(dpi_, x, ty0, x + w, ty1);
            x += w + 8;
        };
        if (browse_mode()) {
            // Browse toolbar (same band): Close | Extract all |
            // Extract to folder… | Extract selected | Test (right)
            place(lay.btn_add_files, kGlyphBack, L"Close archive");
            place(lay.btn_extract, kGlyphFolderOpen, L"Extract all");
            place(lay.btn_extract_to, kGlyphFolderOpen, L"Extract to folder…");
            place(lay.btn_extract_selected, kGlyphExtractSelected, L"Extract selected");
            const int w = btn_w(kGlyphCheck, L"Test");
            lay.btn_test = logical_rect(dpi_, inner_r - w, ty0, inner_r, ty1);
        } else {
            place(lay.btn_add_files, kGlyphAdd, L"Add files…");
            place(lay.btn_extract, kGlyphFolderOpen, L"Extract Here");
            place(lay.btn_test, kGlyphCheck, L"Test");
            place(lay.btn_clear, kGlyphDelete, L"Clear");
            // Widest label state ("Working…") so the button never clips.
            const int w = btn_w(kGlyphCompress, L"Working…");
            lay.btn_compress = logical_rect(dpi_, inner_r - w, ty0, inner_r, ty1);
        }
    }

    lay.path_bar = logical_rect(dpi_, inner_l, 92, inner_r, 124);
    if (browse_mode())
        lay.btn_up = logical_rect(dpi_, inner_l + 4, 95, inner_l + 76, 121);

    lay.list_card = logical_rect(dpi_, inner_l, 132, inner_r, H - 92);
    lay.col_header = logical_rect(dpi_, 32, 144, W - 32, 164);
    lay.rows_area = logical_rect(dpi_, 32, 176, W - 32, H - 116);
    lay.list_hint = logical_rect(dpi_, 32, H - 112, W - 32, H - 96);

    // Slim progress band (replaces the old always-visible options card).
    lay.profile_card = logical_rect(dpi_, inner_l, H - 84, inner_r, H - 16);
    lay.options_title = logical_rect(dpi_, 32, 484, 688, 504);
    lay.progress_card = lay.profile_card;
    lay.progress_title = logical_rect(dpi_, 32, H - 76, 400, H - 56);
    lay.btn_cancel = logical_rect(dpi_, W - 112, H - 80, W - 16, H - 52);
    lay.progress_bar = logical_rect(dpi_, 32, H - 50, W - 32, H - 45);
    lay.progress_text = logical_rect(dpi_, 32, H - 38, W - 348, H - 20);
    lay.progress_file = logical_rect(dpi_, 348, H - 38, W - 32, H - 20);
    lay.status_text = logical_rect(dpi_, 32, H - 38, W - 348, H - 20);
    lay.summary_text = logical_rect(dpi_, W - 340, H - 38, W - 32, H - 20);
    return lay;
}

RECT MainWindow::row_rect(int visible_index) const
{
    const Layout lay = layout();
    const int top = rect_top_logical(lay.rows_area, dpi_) + visible_index * kRowPitch;
    return logical_rect(dpi_, 32, top, lay.rows_area.right, top + kRowHeight);
}

RECT MainWindow::row_remove_rect(int visible_index) const
{
    const Layout lay = layout();
    const int top = rect_top_logical(lay.rows_area, dpi_) + visible_index * kRowPitch;
    return logical_rect(dpi_, lay.rows_area.right - 32, top + 2,
                        lay.rows_area.right - 4, top + 30);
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
                         : static_cast<int>(items_.size());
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
    bool changed = false;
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
    }
    if (changed) {
        if (selected_index_ < 0 && !items_.empty())
            selected_index_ = 0;
        if (!output_dir_.empty()) {
            // Keep the persisted output dir; derivation falls back to it.
        }
        if (scroll_offset_ > static_cast<int>(items_.size()))
            scroll_offset_ = std::max(0, static_cast<int>(items_.size()) - 1);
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
    if (scroll_offset_ >= static_cast<int>(items_.size()) &&
        scroll_offset_ > 0)
        --scroll_offset_;
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::clear_items()
{
    items_.clear();
    selected_index_ = -1;
    scroll_offset_ = 0;
    set_status(L"List cleared.", false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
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
    browse_selected_.assign(browse_entries_.size(), 0);
    browse_anchor_ = -1;
    browse_scroll_ = 0;
    browse_prefix_.clear();
    refresh_browse_view();
    drag_armed_ = false;
    mode_ = ViewMode::Browse;
    set_status(L"Opened " + base_name(archive) + L" — " +
                   std::to_wstring(browse_entries_.size()) + L" entries.",
               false);
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

namespace {

std::wstring normalized_entry_name(std::wstring s)
{
    for (wchar_t& c : s)
        if (c == L'\\')
            c = L'/';
    return s;
}

}  // namespace

void MainWindow::refresh_browse_view()
{
    browse_view_entries_.clear();
    browse_view_names_.clear();
    browse_view_is_dir_.clear();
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
    browse_anchor_ = -1;
    refresh_browse_view();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::browse_descend(const std::wstring& segment)
{
    browse_prefix_ += segment + L"/";
    browse_scroll_ = 0;
    browse_anchor_ = -1;
    refresh_browse_view();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::close_browse()
{
    mode_ = ViewMode::Compress;
    browse_archive_.clear();
    browse_entries_.clear();
    browse_selected_.clear();
    browse_anchor_ = -1;
    browse_scroll_ = 0;
    browse_prefix_.clear();
    browse_view_entries_.clear();
    browse_view_names_.clear();
    browse_view_is_dir_.clear();
    drag_armed_ = false;
    set_status(items_.empty() ? L"Ready" : std::to_wstring(items_.size()) +
                                               L" item(s) ready.",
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
        ShellExecuteW(hwnd_, L"open", temp_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        set_status(L"Drag cancelled — extracted files opened in Explorer.", false);
    } else {
        set_status(L"Copied extracted files.", false);
    }
    if (hwnd_)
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
}

void MainWindow::save_config() const
{
    save_config_atomic(kProfileNames[profile_index_], use_zip_, output_dir_);
}

// ---- Jobs -------------------------------------------------------------------

// ---- "Add to archive" dialog (WinRAR UX, Light theme window) ----------------

// (global scope: MainWindow declares this proc a friend)
static MainWindow* g_compact_owner = nullptr;
static HWND g_compact_edit = nullptr;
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

static void dlg_compute_rects(HWND hwnd)
{
    const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    RECT client{};
    GetClientRect(hwnd, &client);
    const int cw = MulDiv(client.right - client.left, 96, dpi);
    const int ch = MulDiv(client.bottom - client.top, 96, dpi);
    auto R = [&](int l, int t, int r, int b) {
        return RECT{S(l), S(t), S(r), S(b)};
    };
    g_dlg_rc_edit = R(20, 36, cw - 20, 72);
    const int col_w = (cw - 40 - 16) / 3;
    for (int i = 0; i < 6; ++i) {
        const int x = 20 + (i % 3) * (col_w + 8);
        const int y = 112 + (i / 3) * 30;
        g_dlg_rc_fmt[i] = R(x, y, x + col_w, y + 26);
    }
    for (int i = 0; i < 5; ++i) {
        const int x = 20 + (i % 3) * (col_w + 8);
        const int y = 182 + (i / 3) * 34;
        g_dlg_rc_prof[i] = R(x, y, x + col_w, y + 26);
    }
    const int by = ch - 52;
    g_dlg_rc_cancel = R(cw - 20 - 104, by, cw - 20, by + 32);
    g_dlg_rc_ok = R(cw - 20 - 104 - 8 - 104, by, cw - 20 - 104 - 8, by + 32);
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
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        Canvas canvas;
        const Theme fallback{};
        const Theme& theme = owner ? owner->theme_ : fallback;
        if (!canvas.begin(dc, client.right - client.left, client.bottom - client.top,
                          theme.bg, dpi)) {
            EndPaint(hwnd, &ps);
            return 0;
        }
        dlg_compute_rects(hwnd);
        auto label = [&](const wchar_t* text, int x, int y, int w) {
            if (owner)
                canvas.text(owner->font_status_, text, RECT{S(x), S(y), S(x + w), S(y + 20)},
                            DT_LEFT | DT_VCENTER, theme.text);
        };
        label(L"Archive name:", 20, 14, 300);
        canvas.boxed(g_dlg_rc_edit.left, g_dlg_rc_edit.top, g_dlg_rc_edit.right,
                     g_dlg_rc_edit.bottom, S(6), theme.control,
                     blend_color(theme.border, theme.text2, 0.45));
        if (owner) {
            const int avail = (g_dlg_rc_edit.right - g_dlg_rc_edit.left) - S(16);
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
                        RECT{g_dlg_rc_edit.left + S(8), g_dlg_rc_edit.top,
                             g_dlg_rc_edit.right - S(8), g_dlg_rc_edit.bottom},
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, theme.text);
            if (g_dlg_caret_on) {
                const int caret_x = g_dlg_rc_edit.left + S(8) +
                                    canvas.text_size(owner->font_label_,
                                                     g_dlg_text.substr(
                                                         g_dlg_scroll,
                                                         static_cast<std::size_t>(g_dlg_caret) -
                                                             g_dlg_scroll))
                                        .cx;
                canvas.fill_rect(caret_x, g_dlg_rc_edit.top + S(7), caret_x + 1,
                                 g_dlg_rc_edit.bottom - S(7), theme.text);
            }
        }
        label(L"Archive format:", 20, 80, 300);
        label(L"Compression profile:", 20, 150, 300);
        auto radio = [&](const RECT& r, const wchar_t* text, bool selected) {
            const int cy = (r.top + r.bottom) / 2;
            const int cr = S(9);
            canvas.boxed(r.left, cy - cr, r.left + cr * 2, cy + cr, cr,
                         theme.card, theme.border);
            if (selected) {
                const int ir = S(4);
                canvas.round_fill(r.left + cr - ir, cy - ir, r.left + cr + ir, cy + ir,
                                  ir, theme.accent);
            }
            if (owner)
                canvas.text(owner->font_label_, text,
                            RECT{r.left + S(26), r.top, r.right, r.bottom},
                            DT_LEFT | DT_VCENTER, theme.text);
        };
        for (int i = 0; i < 6; ++i)
            radio(g_dlg_rc_fmt[i], kDlgFormatLabels[i], g_compact_fmt == i);
        static const wchar_t* const kNames[5] = {L"Store", L"Fast", L"Default",
                                                 L"Maximum", L"Ultra"};
        for (int i = 0; i < 5; ++i)
            radio(g_dlg_rc_prof[i], kNames[i], g_compact_profile_sel == i);
        POINT cursor{};
        GetCursorPos(&cursor);
        ScreenToClient(hwnd, &cursor);
        auto button = [&](const RECT& r, const wchar_t* text, bool accent) {
            const bool hover = PtInRect(&r, cursor) != FALSE;
            COLORREF fill = hover ? theme.hover : theme.control;
            if (accent)
                fill = hover ? blend_color(theme.accent,
                                           theme.dark ? RGB(255, 255, 255) : RGB(0, 0, 0),
                                           0.10)
                             : theme.accent;
            canvas.boxed(r.left, r.top, r.right, r.bottom, S(6), fill,
                         accent ? theme.accent
                                : blend_color(theme.border, theme.text2, 0.45));
            if (owner)
                canvas.text(owner->font_button_, text, r,
                            DT_CENTER | DT_VCENTER,
                            accent ? theme.on_accent : theme.text);
        };
        button(g_dlg_rc_cancel, L"Cancel", false);
        button(g_dlg_rc_ok, L"OK", true);
        canvas.end(0, 0);
        EndPaint(hwnd, &ps);
        return 0;
    }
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
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        dlg_compute_rects(hwnd);
        if (PtInRect(&g_dlg_rc_edit, pt)) {
            SetFocus(hwnd);
            if (owner) {
                const int click_x = pt.x - g_dlg_rc_edit.left - S(8);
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
        WNDCLASSW wc{};
        wc.lpfnWndProc = compress_dialog_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"LightCompressor.AddArchive";
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassW(&wc);
        registered = true;
    }
    const int dpi = GetDpiForWindow(hwnd_);
    auto S = [&](int v) { return MulDiv(v, dpi, 96); };
    RECT parent_rect{};
    GetWindowRect(hwnd_, &parent_rect);
    const int w = S(520), h = S(320);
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
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LightCompressor.AddArchive",
                               L"Add to archive",
                               WS_CAPTION | WS_SYSMENU | WS_POPUP, ox, oy, w, h, hwnd_,
                               nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) {
        g_compact_owner = nullptr;
        return false;
    }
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

void MainWindow::show_main_menu(int index, POINT pt)
{
    if (running_)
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
    };
    HMENU menu = CreatePopupMenu();
    auto item = [&](UINT id, const wchar_t* text) {
        AppendMenuW(menu, MF_STRING, id, text);
    };
    switch (index) {
    case 0:  // File
        item(kAdd, L"Add files…");
        if (browse_mode()) {
            item(kExtract, L"Extract all");
            item(kExtractTo, L"Extract to folder…");
            item(kExtractSelected, L"Extract selected");
            item(kClearClose, L"Close archive");
        } else {
            item(kExtract, L"Extract Here");
            item(kCompress, L"Compress…");
            item(kClearClose, L"Clear list");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        item(kExit, L"Exit");
        break;
    case 1:  // Commands
        if (browse_mode()) {
            item(kExtract, L"Extract all");
            item(kExtractTo, L"Extract to folder…");
            item(kExtractSelected, L"Extract selected");
        } else {
            item(kAdd, L"Add files…");
            item(kExtract, L"Extract Here");
            item(kCompress, L"Compress…");
            item(kClearClose, L"Clear list");
        }
        item(kTest, L"Test integrity");
        break;
    case 2:  // Tools
        item(kTest, L"Test integrity");
        item(kOptions, L"Options…");
        break;
    case 3:  // Options
        item(kOptions, L"Options…");
        break;
    default:  // Help
        item(kAbout, L"About LightCompressor");
        item(kShortcuts, L"Keyboard shortcuts");
        break;
    }
    // TrackPopupMenu takes SCREEN coordinates; callers pass client ones.
    POINT screen_pt = pt;
    ClientToScreen(hwnd_, &screen_pt);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTBUTTON, screen_pt.x,
                                    screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    switch (cmd) {
    case kAdd:
        if (!browse_mode())
            pick_and_add_files();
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
        if (!browse_mode() && show_compress_dialog())
            start_compress();
        break;
    case kOptions:
        show_options_dialog(hwnd_);
        break;
    case kExit:
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        break;
    case kAbout:
        MessageBoxW(hwnd_,
                    L"LightCompressor " LIGHTCOMPRESSOR_VERSION_WIDE
                    L"\r\nPortable file compression.\r\n"
                    L"Native .lcp archives (parallel chunks) plus ZIP "
                    L"compatibility; reads ZIP/TAR/GZ too.",
                    L"About LightCompressor", MB_OK | MB_ICONINFORMATION);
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
        {
            std::lock_guard<std::mutex> lock(progress_mutex_);
            progress_.fraction = update.fraction;
            progress_.done_bytes = update.done_bytes;
            progress_.total_bytes = update.total_bytes;
            progress_.phase = widen_narrow(update.phase);
            progress_.current_file = widen_narrow(update.current_file);
        }
        if (hwnd_)
            PostMessageW(hwnd_, WM_APP_PROGRESS, 0, 0);
        return !cancel_requested_.load();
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

    ProgressSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        snapshot = progress_;
    }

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
    case WM_SIZE:
        // Resizable: layout()/paint() recompute from the client rect;
        // repaint synchronously when visible (Light resize rule).
        InvalidateRect(hwnd_, nullptr, FALSE);
        if (IsWindowVisible(hwnd_))
            UpdateWindow(hwnd_);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        const UINT dpi = dpi_ > 0 ? static_cast<UINT>(dpi_) : 96;
        info->ptMinTrackSize.x = MulDiv(640, dpi, 96);
        info->ptMinTrackSize.y = MulDiv(560, dpi, 96);
        return 0;
    }
    case WM_APP_PROGRESS:
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_APP_JOB_DONE:
        on_job_done();
        return 0;
    case WM_SETTINGCHANGE:
        if (wparam == SPI_SETCLIENTAREAANIMATION || lparam == 0 ||
            (lparam && wcsstr(reinterpret_cast<const wchar_t*>(lparam), L"ImmersiveColorSet")))
            apply_theme_mode();
        return 0;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(wparam);
        if (dpi_ <= 0)
            dpi_ = 96;
        rebuild_fonts();
        auto* suggested = reinterpret_cast<RECT*>(lparam);
        if (suggested)
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        // Drag-out threshold (~6 logical px from the press point): past it,
        // the selected browse entries are extracted and offered to Explorer.
        if (drag_armed_ && !running_ && browse_mode() &&
            (GetKeyState(VK_LBUTTON) & 0x8000)) {
            const int dx = pt.x - drag_start_pt_.x;
            const int dy = pt.y - drag_start_pt_.y;
            const int threshold = S(6, dpi_);
            if (dx * dx + dy * dy >= threshold * threshold) {
                hover_pt_ = pt;
                start_drag_out();
                return 0;
            }
        }
        if (pt.x != hover_pt_.x || pt.y != hover_pt_.y) {
            hover_pt_ = pt;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        const int max_offset =
            std::max(0, active_count() - visible_row_count());
        // Wheel up scrolls toward the top; wheel down toward the end.
        active_scroll() = std::clamp(active_scroll() - delta / 120, 0, max_offset);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        drag_armed_ = false;
        return 0;
    case WM_CAPTURECHANGED:
        drag_armed_ = false;
        return 0;
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const Layout lay = layout();
        for (int i = 0; i < 5; ++i) {
            if (pt_in(lay.menu_items[i], pt)) {
                const POINT menu_pt{lay.menu_items[i].left, lay.menu_items[i].bottom};
                show_main_menu(i, menu_pt);
                return 0;
            }
        }
        if (pt_in(lay.btn_gear, pt)) {
            if (!running_)
                show_options_dialog(hwnd_);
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
            if (show_compress_dialog())
                start_compress();
            return 0;
        }
        if (browse_mode() && !browse_prefix_.empty() && pt_in(lay.btn_up, pt)) {
            browse_go_up();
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
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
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
                if (drag_armed_)
                    SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (row >= 0 && pt_in(row_remove_rect(row - scroll_offset_), pt)) {
            remove_item(row);
            return 0;
        }
        if (row >= 0) {
            selected_index_ = row;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int row = row_at(pt);
        if (!running_ && browse_mode() && row >= 0 &&
            row < static_cast<int>(browse_view_is_dir_.size()) &&
            browse_view_is_dir_[row]) {
            // WinRAR-style: double-click a folder to navigate into it.
            browse_descend(browse_view_names_[row]);
        } else if (!running_ && !browse_mode() && row >= 0 &&
                   row < static_cast<int>(items_.size()) && items_[row].is_archive)
            open_archive(items_[row].path);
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
        save_config();
        cancel_requested_ = true;
        if (worker_.joinable())
            worker_.join();
        canvas_.discard();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

// ---- Painting ---------------------------------------------------------------
// Hierarchy (LightSuite UI skill): page title 22 semibold, card titles 13
// semibold, eyebrow labels 11 semibold in secondary color, control labels
// 12 regular, values 12 semibold, hints 11 secondary, live status accent
// semibold (theme.bad on error). Surfaces: cards theme.card + theme.border
// at 8px radius; primary action accent fill; secondary controls neutral.

void MainWindow::paint(HDC target)
{
    PAINTSTRUCT ps{};
    HDC dc = target ? target : BeginPaint(hwnd_, &ps);
    if (!dc)
        return;

    RECT client{};
    GetClientRect(hwnd_, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0 || !canvas_.begin(dc, width, height, theme_.bg, dpi_)) {
        if (!target)
            EndPaint(hwnd_, &ps);
        return;
    }

    const Layout lay = layout();
    const bool busy = running_.load();
    const int radius_card = S(8, dpi_);
    const int radius_ctrl = S(8, dpi_);
    const int radius_inner = S(6, dpi_);

    // Neutral button: hover fill when enabled; disabled is a neutral pressed
    // fill with muted text (never dark text on an accent fill).
    auto neutral_button = [&](const RECT& r, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const COLORREF fill = !enabled ? theme_.pressed
                                       : (hover ? theme_.hover : theme_.control);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      enabled ? blend_color(theme_.border, theme_.text2, 0.45)
                              : theme_.border);
    };
    // Accent button (primary action / selected segment): accent + on_accent
    // text only while enabled; disabled falls back to the neutral state.
    auto accent_button = [&](const RECT& r, bool enabled, bool accent_fill) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const bool accent = enabled && accent_fill;
        COLORREF fill = theme_.control;
        if (accent)
            fill = hover ? theme_.accent_hover : theme_.accent;
        else if (!enabled)
            fill = theme_.control;
        else if (hover)
            fill = theme_.hover;
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      accent ? (hover ? theme_.accent_hover : theme_.accent)
                             : theme_.border);
    };
    // Toolbar buttons by role: primary = solid accent; entry (tinted) =
    // accent blended into the card; neutral = card with accent-tinted
    // hover. Disabled always falls back to control fill + border.
    auto toolbar_neutral_button = [&](const RECT& r, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const COLORREF fill = !enabled ? theme_.control
                                       : (hover ? theme_.hover_accent : theme_.card);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      theme_.border);
    };
    auto toolbar_tinted_button = [&](const RECT& r, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const COLORREF fill = !enabled ? theme_.control
                                       : (hover ? theme_.accent_tint_hover
                                                : theme_.accent_tint);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      theme_.border);
    };
    // Segment inside a segmented container: no own border (the container
    // draws it), selected segment accent-filled, hover subtle fill.
    auto segment_button = [&](const RECT& r, bool enabled, bool selected) {
        const bool hover = enabled && !selected && pt_in(r, hover_pt_);
        const bool accent = enabled && selected;
        COLORREF fill = theme_.control;
        if (accent)
            fill = hover ? blend_color(theme_.accent,
                                       theme_.dark ? RGB(255, 255, 255) : RGB(0, 0, 0),
                                       0.10)
                         : theme_.accent;
        else if (!enabled)
            fill = theme_.pressed;
        else if (hover)
            fill = theme_.hover;
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_inner, fill, fill);
    };
    auto control_text = [&](bool enabled, bool accent_fill) {
        if (!enabled)
            return theme_.text2;
        return accent_fill ? theme_.on_accent : theme_.text;
    };
    auto card = [&](const RECT& r) {
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_card, theme_.card,
                      theme_.border);
    };
    // Toolbar button: Fluent icon glyph + label, centered as one group.
    // Glyphs are identical in Segoe Fluent Icons and Segoe MDL2 Assets.
    static const wchar_t kGlyphAdd[] = L"\uE710";
    static const wchar_t kGlyphFolderOpen[] = L"\uE838";
    static const wchar_t kGlyphCheck[] = L"\uE73E";
    static const wchar_t kGlyphDelete[] = L"\uE74D";
    static const wchar_t kGlyphCompress[] = L"\uE8B7";
    // style: 0 = neutral, 1 = primary (solid accent), 2 = tinted entry action.
    auto toolbar_button = [&](const RECT& r, const wchar_t* glyph,
                              const std::wstring& label, bool enabled, int style) {
        if (style == 1)
            accent_button(r, enabled, true);
        else if (style == 2)
            toolbar_tinted_button(r, enabled);
        else
            toolbar_neutral_button(r, enabled);
        const COLORREF ink = control_text(enabled, style == 1);
        const int icon_w = canvas_.text_size(font_icon_, glyph).cx;
        const int label_w = canvas_.text_size(font_button_, label).cx;
        const int total = icon_w + S(8, dpi_) + label_w;
        const int start_x = r.left + (r.right - r.left - total) / 2;
        RECT icon_rect{start_x, r.top, start_x + icon_w, r.bottom};
        RECT label_rect{start_x + icon_w + S(8, dpi_), r.top, r.right, r.bottom};
        canvas_.text(font_icon_, glyph, icon_rect, DT_CENTER | DT_VCENTER, ink);
        canvas_.text(font_button_, label, label_rect, DT_LEFT | DT_VCENTER, ink);
    };

    // Menu bar (WinRAR layout: File Commands Tools Options Help).
    {
        static const wchar_t* const kMenuLabels[5] = {L"File", L"Commands", L"Tools",
                                                      L"Options", L"Help"};
        for (int i = 0; i < 5; ++i) {
            const RECT& r = lay.menu_items[i];
            if (pt_in(r, hover_pt_))
                canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, theme_.hover,
                              theme_.hover);
            canvas_.text(font_label_, kMenuLabels[i], r, DT_CENTER | DT_VCENTER,
                         theme_.text);
        }
        canvas_.fill_rect(lay.menu_items[0].left, lay.menu_items[0].bottom + S(2, dpi_),
                          lay.path_bar.right, lay.menu_items[0].bottom + S(3, dpi_),
                          theme_.border);
    }
    // Gear (Options) button: Segoe Fluent "Settings" glyph U+E713.
    {
        static const wchar_t kGlyphGear[] = L"\uE713";
        const bool gear_hover = !busy && pt_in(lay.btn_gear, hover_pt_);
        if (gear_hover)
            canvas_.boxed(lay.btn_gear.left, lay.btn_gear.top, lay.btn_gear.right,
                          lay.btn_gear.bottom, radius_ctrl, theme_.hover,
                          theme_.hover);
        canvas_.text(font_icon_, kGlyphGear, lay.btn_gear, DT_CENTER | DT_VCENTER,
                     busy ? theme_.text2 : theme_.text);
    }

    // Toolbar row: real actions only (WinRAR-style labels, Win11 styling).
    // The row morphs by mode: compress actions vs. browse actions.
    static const wchar_t kGlyphBack[] = L"\uE72B";
    static const wchar_t kGlyphExtractFolder[] = L"\uE838";
    static const wchar_t kGlyphExtractSelected[] = L"\uE8A5";
    if (browse_mode()) {
        const bool has_selection = !selected_entry_names().empty();
        toolbar_button(lay.btn_add_files, kGlyphBack, L"Close archive", !busy, 0);
        toolbar_button(lay.btn_extract, kGlyphFolderOpen, L"Extract all",
                       !busy && !browse_entries_.empty(), 1);
        toolbar_button(lay.btn_extract_to, kGlyphExtractFolder, L"Extract to folder…",
                       !busy && !browse_entries_.empty(), 0);
        toolbar_button(lay.btn_extract_selected, kGlyphExtractSelected,
                       L"Extract selected", !busy && has_selection, 0);
        toolbar_button(lay.btn_test, kGlyphCheck, L"Test",
                       !busy && !browse_archive_.empty(), 0);
    } else {
        const bool can_extract = !busy && !selected_archive_path().empty();
        const bool can_test = can_extract;
        toolbar_button(lay.btn_add_files, kGlyphAdd, L"Add files…", !busy, 2);
        toolbar_button(lay.btn_extract, kGlyphFolderOpen, L"Extract Here", can_extract,
                       0);
        toolbar_button(lay.btn_test, kGlyphCheck, L"Test", can_test, 0);
        toolbar_button(lay.btn_clear, kGlyphDelete, L"Clear",
                       !busy && !items_.empty(), 0);
        toolbar_button(lay.btn_compress, kGlyphCompress,
                       busy ? L"Working…" : L"Compress", !busy && !items_.empty(), 1);
    }

    // Path bar: read-only address field with the current target path
    // (selected/first archive when present, else the derived output archive).
    {
        canvas_.boxed(lay.path_bar.left, lay.path_bar.top, lay.path_bar.right,
                      lay.path_bar.bottom, radius_ctrl, theme_.control,
                      theme_.border);
        static const wchar_t kGlyphFolder[] = L"\uE8B7";
        RECT folder_icon = logical_rect(dpi_, 24, 92, 44, 124);
        canvas_.text(font_icon_, kGlyphFolder, folder_icon, DT_CENTER | DT_VCENTER,
                     theme_.text2);
        std::wstring path_value;
        bool path_is_placeholder = false;
        int path_text_left = 52;
        if (browse_mode()) {
            path_value = browse_archive_;
            if (!browse_prefix_.empty()) {
                // Breadcrumb: archive › folder/subfolder, plus an Up chip.
                std::wstring shown = browse_prefix_;
                for (wchar_t& c : shown)
                    if (c == L'/')
                        c = L'\\';
                while (!shown.empty() && shown.back() == L'\\')
                    shown.pop_back();
                path_value += L"  \u203A  " + shown;
                const bool up_hover = pt_in(lay.btn_up, hover_pt_);
                canvas_.boxed(lay.btn_up.left, lay.btn_up.top, lay.btn_up.right,
                              lay.btn_up.bottom, radius_ctrl,
                              up_hover ? theme_.hover : theme_.card, theme_.border);
                canvas_.text(font_button_, L"\u2039 Up", lay.btn_up,
                             DT_CENTER | DT_VCENTER, theme_.text);
                path_text_left = 100;
            }
        } else {
            path_value = selected_archive_path();
            if (path_value.empty())
                path_value = derived_archive_path();
            if (path_value.empty()) {
                path_is_placeholder = output_dir_.empty();
                path_value = output_dir_.empty()
                                 ? L"Add files or drop them here to choose a target folder"
                                 : output_dir_;
            }
        }
        const int path_right_logical = MulDiv(lay.path_bar.right, 96, dpi_) - 12;
        RECT path_text = logical_rect(dpi_, path_text_left, 92, path_right_logical, 124);
        canvas_.text(font_label_, fit_text(path_value, S(path_right_logical - path_text_left, dpi_), font_label_),
                     path_text, DT_LEFT | DT_VCENTER,
                     path_is_placeholder ? theme_.text2 : theme_.text);
    }

    // File table card: eyebrow column header, divider, contiguous rows
    // (hover fill, accent-tinted selection), per-row remove. Columns are
    // right-anchored and NAME stretches with the window width.
    card(lay.list_card);
    // Logical column anchors (dynamic width). All are derived from the
    // inner right edge so they track resizes; NAME spans the remainder.
    int name_l = 60, name_r = 300;
    int size_r = 0, size_l = 0, packed_r = 0, packed_l = 0, type_l = 0, type_r = 0,
        mod_l = 0, mod_r = 0, crc_l = 0, crc_r = 0;
    {
        const int right = lay.rows_area.right;
        if (browse_mode()) {
            crc_r = right;
            crc_l = crc_r - S(64, dpi_);
            mod_r = crc_l - S(8, dpi_);
            mod_l = mod_r - S(96, dpi_);
            type_r = mod_l - S(8, dpi_);
            type_l = type_r - S(100, dpi_);
            packed_r = type_l - S(8, dpi_);
            packed_l = packed_r - S(80, dpi_);
            size_r = packed_l - S(8, dpi_);
            size_l = size_r - S(80, dpi_);
            name_r = size_l - S(12, dpi_);
        } else {
            // Compress: remove chip 28 wide at the right edge.
            const int rem_l = right - S(32, dpi_);
            mod_r = rem_l - S(16, dpi_);
            mod_l = mod_r - S(92, dpi_);
            type_r = mod_l - S(16, dpi_);
            type_l = type_r - S(104, dpi_);
            size_r = type_l - S(16, dpi_);
            size_l = size_r - S(88, dpi_);
            name_r = size_l - S(12, dpi_);
            crc_l = crc_r = 0;
            packed_r = packed_l = 0;
        }
    }
    {
        const int hdr_top = rect_top_logical(lay.col_header, dpi_);
        auto col_text = [&](int l, int r, const wchar_t* label, bool right_align) {
            canvas_.text(font_eyebrow_, label,
                         logical_rect(dpi_, l, hdr_top, r, hdr_top + 20),
                         (right_align ? DT_RIGHT : DT_LEFT) | DT_VCENTER,
                         theme_.text2);
        };
        if (browse_mode()) {
            col_text(name_l, name_r, L"NAME", false);
            col_text(size_l, size_r, L"SIZE", true);
            col_text(packed_l, packed_r, L"PACKED", true);
            col_text(type_l, type_r, L"TYPE", false);
            col_text(mod_l, mod_r, L"MODIFIED", false);
            col_text(crc_l, crc_r, L"CRC32", true);
        } else {
            col_text(name_l, name_r, L"NAME", false);
            col_text(size_l, size_r, L"SIZE", true);
            col_text(type_l, type_r, L"TYPE", false);
            col_text(mod_l, mod_r, L"MODIFIED", false);
        }
        canvas_.fill_rect(lay.col_header.left, lay.col_header.bottom + S(2, dpi_),
                          lay.col_header.right,
                          lay.col_header.bottom + S(3, dpi_), theme_.border);
    }

    if (active_count() == 0) {
        const int mid_top = rect_top_logical(lay.rows_area, dpi_);
        const int mid_bot = mid_top + (lay.rows_area.bottom - lay.rows_area.top) * 96 /
                                        dpi_;
        const int mid = (mid_top + mid_bot) / 2;
        canvas_.text(font_icon_, L"\uE8B7",
                     logical_rect(dpi_, 32, mid - 92, lay.rows_area.right, mid - 36),
                     DT_CENTER | DT_VCENTER, theme_.text2);
        canvas_.text(font_label_,
                     browse_mode() ? L"This archive is empty"
                                   : L"Drop files or folders here",
                     logical_rect(dpi_, 32, mid - 24, lay.rows_area.right, mid),
                     DT_CENTER | DT_VCENTER, theme_.text2);
        const RECT second = logical_rect(dpi_, 32, mid + 4, lay.rows_area.right, mid + 20);
        canvas_.text(font_small_,
                     browse_mode() ? L"No entries to show."
                                   : L"Nothing here yet — or choose “Add files…” above.",
                     second, DT_CENTER | DT_VCENTER, theme_.text2);
    } else {
        static const wchar_t kGlyphDocument[] = L"\uE8A5";
        static const wchar_t kGlyphFolderRow[] = L"\uE8B7";
        const COLORREF selected_fill = blend_color(theme_.card, theme_.text2, 0.18);
        const int visible = visible_row_count();
        for (int v = 0; v < visible; ++v) {
            const int index = active_scroll() + v;
            if (index >= active_count())
                break;
            // Unified row view over the compress list or the browse entries.
            std::wstring row_name;
            std::wstring row_type;
            std::wstring row_modified;
            std::wstring row_packed;
            std::wstring row_crc;
            std::uint64_t row_size = 0;
            bool row_is_dir = false;
            bool row_selected = false;
            if (browse_mode()) {
                const int entry_index = browse_view_entries_[index];
                row_name = browse_view_names_[index];
                row_is_dir = browse_view_is_dir_[index] != 0;
                if (entry_index >= 0) {
                    const EntryItem& entry = browse_entries_[entry_index];
                    row_size = entry.size;
                    row_type = browse_type_label(entry.is_dir, entry.name);
                    row_modified = format_modified_unix(entry.modified_unix);
                    row_packed = entry.is_dir ? L"—"
                                              : format_number(entry.compressed_size);
                    row_crc = format_crc32(entry.crc32);
                    row_selected =
                        entry_index < static_cast<int>(browse_selected_.size()) &&
                        browse_selected_[entry_index] != 0;
                } else {
                    // Synthetic folder row for the current level.
                    row_type = L"File folder";
                    row_modified = L"—";
                    row_packed = L"—";
                    row_crc = L"—";
                    const std::wstring pre = browse_prefix_ + row_name + L"/";
                    for (size_t i = 0; i < browse_entries_.size() && !row_selected; ++i) {
                        if (i >= browse_selected_.size() || !browse_selected_[i])
                            continue;
                        if (normalized_entry_name(browse_entries_[i].name)
                                .rfind(pre, 0) == 0)
                            row_selected = true;
                    }
                }
            } else {
                const ListItem& item = items_[index];
                row_name = item.name;
                row_size = item.size;
                row_is_dir = item.is_dir;
                row_type = type_label(item.is_dir, item.is_archive, item.path);
                row_modified = item.modified.empty() ? L"—" : item.modified;
                row_selected = index == selected_index_;
            }
            const RECT row = row_rect(v);
            const int row_top = rect_top_logical(row, dpi_);
            const bool selected = row_selected;
            const bool hovered = !busy && pt_in(row, hover_pt_);
            if (selected)
                canvas_.fill_rect(row.left, row.top, row.right, row.bottom,
                                  selected_fill);
            else if (hovered)
                canvas_.fill_rect(row.left, row.top, row.right, row.bottom,
                                  theme_.hover);
            RECT row_icon = logical_rect(dpi_, 40, row_top, 56, row_top + kRowHeight);
            canvas_.text(font_icon_, row_is_dir ? kGlyphFolderRow : kGlyphDocument,
                         row_icon, DT_CENTER | DT_VCENTER,
                         selected ? theme_.text : theme_.text2);
            if (browse_mode()) {
                canvas_.text(font_label_,
                             fit_text(row_name, name_r - name_l, font_label_),
                             logical_rect(dpi_, name_l, row_top, name_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text);
                canvas_.text(font_label_, format_number(row_size),
                             logical_rect(dpi_, size_l, row_top, size_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER, theme_.text);
                canvas_.text(font_label_, row_packed,
                             logical_rect(dpi_, packed_l, row_top, packed_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER, theme_.text);
                canvas_.text(font_small_,
                             fit_text(row_type, type_r - type_l, font_small_),
                             logical_rect(dpi_, type_l, row_top, type_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text2);
                canvas_.text(font_small_,
                             fit_text(row_modified, mod_r - mod_l, font_small_),
                             logical_rect(dpi_, mod_l, row_top, mod_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text2);
                canvas_.text(font_small_, row_crc,
                             logical_rect(dpi_, crc_l, row_top, crc_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER, theme_.text2);
            } else {
                canvas_.text(font_label_,
                             fit_text(row_name, name_r - name_l, font_label_),
                             logical_rect(dpi_, name_l, row_top, name_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text);
                canvas_.text(font_label_, format_size(row_size),
                             logical_rect(dpi_, size_l, row_top, size_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER, theme_.text);
                canvas_.text(font_label_,
                             fit_text(row_type, type_r - type_l, font_label_),
                             logical_rect(dpi_, type_l, row_top, type_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text2);
                canvas_.text(font_label_, row_modified,
                             logical_rect(dpi_, mod_l, row_top, mod_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER, theme_.text2);
            }
            if (!browse_mode()) {
                const RECT remove = row_remove_rect(v);
                const bool remove_hover = !busy && pt_in(remove, hover_pt_);
                if (remove_hover)
                    canvas_.boxed(remove.left, remove.top, remove.right, remove.bottom,
                                  radius_inner, theme_.hover, theme_.border);
                canvas_.text(font_button_, L"×", remove, DT_CENTER | DT_VCENTER,
                             busy ? theme_.text2 : theme_.text);
            }
        }
    }
    {
        std::wstring hint;
        const int visible = visible_row_count();
        const bool more = active_count() > visible;
        if (browse_mode()) {
            hint = more ? L"Scroll for more · Double-click a folder to open it · Ctrl/Shift-click to select."
                        : L"Double-click a folder to open it · Ctrl/Shift-click to select · Drag entries out to copy them.";
        } else {
            hint = more ? L"Scroll for more items · Double-click an archive row to open it."
                        : L"Double-click an archive row to open it.";
        }
        canvas_.text(font_small_, hint, lay.list_hint, DT_LEFT | DT_VCENTER,
                     theme_.text2);
    }

    // Compression options live in the "Add to archive" dialog now
    // (WinRAR UX); this band is only the slim progress card below.

    // Progress card.
    card(lay.progress_card);
    canvas_.text(font_section_, L"Progress", lay.progress_title,
                 DT_LEFT | DT_VCENTER, theme_.text);
    ProgressSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        snapshot = progress_;
    }
    if (busy) {
        neutral_button(lay.btn_cancel, true);
        canvas_.text(font_button_, L"Cancel", lay.btn_cancel,
                     DT_CENTER | DT_VCENTER, theme_.text);
    }
    {
        const RECT& track = lay.progress_bar;
        const double fraction = std::clamp(snapshot.fraction, 0.0, 1.0);
        canvas_.round_fill(track.left, track.top, track.right, track.bottom,
                           S(3, dpi_), fraction > 0.0 ? theme_.track : theme_.border);
        if (fraction > 0.0) {
            const int fill_right =
                track.left + static_cast<int>((track.right - track.left) * fraction);
            canvas_.round_fill(track.left, track.top,
                               std::max<int>(fill_right, track.left + S(8, dpi_)),
                               track.bottom, S(4, dpi_), theme_.accent);
        }
    }
    {
        wchar_t percent[32] = {};
        const double fraction = std::clamp(snapshot.fraction, 0.0, 1.0);
        swprintf(percent, sizeof(percent) / sizeof(percent[0]), L"%d%%",
                 static_cast<int>(fraction * 100.0 + 0.5));
        std::wstring label;
        if (busy || snapshot.finished) {
            label = percent;
            if (!snapshot.phase.empty())
                label += L" — " + snapshot.phase;
            if (snapshot.total_bytes > 0) {
                label += L" (" + format_size(snapshot.done_bytes) + L" / " +
                         format_size(snapshot.total_bytes) + L")";
            }
        } else {
            label = status_text_;
        }
        canvas_.text(font_status_,
                     fit_text(label, S(560, dpi_), font_status_), lay.progress_text,
                     DT_LEFT | DT_VCENTER,
                     (!busy && status_is_error_) ? theme_.bad
                                                  : (busy || snapshot.finished
                                                         ? theme_.accent
                                                         : theme_.text2));

        std::wstring current;
        if (snapshot.finished && snapshot.ok)
            current = L"Finished.";
        else if (!snapshot.current_file.empty())
            current = fit_text(base_name(snapshot.current_file), S(340, dpi_),
                               font_small_);
        else if (active_count() == 0)
            current = browse_mode() ? L"This archive is empty."
                                    : L"Nothing to compress yet.";
        if (busy)
            canvas_.text(font_small_, current, lay.progress_file,
                         DT_RIGHT | DT_VCENTER, theme_.text2);
    }

    // Status bar summary (right, inside the progress card): live status text
    // is drawn in the progress row above; this draws the "N items · X bytes"
    // total when idle/finished.
    {
        std::uint64_t total_bytes = 0;
        std::wstring summary;
        if (browse_mode()) {
            for (const EntryItem& entry : browse_entries_)
                total_bytes += entry.size;
            summary = std::to_wstring(browse_entries_.size()) +
                      (browse_entries_.size() == 1 ? L" entry · " : L" entries · ") +
                      format_size(total_bytes);
        } else {
            for (const ListItem& item : items_)
                total_bytes += item.size;
            summary = std::to_wstring(items_.size()) +
                      (items_.size() == 1 ? L" item · " : L" items · ") +
                      format_size(total_bytes);
        }
        if (!busy)
            canvas_.text(font_small_, summary, lay.summary_text,
                         DT_RIGHT | DT_VCENTER, theme_.text2);
    }
    (void)width;

    canvas_.end(0, 0);
    if (!target)
        EndPaint(hwnd_, &ps);
}
