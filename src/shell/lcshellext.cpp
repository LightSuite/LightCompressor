// LightCompressor shell extension - lcshellext.dll
//
// Tiny in-process COM server loaded by Explorer. It implements only
// IExplorerCommand (+ IInitializeCommand) and does exactly one thing in
// Invoke: launch LightCompressor.exe with the documented CLI contract.
// No compression, codec or core code ever loads into Explorer.
//
// Fixed CLSID (used by the sparse package manifest and by setup):
//   {969644E8-1059-40CD-AB05-3AFE777D855D}
//
// CLI contract emitted here (see docs/shell-integration.md):
//   LightCompressor.exe open    <archive>
//   LightCompressor.exe add     [--list <file>] <paths...>
//   LightCompressor.exe c2lcp   [--list <file>] <paths...>
//   LightCompressor.exe c2zip   [--list <file>] <paths...>
//   LightCompressor.exe extract [--to <dir>] <archive> [--here]
// When the quoted command line would exceed ~8000 characters, the selected
// paths are written (one per line, UTF-8) to
// %LOCALAPPDATA%\LightCompressor\shellsel.txt and passed as --list <file>
// (app-side CLI must accept --list; the file argument replaces <paths...>).

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <shellapi.h>
#include <shlobj.h>
#include <initguid.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace {

// The MinGW-w64 header declares IInitializeCommand with a (name, property
// bag) signature; the ExplorerCommand interface actually used by Explorer
// is Initialize(IShellItemArray*) under the same IID
// {85075ACF-231F-40EA-9610-D26B7B58F638}. Define the real shape locally so
// the vtable slot Explorer calls matches. One method after IUnknown, so
// the layout is identical either way.
MIDL_INTERFACE("85075acf-231f-40ea-9610-d26b7b58f638")
ILightCompressorInitializeCommand : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Initialize(IShellItemArray* psiItemArray) = 0;
};

class ExplorerCommandEnum;
// {969644E8-1059-40CD-AB05-3AFE777D855D}
const GUID kClsidLightCompressorShell = {
    0x969644e8, 0x1059, 0x40cd, {0xab, 0x05, 0x3a, 0xfe, 0x77, 0x7d, 0x85, 0x5d}};
constexpr wchar_t kClsidString[] = L"{969644E8-1059-40CD-AB05-3AFE777D855D}";
constexpr wchar_t kAppExeName[] = L"LightCompressor.exe";
constexpr wchar_t kShellSettingsKey[] = L"Software\\LightCompressor\\Shell";
constexpr size_t kMaxCommandLineChars = 8000;

long g_module_refs = 0;
HMODULE g_module = nullptr;

enum class Action {
    Root,
    Open,
    Add,
    CompressLcp,
    CompressZip,
    ExtractFiles,
    ExtractTo,
    ExtractHere,
    Separator,
};

// Extensions the core can actually read/extract (lcp/zip/tar/gz/tgz) plus
// formats sniffed with a clean unsupported error (7z/rar/bz2/xz/zst/iso…):
// the cascade shows the extract verbs for all of them, exactly like
// WinRAR does for its archive types.
const wchar_t* archive_extensions[] = {
    L".lcp", L".zip", L".7z", L".rar", L".tar", L".gz", L".tgz", L".bz2", L".xz",
    L".zst", L".lz4", L".cab", L".iso", L".lzh", L".zipx", L".001",
};

std::wstring lower_copy(std::wstring s)
{
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

std::wstring extension_of(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
        return L"";
    return lower_copy(path.substr(dot));
}

bool is_archive_path(const std::wstring& path)
{
    const std::wstring ext = extension_of(path);
    if (ext.empty())
        return false;
    if ((GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return false;
    for (const wchar_t* e : archive_extensions) {
        if (ext == e)
            return true;
    }
    return false;
}

std::wstring base_name_of(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring strip_extension(const std::wstring& name)
{
    const size_t dot = name.find_last_of(L'.');
    // Keep leading-dot names (".gitignore"-style) intact.
    return (dot == std::wstring::npos || dot == 0) ? name : name.substr(0, dot);
}

std::wstring parent_dir_of(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

bool dir_has_no_extension(const std::wstring& path)
{
    // A folder named "foo.zip" is still a folder, not an archive.
    return (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring module_dir()
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetModuleFileNameW(g_module, buf, static_cast<DWORD>(std::size(buf)));
    const std::wstring full(buf, n);
    const size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : full.substr(0, slash);
}

std::wstring app_exe_path()
{
    const std::wstring dir = module_dir();
    if (!dir.empty()) {
        const std::wstring candidate = dir + L"\\" + kAppExeName;
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
    }
    wchar_t pf[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH) != 0) {
        const std::wstring candidate = std::wstring(pf) + L"\\LightCompressor\\" + kAppExeName;
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
        return candidate;
    }
    return dir.empty() ? std::wstring(kAppExeName) : dir + L"\\" + kAppExeName;
}

// Setup writes HKLM\Software\LightCompressor\Shell values Cascade/Icons
// (REG_DWORD, default 1); the runtime Options dialog writes the same values
// per-user under HKCU, which wins. Absence in both means defaults.
// The context menu is cascade-only by design (WinRAR-style submenu); the
// legacy Cascade value is read by nobody and always written as 1.
bool shell_setting_enabled(const wchar_t* name)
{
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kShellSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value,
                     &size) == ERROR_SUCCESS)
        return value != 0;
    size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kShellSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value,
                     &size) != ERROR_SUCCESS)
        return true;
    return value != 0;
}

HRESULT copy_to_task_string(const std::wstring& s, LPWSTR* out)
{
    if (!out)
        return E_POINTER;
    *out = nullptr;
    const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    wchar_t* copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
    if (!copy)
        return E_OUTOFMEMORY;
    std::memcpy(copy, s.c_str(), bytes);
    *out = copy;
    return S_OK;
}

std::vector<std::wstring> paths_from_array(IShellItemArray* psi)
{
    std::vector<std::wstring> out;
    if (!psi)
        return out;
    DWORD count = 0;
    if (FAILED(psi->GetCount(&count)))
        return out;
    for (DWORD i = 0; i < count; ++i) {
        IShellItem* item = nullptr;
        if (FAILED(psi->GetItemAt(i, &item)) || !item)
            continue;
        PWSTR name = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) && name) {
            out.emplace_back(name);
            CoTaskMemFree(name);
        }
        item->Release();
    }
    return out;
}

bool all_archives(const std::vector<std::wstring>& paths)
{
    if (paths.empty())
        return false;
    for (const std::wstring& p : paths) {
        if (!is_archive_path(p))
            return false;
    }
    return true;
}

std::wstring quote_arg(const std::wstring& arg)
{
    if (arg.empty())
        return L"\"\"";
    if (arg.find_first_of(L" \t\"") == std::wstring::npos)
        return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            out += c;
        } else if (c == L'"') {
            out.append(backslashes, L'\\');
            out += L"\\\"";
            backslashes = 0;
        } else {
            backslashes = 0;
            out += c;
        }
    }
    out.append(backslashes, L'\\');
    out += L'"';
    return out;
}

std::wstring local_app_data_dir()
{
    wchar_t buf[MAX_PATH * 4] = L"";
    if (SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf) == S_OK)
        return buf;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf))) != 0)
        return buf;
    return L"";
}

bool write_selection_list_file(const std::vector<std::wstring>& paths, std::wstring& file_out)
{
    const std::wstring dir = local_app_data_dir();
    if (dir.empty())
        return false;
    const std::wstring app_dir = dir + L"\\LightCompressor";
    if (SHCreateDirectoryExW(nullptr, app_dir.c_str(), nullptr) != ERROR_SUCCESS &&
        GetFileAttributesW(app_dir.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    const std::wstring file = app_dir + L"\\shellsel.txt";
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool ok = true;
    for (const std::wstring& p : paths) {
        // Narrow UTF-8, one path per line.
        const int need = WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (need <= 0) {
            ok = false;
            break;
        }
        std::vector<char> utf8(static_cast<size_t>(need));
        if (WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, utf8.data(), need, nullptr, nullptr) <= 0) {
            ok = false;
            break;
        }
        DWORD wrote = 0;
        if (!WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size() - 1), &wrote, nullptr) ||
            !WriteFile(h, "\r\n", 2, &wrote, nullptr)) {
            ok = false;
            break;
        }
    }
    CloseHandle(h);
    if (ok)
        file_out = file;
    return ok;
}

std::wstring join_args(const std::vector<std::wstring>& args)
{
    std::wstring out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i)
            out += L' ';
        out += quote_arg(args[i]);
    }
    return out;
}

// Builds the app command line (without exe) for an action. Returns false
// when there is nothing sensible to launch.
bool build_invocation(Action action, const std::vector<std::wstring>& paths, std::wstring& params_out)
{
    if (paths.empty())
        return false;
    std::vector<std::wstring> args;
    const bool archives = all_archives(paths);

    switch (action) {
    case Action::Open:
        if (!archives)
            return false;
        args = {L"open"};
        args.insert(args.end(), paths.begin(), paths.end());
        break;
    case Action::Add:
        args = {L"add"};
        args.insert(args.end(), paths.begin(), paths.end());
        break;
    case Action::CompressLcp:
        args = {L"c2lcp"};
        args.insert(args.end(), paths.begin(), paths.end());
        break;
    case Action::CompressZip:
        args = {L"c2zip"};
        args.insert(args.end(), paths.begin(), paths.end());
        break;
    case Action::ExtractFiles:
        if (!archives)
            return false;
        args = {L"extract"};
        args.insert(args.end(), paths.begin(), paths.end());
        break;
    case Action::ExtractTo: {
        if (!archives || paths.size() != 1)
            return false;
        const std::wstring dir = parent_dir_of(paths[0]);
        const std::wstring stem = strip_extension(base_name_of(paths[0]));
        args = {L"extract", L"--to", (dir.empty() ? stem : dir + L"\\" + stem), paths[0]};
        break;
    }
    case Action::ExtractHere:
        if (!archives)
            return false;
        args = {L"extract"};
        args.insert(args.end(), paths.begin(), paths.end());
        args.push_back(L"--here");
        break;
    default:
        return false;
    }

    std::wstring joined = join_args(args);
    if (joined.size() <= kMaxCommandLineChars) {
        params_out = joined;
        return true;
    }

    // Very long selection: spill the paths to a list file. Extract
    // single-archive verbs never reach this (one path); multi-archive
    // extract keeps its trailing --here after the list reference.
    const bool trailing_here = !args.empty() && args.back() == L"--here";
    std::wstring list_file;
    if (!write_selection_list_file(paths, list_file))
        return false;
    std::vector<std::wstring> spill = {args[0], L"--list", list_file};
    if (trailing_here)
        spill.push_back(L"--here");
    params_out = join_args(spill);
    return true;
}

HRESULT launch_app(Action action, const std::vector<std::wstring>& paths)
{
    std::wstring params;
    if (!build_invocation(action, paths, params))
        return E_INVALIDARG;
    const std::wstring exe = app_exe_path();
    HINSTANCE rc = ShellExecuteW(nullptr, L"open", exe.c_str(), params.c_str(),
                                  parent_dir_of(exe).c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(rc) > 32 ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

class ExplorerCommand final : public IExplorerCommand, public ILightCompressorInitializeCommand {
public:
    explicit ExplorerCommand(Action action) : action_(action) {}

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IExplorerCommand) {
            *ppv = static_cast<IExplorerCommand*>(this);
        } else if (riid == IID_IInitializeCommand) {
            *ppv = static_cast<ILightCompressorInitializeCommand*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (r == 0)
            delete this;
        return r;
    }

    // IInitializeCommand (Explorer shape, see local interface above)
    HRESULT STDMETHODCALLTYPE Initialize(IShellItemArray* psiItemArray) override
    {
        paths_ = paths_from_array(psiItemArray);
        return S_OK;
    }

    // IExplorerCommand
    HRESULT STDMETHODCALLTYPE GetTitle(IShellItemArray* psiItemArray, LPWSTR* name) override
    {
        if (!name)
            return E_POINTER;
        const std::vector<std::wstring> paths =
            paths_.empty() ? paths_from_array(psiItemArray) : paths_;
        // Cache the selection: EnumSubCommands gets no IShellItemArray, so
        // GetTitle/GetState (called first on this instance) must remember
        // it, otherwise the cascade cannot tell archives from plain files.
        if (!paths.empty())
            paths_ = paths;
        const bool single = paths.size() == 1;
        const std::wstring single_base = single ? strip_extension(base_name_of(paths[0])) : L"Archive";
        std::wstring title;
        switch (action_) {
        case Action::Root:
            // Cascade-only: the root entry is always the submenu parent.
            title = L"LightCompressor";
            break;
        case Action::Open:
            title = L"Open with LightCompressor";
            break;
        case Action::Add:
            title = L"Add to archive\u2026";
            break;
        case Action::CompressLcp:
            title = L"Compress to \"" + single_base + L".lcp\"";
            break;
        case Action::CompressZip:
            title = L"Compress to \"" + single_base + L".zip\"";
            break;
        case Action::ExtractFiles:
            title = L"Extract files\u2026";
            break;
        case Action::ExtractTo:
            title = L"Extract to \"" + single_base + L"\\\"";
            break;
        case Action::ExtractHere:
            title = L"Extract Here";
            break;
        case Action::Separator:
            title = L"";
            break;
        }
        return copy_to_task_string(title, name);
    }

    HRESULT STDMETHODCALLTYPE GetIcon(IShellItemArray*, LPWSTR* icon) override
    {
        if (!icon)
            return E_POINTER;
        *icon = nullptr;
        if (!shell_setting_enabled(L"Icons"))
            return E_NOTIMPL;
        if (action_ == Action::Separator)
            return E_NOTIMPL;
        // Icon 0 of the application itself (fall back to this DLL).
        std::wstring path = app_exe_path();
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            wchar_t buf[MAX_PATH * 4] = L"";
            const DWORD n = GetModuleFileNameW(g_module, buf, static_cast<DWORD>(std::size(buf)));
            path.assign(buf, n);
        }
        return copy_to_task_string(path + L",0", icon);
    }

    HRESULT STDMETHODCALLTYPE GetToolTip(IShellItemArray*, LPWSTR* tip) override
    {
        if (!tip)
            return E_POINTER;
        *tip = nullptr;
        return S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalName(GUID* guid) override
    {
        if (!guid)
            return E_POINTER;
        // Stable per-action GUIDs derived from the CLSID: last byte = action.
        *guid = kClsidLightCompressorShell;
        guid->Data4[7] = static_cast<BYTE>(action_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetState(IShellItemArray* psiItemArray, WINBOOL, EXPCMDSTATE* state) override
    {
        if (!state)
            return E_POINTER;
        const std::vector<std::wstring> paths =
            paths_.empty() ? paths_from_array(psiItemArray) : paths_;
        if (!paths.empty())
            paths_ = paths;
        const bool archives = all_archives(paths);
        EXPCMDSTATE s = ECS_ENABLED;
        switch (action_) {
        case Action::Open:
        case Action::ExtractFiles:
        case Action::ExtractHere:
            if (!archives)
                s = ECS_HIDDEN;
            break;
        case Action::ExtractTo:
            if (!archives || paths.size() != 1)
                s = ECS_HIDDEN;
            break;
        default:
            break;
        }
        (void)dir_has_no_extension; // (kept for clarity; folder check is in is_archive_path)
        *state = s;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IShellItemArray* psiItemArray, IBindCtx*) override
    {
        const std::vector<std::wstring> paths =
            paths_.empty() ? paths_from_array(psiItemArray) : paths_;
        Action action = action_;
        if (action == Action::Root) {
            // Unreachable with ECF_HASSUBCOMMANDS; safe fallback only.
            action = all_archives(paths) ? Action::Open : Action::Add;
        }
        if (action == Action::Separator)
            return S_FALSE;
        return launch_app(action, paths);
    }

    HRESULT STDMETHODCALLTYPE GetFlags(EXPCMDFLAGS* flags) override
    {
        if (!flags)
            return E_POINTER;
        EXPCMDFLAGS f = ECF_DEFAULT;
        if (action_ == Action::Separator)
            f = static_cast<EXPCMDFLAGS>(f | ECF_ISSEPARATOR);
        else if (action_ == Action::Root)
            f = static_cast<EXPCMDFLAGS>(f | ECF_HASSUBCOMMANDS);
        *flags = f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumSubCommands(IEnumExplorerCommand** ppEnum) override;

    void mark_module_counted() { counted_ = true; }
    void set_paths(const std::vector<std::wstring>& paths) { paths_ = paths; }

private:
    ~ExplorerCommand()
    {
        if (counted_)
            InterlockedDecrement(&g_module_refs);
    }
    long refs_ = 1;
    bool counted_ = false;
    Action action_;
    std::vector<std::wstring> paths_;
};

class ExplorerCommandEnum final : public IEnumExplorerCommand {
public:
    static HRESULT Create(const std::vector<std::wstring>& paths, IEnumExplorerCommand** out)
    {
        auto* e = new ExplorerCommandEnum();
        if (!e)
            return E_OUTOFMEMORY;
        const bool archives = all_archives(paths);
        // Copy the selection into every subcommand: Explorer may pass a
        // null IShellItemArray to subcommand GetState/GetTitle, and
        // Invoke must work even if IInitializeCommand is not called.
        auto add = [&](Action a) {
            auto* cmd = new ExplorerCommand(a);
            cmd->set_paths(paths);
            e->items_.push_back(cmd);
        };
        if (archives)
            add(Action::Open);
        if (archives)
            add(Action::Separator);
        add(Action::Add);
        add(Action::CompressLcp);
        add(Action::CompressZip);
        add(Action::Separator);
        // Extract verbs: for archives, and also when the selection is
        // unknown here (per-command GetState hides them for plain files).
        if (archives || paths.empty()) {
            add(Action::ExtractFiles);
            add(Action::ExtractTo);
            add(Action::ExtractHere);
        }
        *out = e;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumExplorerCommand) {
            *ppv = static_cast<IEnumExplorerCommand*>(this);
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
        const ULONG r = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (r == 0) {
            for (ExplorerCommand* c : items_)
                c->Release();
            delete this;
        }
        return r;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, IExplorerCommand** rgelt, ULONG* fetched) override
    {
        if (!rgelt)
            return E_POINTER;
        ULONG done = 0;
        while (done < celt && index_ < items_.size()) {
            ExplorerCommand* cmd = items_[index_++];
            cmd->AddRef();
            rgelt[done++] = cmd;
        }
        if (fetched)
            *fetched = done;
        return done == celt ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override
    {
        index_ = std::min(index_ + celt, items_.size());
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Reset() override
    {
        index_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumExplorerCommand** ppEnum) override
    {
        if (!ppEnum)
            return E_POINTER;
        auto* e = new ExplorerCommandEnum();
        if (!e)
            return E_OUTOFMEMORY;
        e->items_ = items_;
        for (ExplorerCommand* c : e->items_)
            c->AddRef();
        *ppEnum = e;
        return S_OK;
    }

private:
    ~ExplorerCommandEnum() = default;
    long refs_ = 1;
    size_t index_ = 0;
    std::vector<ExplorerCommand*> items_;
};

HRESULT STDMETHODCALLTYPE ExplorerCommand::EnumSubCommands(IEnumExplorerCommand** ppEnum)
{
    if (!ppEnum)
        return E_POINTER;
    *ppEnum = nullptr;
    if (action_ != Action::Root)
        return S_FALSE;
    return ExplorerCommandEnum::Create(paths_, ppEnum);
}

HRESULT set_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* name, const std::wstring& value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(GetLastError());
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG r = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    return r == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(r);
}

std::wstring module_file_name()
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetModuleFileNameW(g_module, buf, static_cast<DWORD>(std::size(buf)));
    return std::wstring(buf, n);
}

class ClassFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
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
        const ULONG r = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (r == 0)
            delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        if (riid != IID_IExplorerCommand && riid != IID_IUnknown && riid != IID_IInitializeCommand)
            return E_NOINTERFACE;
        auto* cmd = new ExplorerCommand(Action::Root);
        if (!cmd)
            return E_OUTOFMEMORY;
        cmd->mark_module_counted();
        InterlockedIncrement(&g_module_refs);
        const HRESULT hr = cmd->QueryInterface(riid, ppv);
        cmd->Release(); // on failure this destroys the object (and un-counts it)
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override
    {
        if (lock)
            InterlockedIncrement(&g_module_refs);
        else
            InterlockedDecrement(&g_module_refs);
        return S_OK;
    }

private:
    long refs_ = 1;
};

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) HRESULT STDMETHODCALLTYPE DllGetClassObject(REFCLSID clsid, REFIID riid,
                                                                              void** ppv)
{
    if (clsid != kClsidLightCompressorShell)
        return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new ClassFactory();
    if (!factory)
        return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" __declspec(dllexport) HRESULT STDMETHODCALLTYPE DllCanUnloadNow()
{
    return g_module_refs == 0 ? S_OK : S_FALSE;
}

extern "C" __declspec(dllexport) HRESULT STDMETHODCALLTYPE DllRegisterServer()
{
    const std::wstring dll = module_file_name();
    const std::wstring clsid_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidString;
    HRESULT hr = set_reg_string(HKEY_LOCAL_MACHINE, clsid_key.c_str(), nullptr, L"LightCompressor");
    if (FAILED(hr))
        return hr;
    hr = set_reg_string(HKEY_LOCAL_MACHINE, (clsid_key + L"\\InprocServer32").c_str(), nullptr, dll);
    if (FAILED(hr))
        return hr;
    hr = set_reg_string(HKEY_LOCAL_MACHINE, (clsid_key + L"\\InprocServer32").c_str(), L"ThreadingModel",
                        L"Apartment");
    if (FAILED(hr))
        return hr;
    return set_reg_string(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved", kClsidString,
        L"LightCompressor");
}

extern "C" __declspec(dllexport) HRESULT STDMETHODCALLTYPE DllUnregisterServer()
{
    const std::wstring clsid_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidString;
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsid_key.c_str());
   HKEY approved = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved", 0,
                      KEY_SET_VALUE | KEY_WOW64_64KEY, &approved) == ERROR_SUCCESS) {
        RegDeleteValueW(approved, kClsidString);
        RegCloseKey(approved);
    }
    return S_OK;
}
