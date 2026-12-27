// SPDX-License-Identifier: MIT
#include "main_window.h"

#include <algorithm>
#include <chrono>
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
                          const std::wstring& output_dir)
{
    const std::wstring dir = config_dir_path();
    if (dir.empty())
        return;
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
// DEV sandbox: the same folder name is created inside the injected sandbox
// root instead; no root => empty (fail closed, nothing extracted).
std::wstring make_drag_temp_dir()
{
    wchar_t sub[96];
    swprintf(sub, sizeof(sub) / sizeof(sub[0]), L"LightCompressorDrag\\%lu-%llu",
             static_cast<unsigned long>(GetCurrentProcessId()),
             static_cast<unsigned long long>(GetTickCount64()));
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
    dpi_ = GetDpiForSystem();
    if (dpi_ <= 0)
        dpi_ = 96;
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

    const int width = S(kLogicalWidth, dpi_);
    const int height = S(kLogicalHeight, dpi_);
    // Resizable like WinRAR: maximize + size grip; the layout recomputes
    // from the client rect on every WM_SIZE/paint.
    DWORD style = WS_OVERLAPPEDWINDOW | WS_SYSMENU;
    RECT window_rect{0, 0, width, height};
    AdjustWindowRectEx(&window_rect, style, FALSE, 0);

    const std::wstring title = std::wstring(L"LightCompressor v") +
                               LIGHTCOMPRESSOR_VERSION_WIDE + lc_title_suffix();
    hwnd_ = CreateWindowExW(0, lc_main_window_class_name(), title.c_str(), style,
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

    // Explorer-style: the Up chip sits OUTSIDE/left of the pill address
    // bar (neutral toolbar button), with an 8px gap; the pill starts after
    // it so segments can never slide under the chip.
    const bool show_up = (browse_mode() && !browse_prefix_.empty()) ||
                         (!browse_mode() && !folder_at_root());
    if (show_up)
        lay.btn_up = logical_rect(dpi_, inner_l, 95, inner_l + 72, 121);
    lay.path_bar = logical_rect(dpi_, inner_l + (show_up ? 80 : 0), 92, inner_r, 124);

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
    const int right = MulDiv(lay.rows_area.right, 96, dpi_);
    return logical_rect(dpi_, 32, top, right, top + kRowHeight);
}

RECT MainWindow::row_remove_rect(int visible_index) const
{
    const Layout lay = layout();
    const int top = rect_top_logical(lay.rows_area, dpi_) + visible_index * kRowPitch;
    const int right = MulDiv(lay.rows_area.right, 96, dpi_);
    return logical_rect(dpi_, right - 32, top + 2, right - 4, top + 30);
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
    if (!folder_at_root()) {
        FolderRow up;
        up.kind = FolderRowKind::Up;
        up.name = L"..";
        up.path = parent_dir(current_dir_);
        folder_rows_.push_back(std::move(up));
    }
    folder_rows_.insert(folder_rows_.end(), dirs.begin(), dirs.end());
    folder_rows_.insert(folder_rows_.end(), rest.begin(), rest.end());
    // Row indexes change meaning across a rebuild (navigation/sort), so the
    // selection set is rebuilt empty rather than pointing at wrong rows.
    folder_selected_flags_.assign(folder_rows_.size(), 0);
    folder_anchor_ = -1;
    if (folder_selected_ >= static_cast<int>(folder_rows_.size()))
        folder_selected_ = folder_rows_.empty() ? -1
                                                : static_cast<int>(folder_rows_.size()) - 1;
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
    const int v = row - active_scroll();
    const int row_top = rect_top_logical(row_rect(v), dpi_);
    return logical_rect(dpi_, 36, row_top + (kRowHeight - 18) / 2, 54,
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
        ShellExecuteW(hwnd_, L"open", r.path.c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
}

void MainWindow::browse_activate_row(int row)
{
    if (row < 0 || row >= static_cast<int>(browse_view_entries_.size()))
        return;
    if (browse_view_is_dir_[row]) {
        browse_descend(browse_view_names_[row]);
        return;
    }
    // View: temp-extract this entry alone and open it, preserving the
    // caller's multi-selection around the temporary single selection.
    const std::vector<char> before = browse_selected_;
    browse_select_only(row);
    std::vector<std::wstring> tops;
    const bool ok = extract_selected_to_temp(tops);
    browse_selected_ = before;
    if (!ok) {
        set_status(L"Could not extract this entry to view.", true);
    } else {
        for (const std::wstring& p : tops)
            ShellExecuteW(hwnd_, L"open", p.c_str(), nullptr, nullptr,
                          SW_SHOWNORMAL);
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
        seg.rect = logical_rect(dpi, x, 92, x + MulDiv(w, 96, dpi), 124);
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
    drag_armed_ = false;
    drag_select_active_ = false;
    drag_select_add_ = false;
    drag_select_anchor_ = -1;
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
        ShellExecuteW(hwnd_, L"open", temp_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        set_status(L"Drag cancelled — extracted files opened in Explorer.", false);
    } else {
        set_status(L"Copied extracted files.", false);
    }
    if (hwnd_)
        InvalidateRect(hwnd_, nullptr, FALSE);
}

namespace {

struct CtxItemData {
    std::wstring label;
    std::wstring accel;
    bool checked = false;
};

} // namespace

bool MainWindow::extract_selected_to_temp(std::vector<std::wstring>& top_paths)
{
    top_paths.clear();
    if (!browse_mode() || browse_archive_.empty())
        return false;
    const std::vector<std::wstring> names = selected_entry_names();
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
                ShellExecuteW(hwnd_, L"open", r.path.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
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
        std::vector<std::wstring> tops;
        if (!extract_selected_to_temp(tops)) {
            set_status(L"Select an entry to view.", true);
        } else {
            for (const std::wstring& p : tops)
                ShellExecuteW(hwnd_, L"open", p.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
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
                ShellExecuteW(hwnd_, L"open", copy.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
                return;
            }
        }
        ShellExecuteW(hwnd_, L"open", r.path.c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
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

    std::deque<CtxItemData> datas;
    HMENU menu = CreatePopupMenu();
    auto append_item = [&](HMENU parent, UINT id, const wchar_t* label,
                           const wchar_t* accel, bool enabled, bool checked) {
        datas.push_back(CtxItemData{label, accel, checked});
        const UINT flags = MF_OWNERDRAW | (enabled ? MF_ENABLED : MF_GRAYED) |
                           (checked ? MF_CHECKED : 0);
        AppendMenuW(parent, flags, id, reinterpret_cast<LPCWSTR>(&datas.back()));
    };

    append_item(menu, kRun, L"Run", L"", browse ? has_sel : has_row, false);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    append_item(menu, kSelectAll, L"Select all", L"Ctrl+A",
                browse ? !browse_entries_.empty() : !folder_rows_.empty(), false);
    append_item(menu, kCopyFiles, L"Copy files to clipboard", L"Ctrl+C", has_sel, false);
    append_item(menu, kCopyNames, L"Copy full names to clipboard", L"",
                browse ? (has_sel || !browse_view_entries_.empty())
                       : (has_sel || !items_.empty()),
                false);
    append_item(menu, kAddArchive, L"Add files to archive", L"Alt+A",
                !browse && (has_sel || !items_.empty()), false);
    append_item(menu, kDelete, L"Delete files", L"Del", browse ? has_sel : staged_sel,
                false);
    append_item(menu, kView, L"View file", L"Alt+V", browse ? has_sel : has_row, false);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    // Deferred to a later round (explicitly not in this scope):
    // Create a new folder, Rename, and the View as submenu.

    HMENU sort_menu = CreatePopupMenu();
    append_item(sort_menu, kSortName, L"Name", L"", !browse,
                sort_key_ == SortKey::Name);
    append_item(sort_menu, kSortSize, L"Size", L"", !browse,
                sort_key_ == SortKey::Size);
    append_item(sort_menu, kSortDate, L"Date", L"", !browse,
                sort_key_ == SortKey::Date);
    append_item(sort_menu, kSortType, L"Type", L"", !browse,
                sort_key_ == SortKey::Type);
    AppendMenuW(sort_menu, MF_SEPARATOR, 0, nullptr);
    append_item(sort_menu, kSortAsc, L"Ascending", L"", !browse, sort_ascending_);
    datas.push_back(CtxItemData{L"Sort by", L"", false});
    AppendMenuW(menu, MF_POPUP | MF_OWNERDRAW,
                reinterpret_cast<UINT_PTR>(sort_menu),
                reinterpret_cast<LPCWSTR>(&datas.back()));

    POINT screen_pt = pt;
    ClientToScreen(hwnd_, &screen_pt);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTBUTTON | TPM_RIGHTBUTTON,
                                    screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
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
            if (accent) {
                const bool pressed =
                    hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
                fill = pressed ? theme.accent_pressed
                               : (hover ? theme.accent_hover : theme.accent);
            }
            canvas.boxed(r.left, r.top, r.right, r.bottom, accent ? S(5) : S(6), fill,
                         accent ? fill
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
    case WM_SETTINGCHANGE:
        if (g_compact_owner) {
            g_compact_owner->apply_theme_mode();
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
        wc.lpszClassName = lc_add_archive_class_name();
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
    // Same owner-draw path as the context menu (regular Segoe UI, 32px
    // items, neutral hover) so every popup reads as one native menu.
    std::deque<CtxItemData> datas;
    HMENU menu = CreatePopupMenu();
    auto item = [&](UINT id, const wchar_t* text) {
        datas.push_back(CtxItemData{text, L"", false});
        AppendMenuW(menu, MF_OWNERDRAW | MF_ENABLED, id,
                    reinterpret_cast<LPCWSTR>(&datas.back()));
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
    open_menu_ = index;
    InvalidateRect(hwnd_, nullptr, FALSE);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTBUTTON, screen_pt.x,
                                    screen_pt.y, 0, hwnd_, nullptr);
    open_menu_ = -1;
    DestroyMenu(menu);
    if (IsWindow(hwnd_))
        InvalidateRect(hwnd_, nullptr, FALSE);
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
    case WM_DPICHANGED: {
        dpi_ = HIWORD(wparam);
        if (dpi_ <= 0)
            dpi_ = 96;
        clear_icon_cache();  // cached small icons are sized for the old DPI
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
        const int max_offset =
            std::max(0, active_count() - visible_row_count());
        // Wheel up scrolls toward the top; wheel down toward the end.
        active_scroll() = std::clamp(active_scroll() - delta / 120, 0, max_offset);
        hover_row_ = (!running_ && hover_pt_.x >= 0 && pt_in(layout().rows_area, hover_pt_))
                         ? row_at(hover_pt_)
                         : -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        drag_armed_ = false;
        drag_select_active_ = false;
        return 0;
    case WM_CAPTURECHANGED:
        drag_armed_ = false;
        drag_select_active_ = false;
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
                    navigate_folder(seg.target);
                    return 0;
                }
            }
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
    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
        if (mis->CtlType == ODT_MENU) {
            auto* data = reinterpret_cast<CtxItemData*>(mis->itemData);
            if (data) {
                // Modern native menu metrics: 32px item height, a reserved
                // 28px icon/check gutter plus 12px text padding (40px to the
                // label), accelerator gap, and 16px right padding. The
                // gutter is always reserved so labels stay aligned.
                int w = S(40, dpi_) + text_measure(font_label_, data->label).cx +
                        S(16, dpi_);
                if (!data->accel.empty())
                    w += S(32, dpi_) + text_measure(font_label_, data->accel).cx;
                mis->itemWidth = static_cast<UINT>(w);
                mis->itemHeight = static_cast<UINT>(S(32, dpi_));
            } else {
                mis->itemWidth = static_cast<UINT>(S(220, dpi_));
                mis->itemHeight = static_cast<UINT>(S(9, dpi_));
            }
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lparam);
        if (dis->CtlType != ODT_MENU)
            break;
        auto* data = reinterpret_cast<CtxItemData*>(dis->itemData);
        const bool selected = (dis->itemState & ODS_SELECTED) != 0;
        const bool disabled = (dis->itemState & ODS_DISABLED) != 0 ||
                              (dis->itemState & ODS_GRAYED) != 0;
        HDC dc = dis->hDC;
        RECT rc = dis->rcItem;
        // Native popup look: card at rest, NEUTRAL solid hover when selected
        // (theme.hover grey — never an accent wash, which reads as dated
        // beige with a brown system accent). Only the item rect is painted;
        // the real popup window frame supplies rounding + shadow.
        HBRUSH brush = CreateSolidBrush(selected && !disabled ? theme_.hover
                                                              : theme_.card);
        if (brush) {
            FillRect(dc, &rc, brush);
            DeleteObject(brush);
        }
        if (!data) {
            // Separator: thin centered rule inside the item rect.
            HBRUSH sep = CreateSolidBrush(theme_.border);
            if (sep) {
                RECT line{rc.left + S(12, dpi_), rc.top + (rc.bottom - rc.top) / 2,
                          rc.right - S(12, dpi_),
                          rc.top + (rc.bottom - rc.top) / 2 + 1};
                FillRect(dc, &line, sep);
                DeleteObject(sep);
            }
            return TRUE;
        }
        if (data) {
            // Segoe UI regular 12 (the GDI equivalent of the font_label_
            // token; menu text is never semibold/bold).
            HFONT font = CreateFontW(-S(12, dpi_), 0, 0, 0, 400, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                     DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            HFONT old_font = font ? static_cast<HFONT>(SelectObject(dc, font)) : nullptr;
            const COLORREF old_color =
                SetTextColor(dc, disabled ? theme_.text2 : theme_.text);
            SetBkMode(dc, TRANSPARENT);
            if (data->checked) {
                // Check glyph centered in the reserved 28px gutter.
                RECT check_rc{rc.left + S(6, dpi_), rc.top, rc.left + S(22, dpi_),
                              rc.bottom};
                DrawTextW(dc, L"\u2713", 1, &check_rc,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            RECT label_rc{rc.left + S(40, dpi_), rc.top,
                          rc.right - S(16, dpi_), rc.bottom};
            DrawTextW(dc, data->label.c_str(), -1, &label_rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            if (!data->accel.empty()) {
                SetTextColor(dc, theme_.text2);
                RECT accel_rc{rc.left, rc.top, rc.right - S(16, dpi_), rc.bottom};
                DrawTextW(dc, data->accel.c_str(), -1, &accel_rc,
                          DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                SetTextColor(dc, disabled ? theme_.text2 : theme_.text);
            }
            SetTextColor(dc, old_color);
            if (old_font)
                SelectObject(dc, old_font);
            if (font)
                DeleteObject(font);
        }
        return TRUE;
    }
    case WM_RBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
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
    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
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
    int width = client.right - client.left;
    int height = client.bottom - client.top;
    // Windowless render seam (tests only): paint(target) with no HWND falls
    // back to the logical client size, mirroring layout(). Production paths
    // always have an HWND, so this never triggers there.
    if ((width <= 0 || height <= 0) && target && !hwnd_) {
        width = S(kLogicalWidth, dpi_);
        height = S(kLogicalHeight, dpi_);
    }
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
    // Accent button (primary action): SOLID system accent only — rest =
    // accent, hover = accent_hover, pressed (button down on it) =
    // accent_pressed, all flat with ~5px logical corners. Disabled falls
    // back to the neutral control fill + border (never a tint).
    auto accent_button = [&](const RECT& r, bool enabled, bool accent_fill) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const bool pressed =
            hover && (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
        const bool accent = enabled && accent_fill;
        COLORREF fill = theme_.control;
        if (accent)
            fill = pressed ? theme_.accent_pressed
                           : (hover ? theme_.accent_hover : theme_.accent);
        else if (!enabled)
            fill = theme_.control;
        else if (hover)
            fill = theme_.hover;
        canvas_.boxed(r.left, r.top, r.right, r.bottom, S(5, dpi_), fill,
                      accent ? fill : theme_.border);
    };
    // Toolbar buttons by role: primary (style 1 and the left entry action,
    // style 2) = solid system accent; neutral = card with neutral solid
    // hover. Disabled always falls back to control fill + border.
    auto toolbar_neutral_button = [&](const RECT& r, bool enabled) {
        const bool hover = enabled && pt_in(r, hover_pt_);
        const COLORREF fill = !enabled ? theme_.control
                                       : (hover ? theme_.hover : theme_.card);
        canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl, fill,
                      theme_.border);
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
    // style: 0 = neutral, 1 = primary (solid accent, right), 2 = entry
    // action (solid accent at the left). Primary labels are semibold
    // (font_button_); neutral toolbar labels are regular (font_label_).
    auto toolbar_button = [&](const RECT& r, const wchar_t* glyph,
                              const std::wstring& label, bool enabled, int style) {
        const bool primary = style == 1 || style == 2;
        if (primary)
            accent_button(r, enabled, true);
        else
            toolbar_neutral_button(r, enabled);
        const COLORREF ink = control_text(enabled, primary);
        const UiFont& label_font = primary ? font_button_ : font_label_;
        const int icon_w = canvas_.text_size(font_icon_, glyph).cx;
        const int label_w = canvas_.text_size(label_font, label).cx;
        const int total = icon_w + S(8, dpi_) + label_w;
        const int start_x = r.left + (r.right - r.left - total) / 2;
        RECT icon_rect{start_x, r.top, start_x + icon_w, r.bottom};
        RECT label_rect{start_x + icon_w + S(8, dpi_), r.top, r.right, r.bottom};
        canvas_.text(font_icon_, glyph, icon_rect, DT_CENTER | DT_VCENTER, ink);
        canvas_.text(label_font, label, label_rect, DT_LEFT | DT_VCENTER, ink);
    };

    // Menu bar (WinRAR layout: File Commands Tools Options Help).
    {
        static const wchar_t* const kMenuLabels[5] = {L"File", L"Commands", L"Tools",
                                                      L"Options", L"Help"};
        for (int i = 0; i < 5; ++i) {
            const RECT& r = lay.menu_items[i];
            // Neutral solid hover/open fill (same token for both states).
            if (i == open_menu_ || pt_in(r, hover_pt_))
                canvas_.boxed(r.left, r.top, r.right, r.bottom, radius_ctrl,
                              theme_.hover, theme_.hover);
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
                       busy ? L"Working…" : L"Compress",
                       !busy && (!items_.empty() || folder_has_selection()), 1);
    }

    // Path bar: read-only address field with the current target path
    // (selected/first archive when present, else the derived output archive).
    {
        canvas_.boxed(lay.path_bar.left, lay.path_bar.top, lay.path_bar.right,
                      lay.path_bar.bottom, radius_ctrl, theme_.control,
                      theme_.border);
        static const wchar_t kGlyphFolder[] = L"\uE8B7";
        const int pill_l = MulDiv(lay.path_bar.left, 96, dpi_);
        RECT folder_icon = logical_rect(dpi_, pill_l + 8, 92, pill_l + 28, 124);
        canvas_.text(font_icon_, kGlyphFolder, folder_icon, DT_CENTER | DT_VCENTER,
                     theme_.text2);
        std::wstring path_value;
        bool path_is_placeholder = false;
        int path_text_left = MulDiv(lay.path_bar.left, 96, dpi_) + 36;
        // Up chip: neutral secondary-button look (card + border, neutral
        // hover), real Segoe Fluent "Up" arrow U+E74A + label, centered as
        // one group. Falls back to a chevron + label if the glyph is absent.
        auto draw_up_chip = [&]() {
            static const wchar_t kGlyphUp[] = L"\uE74A";
            const bool up_hover = !busy && pt_in(lay.btn_up, hover_pt_);
            canvas_.boxed(lay.btn_up.left, lay.btn_up.top, lay.btn_up.right,
                          lay.btn_up.bottom, radius_ctrl,
                          up_hover ? theme_.hover : theme_.card, theme_.border);
            const COLORREF ink = busy ? theme_.text2 : theme_.text;
            const int icon_w = canvas_.text_size(font_icon_, kGlyphUp).cx;
            const int label_w = canvas_.text_size(font_label_, L"Up").cx;
            if (icon_w > 0) {
                const int total = icon_w + S(8, dpi_) + label_w;
                const int start_x =
                    lay.btn_up.left + (lay.btn_up.right - lay.btn_up.left - total) / 2;
                canvas_.text(font_icon_, kGlyphUp,
                             RECT{start_x, lay.btn_up.top, start_x + icon_w,
                                  lay.btn_up.bottom},
                             DT_CENTER | DT_VCENTER, ink);
                canvas_.text(font_label_, L"Up",
                             RECT{start_x + icon_w + S(8, dpi_), lay.btn_up.top,
                                  lay.btn_up.right, lay.btn_up.bottom},
                             DT_LEFT | DT_VCENTER, ink);
            } else {
                canvas_.text(font_button_, L"\u2039 Up", lay.btn_up,
                             DT_CENTER | DT_VCENTER, ink);
            }
        };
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
                draw_up_chip();
                path_text_left = pill_l + 36;
            }
        } else {
            // Folder breadcrumb: clickable cumulative segments + Up chip.
            const bool show_up = lay.btn_up.right > lay.btn_up.left;
            if (show_up) {
                draw_up_chip();
                // Fallback path text starts inside the pill, exactly where
                // path_segments() starts its first segment.
                path_text_left = pill_l + 36;
            }
            const std::vector<PathSegment> segs = path_segments();
            bool fits = !segs.empty();
            for (const PathSegment& seg : segs) {
                if (seg.rect.right > lay.path_bar.right - S(12, dpi_))
                    fits = false;
                if (fits && pt_in(seg.rect, hover_pt_))
                    canvas_.boxed(seg.rect.left, seg.rect.top + S(4, dpi_),
                                  seg.rect.right, seg.rect.bottom - S(4, dpi_),
                                  radius_inner, theme_.hover, theme_.hover);
                if (fits)
                    canvas_.text(font_label_, seg.label, seg.rect,
                                 DT_LEFT | DT_VCENTER, theme_.text);
            }
            if (fits) {
                // "›" separators BETWEEN segments, in the secondary color
                // (segment labels themselves carry no trailing backslash).
                for (size_t s = 1; s < segs.size(); ++s) {
                    const RECT gap{segs[s - 1].rect.right, segs[s].rect.top,
                                   segs[s].rect.left, segs[s].rect.bottom};
                    if (gap.right > gap.left)
                        canvas_.text(font_label_, L"\u203A", gap,
                                     DT_CENTER | DT_VCENTER, theme_.text2);
                }
            }
            if (fits) {
                path_value.clear();  // segments already drawn
            } else {
                path_value = current_dir_;
                path_is_placeholder = current_dir_.empty();
                if (path_value.empty())
                    path_value = L"Add files or drop them here to choose a target folder";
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
    int name_l = 82, name_r = 300;  // checkbox 36..54 + icon 60..76 + 6 gap
    int size_r = 0, size_l = 0, packed_r = 0, packed_l = 0, type_l = 0, type_r = 0,
        mod_l = 0, mod_r = 0, crc_l = 0, crc_r = 0;
    const int rows_right = MulDiv(lay.rows_area.right, 96, dpi_);
    {
        const int right = rows_right;
        if (browse_mode()) {
            crc_r = right - S(12, dpi_);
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
        // Neutral solid header band (theme control surface) behind the
        // column labels; the divider below stays a subtle border line.
        canvas_.fill_rect(lay.col_header.left, lay.col_header.top,
                          lay.col_header.right, lay.col_header.bottom,
                          theme_.control);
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
                     logical_rect(dpi_, 32, mid - 92, rows_right, mid - 36),
                     DT_CENTER | DT_VCENTER, theme_.text2);
        canvas_.text(font_label_,
                     browse_mode() ? L"This archive is empty"
                                   : L"This folder is empty",
                     logical_rect(dpi_, 32, mid - 24, rows_right, mid),
                     DT_CENTER | DT_VCENTER, theme_.text2);
        const RECT second = logical_rect(dpi_, 32, mid + 4, rows_right, mid + 20);
        canvas_.text(font_small_,
                     browse_mode() ? L"No entries to show."
                                   : L"Drop files here, or use the up arrow to go back.",
                     second, DT_CENTER | DT_VCENTER, theme_.text2);
    } else {
        static const wchar_t kGlyphDocument[] = L"\uE8A5";
        static const wchar_t kGlyphFolderRow[] = L"\uE8B7";
        // Native selection: solid system highlight while focused (with
        // highlight text); a lighter solid with normal text when unfocused.
        const COLORREF selected_fill =
            has_focus_ ? GetSysColor(COLOR_HIGHLIGHT)
                       : (theme_.dark ? blend_color(theme_.card, theme_.text2, 0.30)
                                      : GetSysColor(COLOR_BTNFACE));
        const COLORREF selected_text =
            has_focus_ ? GetSysColor(COLOR_HIGHLIGHTTEXT) : theme_.text;
        const COLORREF selected_text2 =
            has_focus_ ? GetSysColor(COLOR_HIGHLIGHTTEXT) : theme_.text2;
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
            bool row_staged = false;
            bool row_is_up = false;
            std::wstring row_icon_name;   // extension source for browse entries
            std::wstring row_icon_path;   // real path for on-disk rows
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
                // Selection fill is selection only; staged state is carried
                // by the checkbox, never by tinting the whole row.
                row_selected = folder_row_selected(index);
                row_icon_path = item.path;
                row_icon_name = item.name;
            }
            const RECT row = row_rect(v);
            const int row_top = rect_top_logical(row, dpi_);
            const bool selected = row_selected;
            const bool hovered = !busy && !selected && index == hover_row_;
            if (selected)
                canvas_.fill_rect(row.left, row.top, row.right, row.bottom,
                                  selected_fill);
            else if (hovered)
                canvas_.fill_rect(row.left, row.top, row.right, row.bottom,
                                  theme_.hover);
            // Native file-type icon in its own 16px slot (60..76), after the
            // 18px staging checkbox (36..54) in folder view.
            RECT row_icon = logical_rect(dpi_, 60, row_top, 76, row_top + kRowHeight);
            const bool icon_is_dir = row_is_dir || row_is_up || row_name == L"..";
            const HICON row_hicon =
                browse_mode() ? icon_for_name(row_icon_name, icon_is_dir)
                              : icon_for_path(row_icon_path, icon_is_dir);
            if (row_hicon) {
                const int isz = S(16, dpi_);
                DrawIconEx(canvas_.dc(),
                           row_icon.left + (row_icon.right - row_icon.left - isz) / 2,
                           row.top + (row.bottom - row.top - isz) / 2, row_hicon,
                           isz, isz, 0, nullptr, DI_NORMAL);
                canvas_.sync_gdi();
            } else {
                canvas_.text(font_icon_,
                             icon_is_dir ? kGlyphFolderRow : kGlyphDocument,
                             row_icon, DT_CENTER | DT_VCENTER,
                             selected ? selected_text : theme_.text2);
            }
            if (browse_mode()) {
                canvas_.text(font_label_,
                             fit_text(row_name, name_r - name_l, font_label_),
                             logical_rect(dpi_, name_l, row_top, name_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text : theme_.text);
                canvas_.text(font_label_, format_number(row_size),
                             logical_rect(dpi_, size_l, row_top, size_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER,
                             selected ? selected_text : theme_.text);
                canvas_.text(font_label_, row_packed,
                             logical_rect(dpi_, packed_l, row_top, packed_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER,
                             selected ? selected_text : theme_.text);
                canvas_.text(font_small_,
                             fit_text(row_type, type_r - type_l, font_small_),
                             logical_rect(dpi_, type_l, row_top, type_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text2 : theme_.text2);
                canvas_.text(font_small_,
                             fit_text(row_modified, mod_r - mod_l, font_small_),
                             logical_rect(dpi_, mod_l, row_top, mod_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text2 : theme_.text2);
                canvas_.text(font_small_, row_crc,
                             logical_rect(dpi_, crc_l, row_top, crc_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER,
                             selected ? selected_text2 : theme_.text2);
            } else {
                if (row_is_up) {
                    // Parent-folder icon above normally covers this slot;
                    // the ".." glyph is only the no-icon fallback.
                    if (!row_hicon)
                        canvas_.text(font_button_, L"..", row_icon,
                                     DT_CENTER | DT_VCENTER, theme_.text);
                } else {
                    // Staging checkbox in the icon slot (solid accent when in).
                    const RECT box = logical_rect(
                        dpi_, 36, row_top + (kRowHeight - 18) / 2, 54,
                        row_top + (kRowHeight + 18) / 2);
                    if (row_staged) {
                        canvas_.boxed(box.left, box.top, box.right, box.bottom,
                                      MulDiv(4, dpi_, 96), theme_.accent, theme_.accent);
                        canvas_.text(font_icon_, L"\uE73E", box,
                                     DT_CENTER | DT_VCENTER, theme_.on_accent);
                    } else if (selected && has_focus_) {
                        // On the focused selection the empty box must blend
                        // into the highlight (highlight-text edge), not float
                        // as a white square.
                        canvas_.boxed(box.left, box.top, box.right, box.bottom,
                                      MulDiv(4, dpi_, 96), selected_fill, selected_text);
                    } else {
                        canvas_.boxed(box.left, box.top, box.right, box.bottom,
                                      MulDiv(4, dpi_, 96), theme_.control, theme_.border);
                    }
                }
                canvas_.text(font_label_,
                             fit_text(row_name, name_r - name_l, font_label_),
                             logical_rect(dpi_, name_l, row_top, name_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text : theme_.text);
                canvas_.text(font_label_,
                             (row_is_dir || row_is_up) ? std::wstring(L"—")
                                                      : format_size(row_size),
                             logical_rect(dpi_, size_l, row_top, size_r,
                                          row_top + kRowHeight),
                             DT_RIGHT | DT_VCENTER,
                             selected ? selected_text : theme_.text);
                canvas_.text(font_label_,
                             fit_text(row_type, type_r - type_l, font_label_),
                             logical_rect(dpi_, type_l, row_top, type_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text2 : theme_.text2);
                canvas_.text(font_label_, row_modified,
                             logical_rect(dpi_, mod_l, row_top, mod_r,
                                          row_top + kRowHeight),
                             DT_LEFT | DT_VCENTER,
                             selected ? selected_text2 : theme_.text2);
            }
            if (!browse_mode() && row_staged) {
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
    // Rubber-band selection outline (row-extend selection happens in
    // WM_MOUSEMOVE; the band itself is the outline only — the owner-drawn
    // Canvas has no alpha-composited fill pass, so a translucent Explorer
    // fill is deferred to avoid obscuring row text during the drag).
    if (drag_select_active_ && hover_pt_.x >= 0) {
        const int bl = std::max({std::min(drag_start_pt_.x, hover_pt_.x),
                                 lay.rows_area.left});
        const int br = std::min({std::max(drag_start_pt_.x, hover_pt_.x),
                                 lay.rows_area.right});
        const int bt = std::max({std::min(drag_start_pt_.y, hover_pt_.y),
                                 lay.rows_area.top});
        const int bb = std::min({std::max(drag_start_pt_.y, hover_pt_.y),
                                 lay.rows_area.bottom});
        if (br > bl + S(2, dpi_) && bb > bt + S(2, dpi_)) {
            const int t = std::max(1, S(1, dpi_));
            canvas_.fill_rect(bl, bt, br, bt + t, theme_.accent);
            canvas_.fill_rect(bl, bb - t, br, bb, theme_.accent);
            canvas_.fill_rect(bl, bt, bl + t, bb, theme_.accent);
            canvas_.fill_rect(br - t, bt, br, bb, theme_.accent);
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
            hint = more ? L"Scroll for more · Click to select · Tick the checkbox to stage · Double-click to open."
                        : L"Click to select · Tick the checkbox to stage · Double-click a folder or archive to open it.";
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
        // Win11 progress: thin (~5px logical) solid neutral track, flat
        // solid system-accent fill, rounded ends. No stripes/gradient.
        canvas_.round_fill(track.left, track.top, track.right, track.bottom,
                           S(3, dpi_), theme_.border);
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
        if (busy) {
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
                                                  : theme_.text2);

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
        } else if (!items_.empty()) {
            for (const ListItem& item : items_)
                total_bytes += item.size;
            summary = std::to_wstring(items_.size()) +
                      (items_.size() == 1 ? L" item staged · " : L" items staged · ") +
                      format_size(total_bytes);
        } else {
            summary = folder_summary_text();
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
