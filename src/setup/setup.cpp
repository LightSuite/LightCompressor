// LightCompressor Setup - self-contained installer and uninstaller.
//
// Modes (sibling contract, see docs/shell-integration.md):
//   (no args)                     Installer UI (asInvoker; elevates on Install)
//   --uninstall                   Uninstaller UI
//   --unattended [--dir <path>] [--no-system] [--no-shortcuts] [--no-shell]
//                [--no-associations] [--no-launch] [--remove-data]
//                                 Silent install/uninstall for QA/automation.
//                                 With --uninstall it is a silent uninstall.
//   --auto-install / --auto-uninstall
//                                 Internal: post-elevation auto-continue.
//   --elevated                    Internal: marks the elevated relaunch.
//   --uninstall-continue <dir> <0|1> [--no-system]
//                                 Internal: cleanup step from a temp copy.
//
// Payloads embedded as RCDATA: 501 = LightCompressor.exe,
// 502 = lcshellext.dll, 503 = sparse-package AppxManifest.xml.
//
// Shell/registry work (HKLM uninstall entry, CLSID + Shell Extensions
// Approved, file associations with previous-ProgID backup, capabilities,
// sparse package registration) only happens in system mode (elevated and
// not --no-system). Sandbox runs (--unattended --no-system --dir <temp>)
// write files and per-user shortcuts only and touch no registry state.

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

#include "app_version.h"
#include "assoc_registry.h"
#include "assoc_support.h"
// "ui/..." (not bare names): the app build's -Isrc\ui would otherwise shadow
// these self-contained copies (same header names, older Canvas API).
#include "ui/gfx.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/ui_style.h"
#include "ui/widgets.h"

namespace {

constexpr UINT kPayloadExe = 501;
constexpr UINT kPayloadShellDll = 502;
constexpr UINT kPayloadManifest = 503;
constexpr UINT kPayloadLogoStore = 504;
constexpr UINT kPayloadLogo150 = 505;
constexpr UINT kPayloadLogo44 = 506;
constexpr UINT kPayloadLogoWide = 507;
constexpr UINT kPayloadIdentityMsix = 508;
constexpr UINT kPayloadIdentityCer = 509;
constexpr wchar_t kAppName[] = L"LightCompressor";
constexpr wchar_t kPublisher[] = L"Daniel Khadour";
constexpr wchar_t kUninstallKey[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\LightCompressor";
constexpr wchar_t kCapabilitiesKey[] = L"SOFTWARE\\LightCompressor\\Capabilities";
constexpr wchar_t kRegisteredAppsKey[] = L"SOFTWARE\\RegisteredApplications";
constexpr wchar_t kApprovedKey[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved";
constexpr wchar_t kShellSettingsKey[] = L"SOFTWARE\\LightCompressor\\Shell";
// Fixed CLSID of lcshellext.dll (must match the sparse package manifest).
constexpr wchar_t kClsidString[] = L"{969644E8-1059-40CD-AB05-3AFE777D855D}";
constexpr wchar_t kProgId[] = L"LightCompressor.Archive";
constexpr wchar_t kPackageName[] = L"LightCompressor.ShellExtension";

// Shared supported association list (src\assoc_support.h).
const auto& kAssocExts = lc::assoc::kInstallAssocExts;
constexpr size_t kAssocCount = lc::assoc::kInstallAssocCount;

struct InstallChoices {
    std::vector<bool> assocs = std::vector<bool>(kAssocCount, false);
    bool desktop = true;
    bool start_menu = true;
    bool shell_integrate = true;
    bool shell_cascade = true;
    bool shell_icons = true;
    bool launch = true;
};

struct Options {
    bool uninstall_mode = false;
    bool elevated = false;
    bool unattended = false;
    bool no_system = false;
    bool no_shortcuts = false;
    bool no_desktop = false;
    bool no_startmenu = false;
    bool no_shell = false;
    bool no_cascade = false;
    bool no_icons = false;
    bool no_associations = false;
    bool no_launch = false;
    bool remove_data = false;
    bool auto_go = false;
    bool uninstall_continue = false;
    std::wstring dir_override;
    std::wstring uninstall_dir;
    std::wstring assocs_override; // comma list of labels, e.g. "LCP,ZIP"
    bool has_assocs_override = false;
};

Options g_opt;
bool g_elevated = false;

bool reg_get_string(HKEY root, const wchar_t* subkey, const wchar_t* name, std::wstring& out);
bool reg_get_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD& out);
std::wstring lower_ws(const std::wstring& s);
bool current_user_choice(const wchar_t* ext, std::wstring& out);

InstallChoices default_choices()
{
    InstallChoices c;
    for (size_t i = 0; i < kAssocCount; ++i)
        c.assocs[i] = true;
    return c;
}

bool any_assoc(const InstallChoices& c)
{
    for (bool b : c.assocs)
        if (b)
            return true;
    return false;
}

bool all_assoc(const InstallChoices& c)
{
    for (bool b : c.assocs)
        if (!b)
            return false;
    return true;
}

void set_all_assoc(InstallChoices& c, bool on)
{
    for (size_t i = 0; i < c.assocs.size(); ++i)
        c.assocs[i] = on;
}

// Update: preserve the association selection of the existing install instead
// of re-claiming formats the user turned off. Reads the running user's real
// claims (HKCU Classes default or effective per-user choice pointing at our
// ProgID), which the runtime Options dialog keeps current; a fresh install
// (no PendingAssocs marker) keeps the default (all ON).
void preserve_existing_associations(InstallChoices& c)
{
    std::wstring pending;
    if (!reg_get_string(HKEY_LOCAL_MACHINE, kShellSettingsKey, L"PendingAssocs", pending))
        return;
    DWORD first_done = 0;
    const bool applied_before =
        reg_get_dword(HKEY_CURRENT_USER, kShellSettingsKey, L"FirstLaunchDone", first_done) &&
        first_done != 0;
    if (!applied_before) {
        // The installed app never ran its first-launch pass: keep the pending
        // list it was installed with.
        std::fill(c.assocs.begin(), c.assocs.end(), false);
        const std::wstring needle = L"," + lower_ws(pending) + L",";
        for (size_t i = 0; i < kAssocCount; ++i) {
            const std::wstring ext = lower_ws(kAssocExts[i].ext);
            if (needle.find(L"," + ext + L",") != std::wstring::npos)
                c.assocs[i] = true;
        }
        return;
    }
    for (size_t i = 0; i < kAssocCount; ++i) {
        const wchar_t* ext = kAssocExts[i].ext;
        std::wstring cls;
        bool on = reg_get_string(HKEY_CURRENT_USER,
                                 (L"Software\\Classes\\" + std::wstring(ext)).c_str(), nullptr,
                                 cls) &&
                  lower_ws(cls) == lower_ws(kProgId);
        if (!on) {
            std::wstring choice;
            on = current_user_choice(ext, choice) && lower_ws(choice) == lower_ws(kProgId);
        }
        c.assocs[i] = on;
    }
}

InstallChoices choices_from_options(const Options& o)
{
    InstallChoices c = default_choices();
    c.desktop = !o.no_desktop && !o.no_shortcuts;
    c.start_menu = !o.no_startmenu && !o.no_shortcuts;
    c.shell_integrate = !o.no_shell;
    c.shell_cascade = c.shell_integrate; // cascade-only; --no-cascade ignored
    c.shell_icons = c.shell_integrate && !o.no_icons;
    c.launch = !o.no_launch;
    if (o.no_associations) {
        std::fill(c.assocs.begin(), c.assocs.end(), false);
    } else if (o.has_assocs_override) {
        std::fill(c.assocs.begin(), c.assocs.end(), false);
        const std::wstring& s = o.assocs_override;
        size_t pos = 0;
        while (pos <= s.size()) {
            const size_t comma = s.find(L',', pos);
            const std::wstring token = s.substr(pos, comma == std::wstring::npos ? std::wstring::npos
                                                                                  : comma - pos);
            for (size_t i = 0; i < kAssocCount; ++i) {
                if (token == kAssocExts[i].label)
                    c.assocs[i] = true;
            }
            if (comma == std::wstring::npos)
                break;
            pos = comma + 1;
        }
    }
    return c;
}

// ------------------------------------------------------------ utilities ----

std::wstring join_ws(const std::wstring& a, const std::wstring& b)
{
    if (a.empty())
        return b;
    if (a.back() == L'\\')
        return a + b;
    return a + L"\\" + b;
}

std::wstring lower_ws(const std::wstring& s)
{
    std::wstring out = s;
    for (wchar_t& c : out) {
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return out;
}

std::wstring parent_dir(const std::wstring& path)
{
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

bool file_exists(const std::wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool dir_exists(const std::wstring& p)
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring module_path()
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return std::wstring(buf, n);
}

std::wstring known_folder(int csidl)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    if (SHGetFolderPathW(nullptr, csidl, nullptr, 0, buf) == S_OK)
        return buf;
    return L"";
}

std::wstring default_install_dir()
{
    std::wstring pf = known_folder(CSIDL_PROGRAM_FILES);
    if (pf.empty()) {
        wchar_t buf[MAX_PATH] = L"";
        if (GetEnvironmentVariableW(L"ProgramFiles", buf, MAX_PATH))
            pf = buf;
    }
    return join_ws(pf.empty() ? L"C:\\Program Files" : pf, kAppName);
}

std::wstring backup_ini_path()
{
    const std::wstring pd = known_folder(CSIDL_COMMON_APPDATA);
    return join_ws(join_ws(pd, kAppName), L"assoc-backup.ini");
}

std::wstring runtime_backup_ini_path()
{
    const std::wstring ad = known_folder(CSIDL_APPDATA);
    return join_ws(join_ws(ad, kAppName), L"assoc-backup.ini");
}

std::wstring shell_log_path()
{
    const std::wstring pd = known_folder(CSIDL_COMMON_APPDATA);
    return join_ws(join_ws(pd, kAppName), L"shell-package.log");
}

bool is_elevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elev{};
    DWORD size = 0;
    const bool ok =
        GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &size) && elev.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

bool delete_file_if_exists(const std::wstring& path)
{
    if (DeleteFileW(path.c_str()))
        return true;
    const DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

bool remove_dir_recursive(const std::wstring& dir, int depth = 0)
{
    if (depth > 32)
        return false;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(join_ws(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            const std::wstring child = join_ws(dir, fd.cFileName);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                    RemoveDirectoryW(child.c_str());
                else
                    remove_dir_recursive(child, depth + 1);
            } else {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0)
                    SetFileAttributesW(child.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (RemoveDirectoryW(dir.c_str()))
            return true;
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
            return true;
        Sleep(120);
    }
    return !dir_exists(dir);
}

void close_running_app()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"LightCompressor.exe") == 0) {
                    HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                    if (p) {
                        TerminateProcess(p, 0);
                        WaitForSingleObject(p, 1000);
                        CloseHandle(p);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    Sleep(150);
}

void stop_shell_surrogate()
{
    // Only the COM surrogate hosting our shell DLL, never explorer.exe.
    wchar_t cmd[] = L"taskkill.exe /F /FI \"MODULES eq lcshellext.dll\" /IM dllhost.exe";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &si, &pi))
        return;
    WaitForSingleObject(pi.hProcess, 8000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

// -------------------------------------------------------------- registry ---

bool reg_set_string(HKEY root, const wchar_t* subkey, const wchar_t* name, const std::wstring& value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return false;
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG r = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

bool reg_set_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return false;
    const LONG r = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

bool reg_get_string(HKEY root, const wchar_t* subkey, const wchar_t* name, std::wstring& out)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return false;
    out = buf;
    return true;
}

bool reg_get_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD& out)
{
    DWORD size = sizeof(out);
    return RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
}

void reg_delete_value(HKEY root, const wchar_t* subkey, const wchar_t* name)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, name);
        RegCloseKey(key);
    }
}

// -------------------------------------------------------------- payload ----

bool write_resource(UINT res_id, const std::wstring& target, std::wstring& error, bool required = true)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!res) {
        if (required)
            error = L"The installer payload is missing.";
        return !required;
    }
    const DWORD size = SizeofResource(inst, res);
    const void* data = LockResource(LoadResource(inst, res));
    if (!data || size == 0) {
        error = L"Could not read the installer payload.";
        return false;
    }
    HANDLE f = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        error = L"Could not write " + target + L". If LightCompressor is running, close it and try again.";
        return false;
    }
    const BYTE* p = static_cast<const BYTE*>(data);
    DWORD left = size;
    bool ok = true;
    while (left > 0) {
        DWORD wrote = 0;
        const DWORD chunk = std::min<DWORD>(left, 1u << 20);
        if (!WriteFile(f, p, chunk, &wrote, nullptr) || wrote != chunk) {
            ok = false;
            break;
        }
        p += chunk;
        left -= chunk;
    }
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(target.c_str());
        error = L"Could not write " + target + L".";
        return false;
    }
    return true;
}

bool resource_info(UINT res_id, DWORD& size_out)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!res)
        return false;
    size_out = SizeofResource(inst, res);
    return size_out > 0;
}

// ------------------------------------------------------------- shortcuts ---

bool create_link(const std::wstring& lnk, const std::wstring& target, const std::wstring& args,
                 const std::wstring& workdir, const std::wstring& desc, const std::wstring& icon)
{
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                reinterpret_cast<void**>(&link))) ||
        !link)
        return false;
    link->SetPath(target.c_str());
    link->SetArguments(args.c_str());
    if (!workdir.empty())
        link->SetWorkingDirectory(workdir.c_str());
    if (!desc.empty())
        link->SetDescription(desc.c_str());
    if (!icon.empty())
        link->SetIconLocation(icon.c_str(), 0);
    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file))) && file) {
        ok = SUCCEEDED(file->Save(lnk.c_str(), TRUE));
        file->Release();
    }
    link->Release();
    return ok;
}

std::wstring desktop_lnk()
{
    return join_ws(known_folder(CSIDL_DESKTOPDIRECTORY), L"LightCompressor.lnk");
}

std::wstring startmenu_group()
{
    return join_ws(known_folder(CSIDL_PROGRAMS), kAppName);
}

std::wstring startmenu_app_lnk()
{
    return join_ws(startmenu_group(), L"LightCompressor.lnk");
}

std::wstring startmenu_uninstall_lnk()
{
    return join_ws(startmenu_group(), L"Uninstall LightCompressor.lnk");
}

void create_shortcuts(const std::wstring& dir, const InstallChoices& c)
{
    const std::wstring exe = join_ws(dir, L"LightCompressor.exe");
    const std::wstring uninst = join_ws(dir, L"Uninstall.exe");
    if (!c.desktop && !c.start_menu)
        return;
    SHCreateDirectoryExW(nullptr, known_folder(CSIDL_DESKTOPDIRECTORY).c_str(), nullptr);
    if (c.desktop)
        create_link(desktop_lnk(), exe, L"", dir, L"LightCompressor - file compressor", exe);
    if (c.start_menu) {
        const std::wstring group = startmenu_group();
        SHCreateDirectoryExW(nullptr, group.c_str(), nullptr);
        create_link(startmenu_app_lnk(), exe, L"", dir, L"LightCompressor - file compressor", exe);
        create_link(startmenu_uninstall_lnk(), uninst, L"--uninstall", dir,
                    L"Uninstall LightCompressor", exe);
    }
}

void remove_shortcuts()
{
    delete_file_if_exists(desktop_lnk());
    delete_file_if_exists(startmenu_app_lnk());
    delete_file_if_exists(startmenu_uninstall_lnk());
    RemoveDirectoryW(startmenu_group().c_str());
}

// ---------------------------------------------------------- associations ---

std::wstring read_backup_value(const std::wstring& ini, const wchar_t* key, bool& present)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetPrivateProfileStringW(L"Assoc", key, L"\x1", buf,
                                             static_cast<DWORD>(std::size(buf)), ini.c_str());
    present = !(n == 1 && buf[0] == L'\x01');
    return present ? std::wstring(buf, n) : std::wstring();
}

// Current per-user default ProgID for ext (UserChoiceLatest ProgId subkey,
// then its parent value, then legacy UserChoice). Mirrors the probe order in
// shell_settings.cpp / LightMusic shell_integration.cpp.
bool current_user_choice(const wchar_t* ext, std::wstring& out)
{
    const std::wstring fe =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + std::wstring(ext);
    return reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoiceLatest\\ProgId").c_str(),
                          L"ProgId", out) ||
           reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoiceLatest").c_str(), L"ProgId",
                          out) ||
           reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoice").c_str(), L"ProgId", out);
}

void backup_previous_progids(const InstallChoices& c)
{
    const std::wstring ini = backup_ini_path();
    const std::wstring dir = parent_dir(ini);
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    for (size_t i = 0; i < kAssocCount; ++i) {
        if (!c.assocs[i])
            continue;
        bool present = false;
        read_backup_value(ini, kAssocExts[i].ext + 1, present);
        if (present)
            continue; // keep the original pre-install value across reinstalls
        std::wstring previous;
        // The effective previous default is the per-user choice when present;
        // fall back to the HKLM Classes value the installer is about to replace.
        const bool had = current_user_choice(kAssocExts[i].ext, previous) ||
                         reg_get_string(HKEY_LOCAL_MACHINE, (L"Software\\Classes\\" +
                                                               std::wstring(kAssocExts[i].ext))
                                                                   .c_str(),
                                        nullptr, previous);
        // Ours already there (reinstall): store empty marker only if nothing
        // was saved before; it means "no previous owner recorded".
        if (had && lower_ws(previous) == lower_ws(kProgId))
            previous.clear();
        WritePrivateProfileStringW(L"Assoc", kAssocExts[i].ext + 1, previous.c_str(), ini.c_str());
    }
}

void register_associations(const std::wstring& dir, const InstallChoices& c)
{
    const std::wstring exe = join_ws(dir, L"LightCompressor.exe");
    const std::wstring progid_key = std::wstring(L"Software\\Classes\\") + kProgId;
    reg_set_string(HKEY_LOCAL_MACHINE, progid_key.c_str(), nullptr, L"LightCompressor Archive");
    reg_set_string(HKEY_LOCAL_MACHINE, (progid_key + L"\\DefaultIcon").c_str(), nullptr,
                   L"\"" + exe + L"\",0");
    reg_set_string(HKEY_LOCAL_MACHINE, (progid_key + L"\\shell\\open\\command").c_str(), nullptr,
                   L"\"" + exe + L"\" \"%1\"");

    backup_previous_progids(c);

    const std::wstring ini = backup_ini_path();
    const std::wstring runtime_ini = runtime_backup_ini_path();
    const std::wstring fa_key = std::wstring(kCapabilitiesKey) + L"\\FileAssociations";
    bool any = false;
    bool changed = false;
    std::vector<lc::assocreg::ClaimRequest> release;
    for (size_t i = 0; i < kAssocCount; ++i) {
        const std::wstring ext = kAssocExts[i].ext;
        const std::wstring ext_key = L"Software\\Classes\\" + ext;
        if (c.assocs[i]) {
            any = true;
            reg_set_string(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr, kProgId);
            reg_set_string(HKEY_LOCAL_MACHINE, fa_key.c_str(), ext.c_str(), kProgId);
            continue;
        }
        // Release a claim left by a previous install/update for an unchecked
        // format, both machine-wide and for the running user, plus stale
        // protected choices that still point at our ProgID.
        std::wstring current;
        if (reg_get_string(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr, current) &&
            lower_ws(current) == lower_ws(kProgId)) {
            bool present = false;
            const std::wstring previous = read_backup_value(ini, ext.c_str() + 1, present);
            if (present && !previous.empty())
                reg_set_string(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr, previous);
            else
                reg_delete_value(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr);
            changed = true;
        }
        reg_delete_value(HKEY_LOCAL_MACHINE, fa_key.c_str(), ext.c_str());
        release.push_back(lc::assocreg::ClaimRequest{ext, kProgId, false});
        std::wstring user_current;
        const bool had_user =
            reg_get_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, user_current);
        if (had_user && (user_current.empty() || lower_ws(user_current) == lower_ws(kProgId))) {
            bool present = false;
            const std::wstring previous = read_backup_value(runtime_ini, ext.c_str() + 1, present);
            if (present && !previous.empty())
                reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, previous);
            else
                reg_delete_value(HKEY_CURRENT_USER, ext_key.c_str(), nullptr);
            changed = true;
        }
    }
    if (!release.empty()) {
        std::vector<bool> results;
        if (lc::assocreg::apply_claims(release, results, /*notify=*/false))
            changed = true;
    }
    if (any) {
        reg_set_string(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationName", kAppName);
        reg_set_string(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationDescription",
                       L"LightCompressor - fast file compression and archive extraction");
        reg_set_string(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationIcon", exe + L",0");
        reg_set_string(HKEY_LOCAL_MACHINE, kRegisteredAppsKey, kAppName,
                       L"Software\\LightCompressor\\Capabilities");
        // Windows protects per-user defaults behind hash-guarded UserChoice
        // keys; setup never writes those. It records the checked list and the
        // FIRST LAUNCH of the installed app registers per-user claims (Classes
        // default + OpenWithProgids + capabilities) and opens Default apps if
        // Windows keeps another handler as the user's default.
        std::wstring pending;
        for (size_t i = 0; i < kAssocCount; ++i) {
            if (!c.assocs[i])
                continue;
            if (!pending.empty())
                pending += L",";
            pending += kAssocExts[i].ext;
        }
        reg_set_string(HKEY_LOCAL_MACHINE, kShellSettingsKey, L"PendingAssocs", pending);
        // Re-arm the first-launch apply for this installation (HKCU of the
        // interactive user; setup is elevated in the same session).
        reg_delete_value(HKEY_CURRENT_USER, kShellSettingsKey, L"FirstLaunchDone");
    } else {
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, fa_key.c_str());
        reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationName");
        reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationDescription");
        reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationIcon");
        reg_delete_value(HKEY_LOCAL_MACHINE, kRegisteredAppsKey, kAppName);
        reg_delete_value(HKEY_LOCAL_MACHINE, kShellSettingsKey, L"PendingAssocs");
        reg_delete_value(HKEY_CURRENT_USER, kShellSettingsKey, L"FirstLaunchDone");
    }
    if (changed)
        lc::assocreg::notify_changed();
}

// Removes the running user's runtime registration (HKCU): our ProgID shadow,
// per-extension claims/OpenWith values, stale protected choices that point at
// our ProgID, capabilities and RegisteredApplications mirror. Previous owners
// saved by the runtime Options backup are restored when still relevant.
void cleanup_runtime_associations(std::vector<lc::assocreg::ClaimRequest>& claims)
{
    const std::wstring ini = runtime_backup_ini_path();
    for (size_t i = 0; i < kAssocCount; ++i) {
        const std::wstring ext = kAssocExts[i].ext;
        claims.push_back(lc::assocreg::ClaimRequest{ext, kProgId, false});
        const std::wstring ext_key = L"Software\\Classes\\" + ext;
        std::wstring current;
        const bool had = reg_get_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, current);
        // An empty default is our shadow of the installer's HKLM claim; clean
        // it together with our ProgID claim.
        if (!had || !(current.empty() || lower_ws(current) == lower_ws(kProgId)))
            continue; // user (or another app) changed it since; leave it alone
        bool present = false;
        const std::wstring previous = read_backup_value(ini, kAssocExts[i].ext + 1, present);
        if (present && !previous.empty())
            reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, previous);
        else
            reg_delete_value(HKEY_CURRENT_USER, ext_key.c_str(), nullptr);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, (std::wstring(L"Software\\Classes\\") + kProgId).c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\LightCompressor\\Capabilities");
    reg_delete_value(HKEY_CURRENT_USER, L"Software\\RegisteredApplications", kAppName);
    delete_file_if_exists(ini);
}

void restore_associations()
{
    const std::wstring ini = backup_ini_path();
    std::vector<lc::assocreg::ClaimRequest> cleanup;
    for (size_t i = 0; i < kAssocCount; ++i) {
        bool present = false;
        const std::wstring previous = read_backup_value(ini, kAssocExts[i].ext + 1, present);
        if (!present)
            continue;
        const std::wstring ext_key = L"Software\\Classes\\" + std::wstring(kAssocExts[i].ext);
        std::wstring current;
        const bool had = reg_get_string(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr, current);
        if (!had || lower_ws(current) != lower_ws(kProgId))
            continue; // user (or another app) changed it since; leave it alone
        if (previous.empty())
            reg_delete_value(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr);
        else
            reg_set_string(HKEY_LOCAL_MACHINE, ext_key.c_str(), nullptr, previous);
    }
    cleanup_runtime_associations(cleanup);
    std::vector<bool> results;
    const bool changed = lc::assocreg::apply_claims(cleanup, results, /*notify=*/false);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, (std::wstring(L"Software\\Classes\\") + kProgId).c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, (std::wstring(kCapabilitiesKey) + L"\\FileAssociations").c_str());
    reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationName");
    reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationDescription");
    reg_delete_value(HKEY_LOCAL_MACHINE, kCapabilitiesKey, L"ApplicationIcon");
    reg_delete_value(HKEY_LOCAL_MACHINE, kRegisteredAppsKey, kAppName);
    if (changed)
        lc::assocreg::notify_changed();
}

// --------------------------------------------------------- sparse package --

void log_shell_package(const wchar_t* what, DWORD exit_code)
{
    const std::wstring path = shell_log_path();
    SHCreateDirectoryExW(nullptr, parent_dir(path).c_str(), nullptr);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    wchar_t line[256] = L"";
    swprintf(line, std::size(line), L"%ls exit=%lu\r\n", what, exit_code);
    DWORD wrote = 0;
    WriteFile(f, line, static_cast<DWORD>(wcslen(line) * sizeof(wchar_t)), &wrote, nullptr);
    CloseHandle(f);
}

// Best-effort: runs a PowerShell script hidden and waits for it. Never fatal.
DWORD run_powershell(const std::wstring& script)
{
    const std::wstring cmdline = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" +
                                 script + L"\"";
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi))
        return ERROR_FILE_NOT_FOUND;
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

void register_shell(const std::wstring& dir, const InstallChoices& c)
{
    const std::wstring dll = join_ws(dir, L"lcshellext.dll");
    const std::wstring clsid_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidString;
    reg_set_string(HKEY_LOCAL_MACHINE, clsid_key.c_str(), nullptr, L"LightCompressor");
    reg_set_string(HKEY_LOCAL_MACHINE, (clsid_key + L"\\InprocServer32").c_str(), nullptr, dll);
    reg_set_string(HKEY_LOCAL_MACHINE, (clsid_key + L"\\InprocServer32").c_str(), L"ThreadingModel",
                   L"Apartment");
    reg_set_string(HKEY_LOCAL_MACHINE, kApprovedKey, kClsidString, L"LightCompressor");
    reg_set_dword(HKEY_LOCAL_MACHINE, kShellSettingsKey, L"Cascade", c.shell_cascade ? 1 : 0);
    reg_set_dword(HKEY_LOCAL_MACHINE, kShellSettingsKey, L"Icons", c.shell_icons ? 1 : 0);

    // Sparse identity package (signed .msix + -ExternalLocation; the
    // manifest with AllowExternalContent cannot be loose-registered).
    // Files live at the install root = external location. Best-effort:
    // trust the signing cert (user + machine stores), register, and on
    // 0x80073CFB (same version already registered) unregister + retry —
    // the documented Microsoft pattern. See docs/shell-integration.md.
    const std::wstring ext_dir = dir;
    const std::wstring msix = join_ws(ext_dir, L"LightCompressor.identity.msix");
    const std::wstring cer = join_ws(ext_dir, L"lc-sign.cer");
    std::wstring err;
    const bool have_msix = write_resource(kPayloadIdentityMsix, msix, err, false) &&
                           GetFileAttributesW(msix.c_str()) != INVALID_FILE_ATTRIBUTES;
    write_resource(kPayloadIdentityCer, cer, err, false);
    if (have_msix) {
        const std::wstring script =
            L"Import-Certificate -FilePath '" + cer +
            L"' -CertStoreLocation 'Cert:\\CurrentUser\\TrustedPeople' -ErrorAction SilentlyContinue | Out-Null; "
            L"Import-Certificate -FilePath '" + cer +
            L"' -CertStoreLocation 'Cert:\\LocalMachine\\TrustedPeople' -ErrorAction SilentlyContinue | Out-Null; "
            L"try { Add-AppxPackage -Path '" + msix + L"' -ExternalLocation '" + ext_dir +
            L"' -ErrorAction Stop } catch { "
            L"if ($_.Exception.Message -match '80073CFB') { "
            L"Get-AppxPackage -Name '" + std::wstring(kPackageName) +
            L"' | Remove-AppxPackage -ErrorAction SilentlyContinue; "
            L"Add-AppxPackage -Path '" + msix + L"' -ExternalLocation '" + ext_dir +
            L"' -ErrorAction Stop } else { exit 1 } }";
        log_shell_package(L"register-sparse-signed", run_powershell(script));
    } else {
        log_shell_package(L"register-sparse-missing-payload", 0);
    }
}

void unregister_shell()
{
    const std::wstring script = L"$p = Get-AppxPackage -Name '" + std::wstring(kPackageName) +
                                L"' -ErrorAction SilentlyContinue; "
                                L"if ($p) { Remove-AppxPackage -Package $p.PackageFullName -ErrorAction SilentlyContinue }";
    log_shell_package(L"deregister-sparse", run_powershell(script));
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, (std::wstring(L"Software\\Classes\\CLSID\\") + kClsidString).c_str());
    reg_delete_value(HKEY_LOCAL_MACHINE, kApprovedKey, kClsidString);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kShellSettingsKey);
}

// ------------------------------------------------------------------ core ---

bool install_product(const std::wstring& dir, const InstallChoices& c, bool system, std::wstring& status)
{
    const int mk = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (mk != ERROR_SUCCESS && mk != ERROR_ALREADY_EXISTS && mk != ERROR_FILE_EXISTS) {
        status = L"Could not create " + dir;
        return false;
    }
    const std::wstring exe = join_ws(dir, L"LightCompressor.exe");
    const std::wstring dll = join_ws(dir, L"lcshellext.dll");
    const std::wstring uninst = join_ws(dir, L"Uninstall.exe");
    close_running_app();
    stop_shell_surrogate();
    std::wstring err;
    if (!write_resource(kPayloadExe, exe, err))
        return status = err, false;
    if (!write_resource(kPayloadShellDll, dll, err))
        return status = err, false;
    const std::wstring self = module_path();
    if (lower_ws(self) != lower_ws(uninst)) {
        CopyFileW(self.c_str(), uninst.c_str(), FALSE);
        if (!file_exists(uninst)) {
            status = L"Could not install the uninstaller to " + uninst;
            return false;
        }
    }
    if (!g_opt.no_shortcuts)
        create_shortcuts(dir, c);
    if (c.shell_integrate) {
        const std::wstring ext_dir = dir;
        write_resource(kPayloadManifest, join_ws(ext_dir, L"AppxManifest.xml"), err, false);
        const std::wstring assets = join_ws(ext_dir, L"Assets");
        SHCreateDirectoryExW(nullptr, assets.c_str(), nullptr);
        write_resource(kPayloadLogoStore, join_ws(assets, L"StoreLogo.png"), err, false);
        write_resource(kPayloadLogo150, join_ws(assets, L"Square150x150Logo.png"), err, false);
        write_resource(kPayloadLogo44, join_ws(assets, L"Square44x44Logo.png"), err, false);
        write_resource(kPayloadLogoWide, join_ws(assets, L"Wide310x150Logo.png"), err, false);
        // Unplated taskbar/app-list target sizes: without them the taskbar
        // draws the VisualElements background plate behind the rounded tile.
        static const struct { UINT id; const wchar_t* name; } kUnplated[] = {
    {510, L"Square44x44Logo.targetsize-16_altform-unplated.png"},
    {511, L"Square44x44Logo.targetsize-16_altform-lightunplated.png"},
    {512, L"Square44x44Logo.targetsize-20_altform-unplated.png"},
    {513, L"Square44x44Logo.targetsize-20_altform-lightunplated.png"},
    {514, L"Square44x44Logo.targetsize-24_altform-unplated.png"},
    {515, L"Square44x44Logo.targetsize-24_altform-lightunplated.png"},
    {516, L"Square44x44Logo.targetsize-30_altform-unplated.png"},
    {517, L"Square44x44Logo.targetsize-30_altform-lightunplated.png"},
    {518, L"Square44x44Logo.targetsize-32_altform-unplated.png"},
    {519, L"Square44x44Logo.targetsize-32_altform-lightunplated.png"},
    {520, L"Square44x44Logo.targetsize-36_altform-unplated.png"},
    {521, L"Square44x44Logo.targetsize-36_altform-lightunplated.png"},
    {522, L"Square44x44Logo.targetsize-40_altform-unplated.png"},
    {523, L"Square44x44Logo.targetsize-40_altform-lightunplated.png"},
    {524, L"Square44x44Logo.targetsize-48_altform-unplated.png"},
    {525, L"Square44x44Logo.targetsize-48_altform-lightunplated.png"},
    {526, L"Square44x44Logo.targetsize-60_altform-unplated.png"},
    {527, L"Square44x44Logo.targetsize-60_altform-lightunplated.png"},
    {528, L"Square44x44Logo.targetsize-64_altform-unplated.png"},
    {529, L"Square44x44Logo.targetsize-64_altform-lightunplated.png"},
    {530, L"Square44x44Logo.targetsize-72_altform-unplated.png"},
    {531, L"Square44x44Logo.targetsize-72_altform-lightunplated.png"},
    {532, L"Square44x44Logo.targetsize-80_altform-unplated.png"},
    {533, L"Square44x44Logo.targetsize-80_altform-lightunplated.png"},
    {534, L"Square44x44Logo.targetsize-96_altform-unplated.png"},
    {535, L"Square44x44Logo.targetsize-96_altform-lightunplated.png"},
    {536, L"Square44x44Logo.targetsize-256_altform-unplated.png"},
    {537, L"Square44x44Logo.targetsize-256_altform-lightunplated.png"},
        };
        for (const auto& a : kUnplated)
            write_resource(a.id, join_ws(assets, a.name), err, false);
        write_resource(kPayloadIdentityMsix, join_ws(ext_dir, L"LightCompressor.identity.msix"), err, false);
        write_resource(kPayloadIdentityCer, join_ws(ext_dir, L"lc-sign.cer"), err, false);
    }
    if (system) {
        // Add/Remove Programs entry.
        wchar_t date[16] = L"";
        SYSTEMTIME st{};
        GetLocalTime(&st);
        swprintf(date, std::size(date), L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);
        unsigned long long size_bytes = 0;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        for (const std::wstring& f : {exe, dll, uninst}) {
            if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &fad))
                size_bytes += (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"DisplayName", kAppName);
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"DisplayVersion", LIGHTCOMPRESSOR_VERSION_WIDE);
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"Publisher", kPublisher);
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"DisplayIcon", exe + L",0");
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"InstallLocation", dir);
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"UninstallString",
                       L"\"" + uninst + L"\" --uninstall");
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"QuietUninstallString",
                       L"\"" + uninst + L"\" --uninstall --unattended");
        reg_set_string(HKEY_LOCAL_MACHINE, kUninstallKey, L"InstallDate", date);
        reg_set_dword(HKEY_LOCAL_MACHINE, kUninstallKey, L"EstimatedSize",
                      static_cast<DWORD>((size_bytes + 1023) / 1024));
        reg_set_dword(HKEY_LOCAL_MACHINE, kUninstallKey, L"NoModify", 1);
        reg_set_dword(HKEY_LOCAL_MACHINE, kUninstallKey, L"NoRepair", 1);
        if (c.shell_integrate)
            register_shell(dir, c);
        register_associations(dir, c);
    }
    status = L"LightCompressor " LIGHTCOMPRESSOR_VERSION_WIDE L" installed to " + dir;
    return true;
}

bool uninstall_cleanup(const std::wstring& dir, bool remove_data, bool system, std::wstring& status)
{
    close_running_app();
    stop_shell_surrogate();
    bool ok = true;
    remove_shortcuts();
    if (system) {
        unregister_shell();
        restore_associations();
        reg_delete_value(HKEY_LOCAL_MACHINE, kRegisteredAppsKey, kAppName);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, kCapabilitiesKey);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, kUninstallKey);
        // Association backup file is consumed by the restore above.
        delete_file_if_exists(backup_ini_path());
    }
    if (remove_data) {
        const std::wstring appdata = join_ws(known_folder(CSIDL_APPDATA), kAppName);
        remove_dir_recursive(appdata);
        const std::wstring local = join_ws(known_folder(CSIDL_LOCAL_APPDATA), kAppName);
        remove_dir_recursive(local);
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\LightCompressor");
    }
    if (!dir.empty() && !remove_dir_recursive(dir))
        ok = false;
    status = ok ? L"LightCompressor was uninstalled."
                : L"Some files could not be removed; close LightCompressor and try again.";
    return ok;
}

// ------------------------------------------------------------ spawning -----

bool spawn_temp_uninstaller(const std::wstring& dir, bool remove_data, bool no_system)
{
    wchar_t tmp[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring temp_exe = join_ws(tmp, L"LightCompressorUninstall.exe");
    const std::wstring self = module_path();
    if (lower_ws(self) != lower_ws(temp_exe)) {
        if (!CopyFileW(self.c_str(), temp_exe.c_str(), FALSE))
            return false;
    }
    std::wstring args = L"--uninstall-continue \"" + dir + L"\" " + (remove_data ? L"1" : L"0");
    if (no_system)
        args += L" --no-system";
    const std::wstring cmd = L"\"" + temp_exe + L"\" " + args;
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(temp_exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool elevate_and_relaunch(const std::wstring& extra_args)
{
    const std::wstring self = module_path();
    std::wstring args = extra_args;
    if (!args.empty())
        args.push_back(L' ');
    args += L"--elevated";
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei))
        return false;
    if (sei.hProcess)
        CloseHandle(sei.hProcess);
    return true;
}

bool spawn_direct(const std::wstring& exe, DWORD& pid)
{
    const std::wstring cmd = L"\"" + exe + L"\"";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring wd = parent_dir(exe);
    if (!CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        wd.empty() ? nullptr : wd.c_str(), &si, &pi))
        return false;
    pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool spawn_with_shell_token(const std::wstring& exe, DWORD& pid)
{
    HWND shell = GetShellWindow();
    if (!shell)
        return false;
    DWORD shell_pid = 0;
    GetWindowThreadProcessId(shell, &shell_pid);
    if (!shell_pid)
        return false;
    HANDLE shell_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shell_pid);
    if (!shell_proc)
        return false;
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(shell_proc, TOKEN_DUPLICATE | TOKEN_QUERY, &token) != FALSE;
    CloseHandle(shell_proc);
    if (!opened || !token)
        return false;
    HANDLE primary = nullptr;
    const bool duplicated = DuplicateTokenEx(token, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                             TokenPrimary, &primary) != FALSE;
    CloseHandle(token);
    if (!duplicated || !primary)
        return false;
    const std::wstring cmd = L"\"" + exe + L"\"";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring wd = parent_dir(exe);
    const bool created = CreateProcessWithTokenW(primary, LOGON_WITH_PROFILE, exe.c_str(),
                                                 mutable_cmd.data(), 0, nullptr,
                                                 wd.empty() ? nullptr : wd.c_str(), &si, &pi) != FALSE;
    CloseHandle(primary);
    if (!created)
        return false;
    pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void launch_app_unelevated(const std::wstring& exe)
{
    DWORD pid = 0;
    if (spawn_with_shell_token(exe, pid))
        return;
    if (!g_elevated && spawn_direct(exe, pid))
        return;
    ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, parent_dir(exe).c_str(), SW_SHOWNORMAL);
}

// ------------------------------------------------------------------- UI ----
// Family setup pattern (cloned from LightMonitor src/setup): header with app
// icon + title/version, SYSTEM CHECK card, install location card, grouped
// options cards with checkbox rows, bottom action bar with the primary
// accent button at bottom-right. Painting goes through the copied Canvas
// (off-screen 32-bit DIB, one BitBlt at the end) and DirectWrite text.

struct UiState {
    enum class Mode { Install, Uninstall };
    enum class Stage { Idle, Busy, Done };
    Mode mode = Mode::Install;
    Stage stage = Stage::Idle;
    HWND hwnd = nullptr;
    int dpi = 96;
    Theme theme;
    UiFonts fonts;
    HICON icon = nullptr;
    InstallChoices choices;
    bool remove_data = false;
    bool installed_before = false;
    bool install_ok = false;
    bool mouse_leave_armed = false;
    std::wstring install_dir;
    std::wstring status;
    bool status_error = false;
    std::wstring os_text;
    std::wstring payload_text;
    // Hit rects (populated during paint).
    RECT rc_assoc{}, rc_desktop{}, rc_startmenu{}, rc_launch{}, rc_remove_data{}, rc_primary{},
        rc_secondary{}, rc_status{};
    bool hover_primary = false, hover_secondary = false, hover_remove_data = false,
         hover_desktop = false, hover_startmenu = false, hover_assoc = false,
         hover_launch = false;

    int s(int v) const { return MulDiv(v, dpi, 96); }
};

std::wstring os_description()
{
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (fn) {
            OSVERSIONINFOW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0) {
                wchar_t buf[128] = L"";
                swprintf(buf, std::size(buf), L"Windows %lu.%lu (build %lu)",
                         static_cast<unsigned long>(vi.dwMajorVersion),
                         static_cast<unsigned long>(vi.dwMinorVersion),
                         static_cast<unsigned long>(vi.dwBuildNumber));
                return buf;
            }
        }
    }
    return L"Windows";
}

void paint_setup(UiState& st)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(st.hwnd, &ps);
    RECT rc{};
    GetClientRect(st.hwnd, &rc);
    const int w = rc.right, h = rc.bottom;
    Canvas c;
    if (!c.begin(dc, w, h, st.theme.bg, st.dpi)) {
        EndPaint(st.hwnd, &ps);
        return;
    }
    // Stage-specific rects are repopulated below; clear the ones a stage may
    // not set so hover/hit-testing never sees stale geometry.
    st.rc_secondary = {};
    st.rc_status = {};

    const int pad = st.s(24);
    const int left = pad, right = w - pad;
    if (st.icon) {
        DrawIconEx(c.dc(), pad, pad, st.icon, st.s(44), st.s(44), 0, nullptr, DI_NORMAL);
        c.sync_gdi();
    }
    const int tx = pad + st.s(58);
    const bool uninstall = st.mode == UiState::Mode::Uninstall;
    c.text(st.fonts.title, uninstall ? L"Uninstall LightCompressor" : L"LightCompressor Setup",
           RECT{tx, pad - st.s(2), right, pad + st.s(24)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, st.theme.text);
    const std::wstring subtitle =
        uninstall ? std::wstring(L"LightCompressor ") + LIGHTCOMPRESSOR_VERSION_WIDE
                  : L"Version " LIGHTCOMPRESSOR_VERSION_WIDE L" \u00B7 Created by Daniel Khadour";
    c.text(st.fonts.small, subtitle, RECT{tx, pad + st.s(22), right, pad + st.s(42)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, st.theme.text2);

    int y = pad + st.s(68);

    auto checkbox = [&](RECT r, const std::wstring& label, bool checked, bool enabled, bool hover) {
        if (hover && enabled)
            c.round_fill(r.left, r.top, r.right, r.bottom, st.s(6), style_hover_card(st.theme));
        const int size = st.s(18);
        RECT box{r.left, r.top + (r.bottom - r.top - size) / 2, r.left + size,
                 r.top + (r.bottom - r.top - size) / 2 + size};
        COLORREF fill = checked ? st.theme.accent : st.theme.bg;
        COLORREF edge =
            checked ? st.theme.accent : blend_color(st.theme.bg, st.theme.text2, 0.65);
        if (!enabled) {
            fill = st.theme.control;
            edge = st.theme.border;
        }
        c.boxed(box.left, box.top, box.right, box.bottom, st.s(4), fill, edge);
        if (checked)
            c.text(st.fonts.icons_small, L"\uE73E", box,
                   DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX,
                   enabled ? st.theme.on_accent : st.theme.text2);
        c.text(st.fonts.body, label, RECT{box.right + st.s(10), r.top, r.right, r.bottom},
               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX,
               enabled ? st.theme.text : st.theme.text2);
    };
    auto button = [&](RECT r, const std::wstring& label, bool primary, bool danger, bool hover,
                      bool enabled) {
        COLORREF fill = primary ? (hover ? style_accent_hover(st.theme) : st.theme.accent)
                                : danger
                                      ? (hover ? blend_color(st.theme.bad, st.theme.text, 0.12)
                                               : st.theme.bad)
                                      : (hover ? st.theme.hover : st.theme.control);
        COLORREF edge = primary || danger ? fill : st.theme.border;
        COLORREF fg = primary ? st.theme.on_accent
                              : danger ? (st.theme.dark ? RGB(0, 0, 0) : RGB(255, 255, 255))
                                       : st.theme.text;
        if (!enabled) {
            fill = st.theme.control;
            edge = st.theme.border;
            fg = style_disabled(st.theme);
        }
        c.boxed(r.left, r.top, r.right, r.bottom, st.s(6), fill, edge);
        c.text(st.fonts.button, label, r,
               DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, fg);
    };

    if (st.stage == UiState::Stage::Done) {
        c.text(st.fonts.body_strong,
               uninstall ? L"LightCompressor was uninstalled." : L"LightCompressor is installed.",
               RECT{left, y, right, y + st.s(26)}, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX,
               st.theme.text);
        y += st.s(34);
        draw_wrapped(c, st.fonts.body, st.status, RECT{left, y, right, y + st.s(80)}, st.theme.text2,
                     st.s(20), 4);
        st.rc_primary = RECT{right - st.s(116), h - pad - st.s(32), right, h - pad};
        button(st.rc_primary, uninstall ? L"Close" : L"Finish", true, false, st.hover_primary, true);
        c.end(0, 0);
        EndPaint(st.hwnd, &ps);
        return;
    }

    if (uninstall) {
        draw_wrapped(c, st.fonts.body,
                     L"Remove LightCompressor from this computer? The installed files, shortcuts, "
                     L"file associations (previous owners restored when recorded), shell integration "
                     L"and the uninstall entry in Windows Settings will be removed.",
                     RECT{left, y, right, y + st.s(70)}, st.theme.text2, st.s(20), 4);
        y += st.s(74);
        st.rc_remove_data = RECT{left, y, right, y + st.s(26)};
        checkbox(st.rc_remove_data, L"Also remove settings and saved data", st.remove_data, true,
                 st.hover_remove_data);
        y += st.s(42);
        const int bh = st.s(32);
        st.rc_primary = RECT{right - st.s(116), h - pad - bh, right, h - pad};
        st.rc_secondary = RECT{st.rc_primary.left - st.s(8) - st.s(96), h - pad - bh,
                               st.rc_primary.left - st.s(8), h - pad};
        st.rc_status = RECT{left, y, right, st.rc_primary.top - st.s(8)};
        if (!st.status.empty())
            draw_wrapped(c, st.fonts.small_strong, st.status, st.rc_status,
                         st.status_error ? st.theme.bad : st.theme.accent, st.s(17), 2);
        button(st.rc_secondary, L"Cancel", false, false, st.hover_secondary,
               st.stage == UiState::Stage::Idle);
        button(st.rc_primary, L"Uninstall", false, true, st.hover_primary,
               st.stage == UiState::Stage::Idle);
        c.end(0, 0);
        EndPaint(st.hwnd, &ps);
        return;
    }

    // Install page: intro, SYSTEM CHECK card, location card, then grouped
    // options cards (associations / interface / shell) and the action bar.
    if (st.installed_before)
        c.text(st.fonts.small_strong, L"An existing installation will be updated in place.",
               RECT{left, y, right, y + st.s(18)}, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX,
               st.theme.accent);
    else
        c.text(st.fonts.small,
               L"Installs LightCompressor for all users. Windows will ask for administrator rights.",
               RECT{left, y, right, y + st.s(18)},
               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, st.theme.text2);
    y += st.s(26);

    c.text(st.fonts.section, L"SYSTEM CHECK", RECT{left, y, right, y + st.s(16)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, st.theme.text2);
    y += st.s(18);
    {
        const int card_h = st.s(60);
        c.boxed(left, y, right, y + card_h, st.s(8), st.theme.card, st.theme.border);
        auto check_row = [&](int row_y, const wchar_t* label, const std::wstring& value, int state) {
            const COLORREF col = state == 2 ? st.theme.good : (state == 1 ? st.theme.warn : st.theme.bad);
            const wchar_t* glyph = state == 2 ? L"\uE73E" : L"\uE7BA";
            c.text(st.fonts.icons_small, glyph,
                   RECT{left + st.s(12), row_y, left + st.s(28), row_y + st.s(24)},
                   DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, col);
            c.text(st.fonts.small, label,
                   RECT{left + st.s(34), row_y, left + st.s(126), row_y + st.s(24)},
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, st.theme.text2);
            c.text(st.fonts.body, value,
                   RECT{left + st.s(132), row_y, right - st.s(12), row_y + st.s(24)},
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX, st.theme.text);
        };
        check_row(y + st.s(6), L"Operating system", st.os_text, 2);
        check_row(y + st.s(31), L"Setup payload", st.payload_text,
                  st.payload_text.find(L"missing") == std::wstring::npos ? 2 : 0);
        y += card_h + st.s(12);
    }

    c.text(st.fonts.section, L"INSTALL LOCATION", RECT{left, y, right, y + st.s(16)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, st.theme.text2);
    y += st.s(18);
    c.boxed(left, y, right, y + st.s(32), st.s(6), st.theme.card, st.theme.border);
    c.text(st.fonts.small, st.install_dir, RECT{left + st.s(10), y, right - st.s(10), y + st.s(32)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_PATH_ELLIPSIS | DT_NOPREFIX,
           st.theme.text);
    y += st.s(44);

    // Associations: single checkbox (default ON). Per-format toggles and
    // Explorer integration live in the app's Options dialog.
    c.text(st.fonts.section, L"ASSOCIATIONS", RECT{left, y, right, y + st.s(16)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, st.theme.text2);
    y += st.s(20);
    {
        const int cpad = st.s(12);
        const int row_h = st.s(26);
        const int card_top = y;
        const int card_bottom = card_top + 2 * cpad + row_h;
        c.boxed(left, card_top, right, card_bottom, st.s(8), st.theme.card, st.theme.border);
        const int inner_l = left + cpad, inner_r = right - cpad;
        const int ry = card_top + cpad;
        st.rc_assoc = RECT{inner_l, ry, inner_r, ry + row_h};
        checkbox(st.rc_assoc, L"Associate supported archive files with LightCompressor",
                 all_assoc(st.choices), true, st.hover_assoc);
        y = card_bottom + st.s(12);
    }

    // Interface card: shortcuts + launch-after-install rows.
    c.text(st.fonts.section, L"INTERFACE", RECT{left, y, right, y + st.s(16)},
           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, st.theme.text2);
    y += st.s(20);
    {
        const int cpad = st.s(12);
        const int pitch = st.s(28);
        const int card_top = y;
        const int card_bottom = card_top + 2 * cpad + 3 * pitch;
        c.boxed(left, card_top, right, card_bottom, st.s(8), st.theme.card, st.theme.border);
        const int inner_l = left + cpad, inner_r = right - cpad;
        int ry = card_top + cpad;
        st.rc_desktop = RECT{inner_l, ry, inner_r, ry + st.s(26)};
        checkbox(st.rc_desktop, L"Desktop shortcut", st.choices.desktop, true,
                 st.hover_desktop);
        ry += pitch;
        st.rc_startmenu = RECT{inner_l, ry, inner_r, ry + st.s(26)};
        checkbox(st.rc_startmenu, L"Start Menu shortcut", st.choices.start_menu, true,
                 st.hover_startmenu);
        ry += pitch;
        st.rc_launch = RECT{inner_l, ry, inner_r, ry + st.s(26)};
        checkbox(st.rc_launch, L"Launch LightCompressor after installing", st.choices.launch, true,
                 st.hover_launch);
        y = card_bottom + st.s(12);
    }

    const int bh = st.s(32);
    st.rc_primary = RECT{right - st.s(116), h - pad - bh, right, h - pad};
    st.rc_secondary = RECT{st.rc_primary.left - st.s(8) - st.s(96), h - pad - bh,
                           st.rc_primary.left - st.s(8), h - pad};
    st.rc_status = RECT{left, y, right, st.rc_primary.top - st.s(8)};
    if (!st.status.empty()) {
        draw_wrapped(c, st.fonts.small_strong, st.status, st.rc_status,
                     st.status_error ? st.theme.bad : st.theme.accent, st.s(17), 2);
    } else if (st.stage == UiState::Stage::Idle) {
        draw_wrapped(c, st.fonts.small,
                     L"Checked formats are registered with Windows; confirm defaults in "
                     L"Default apps when asked. Uninstall restores previous owners.",
                     st.rc_status, st.theme.text2, st.s(17), 2);
    }
    const bool idle = st.stage == UiState::Stage::Idle;
    button(st.rc_secondary, L"Cancel", false, false, st.hover_secondary, idle);
    button(st.rc_primary, st.installed_before ? L"Update" : L"Install", true, false, st.hover_primary,
           idle);
    c.end(0, 0);
    EndPaint(st.hwnd, &ps);
}


std::wstring choices_to_args(const UiState& st)
{
    std::wstring args;
    auto add = [&](const wchar_t* a) {
        if (!args.empty())
            args += L' ';
        args += a;
    };
    if (!st.choices.desktop)
        add(L"--no-desktop");
    if (!st.choices.start_menu)
        add(L"--no-startmenu");
    if (!st.choices.launch)
        add(L"--no-launch");
    if (!any_assoc(st.choices)) {
        add(L"--no-associations");
    } else if (!all_assoc(st.choices)) {
        std::wstring list;
        for (size_t i = 0; i < kAssocCount; ++i) {
            if (!st.choices.assocs[i])
                continue;
            if (!list.empty())
                list += L',';
            list += kAssocExts[i].label;
        }
        add(L"--assocs");
        args += L" \"" + list + L"\"";
    }
    if (!g_opt.dir_override.empty())
        args += L" --dir \"" + g_opt.dir_override + L"\"";
    return args;
}

void invalidate_rect(HWND hwnd, const RECT& r)
{
    if (r.right > r.left && r.bottom > r.top)
        InvalidateRect(hwnd, &r, FALSE);
}

// The options page needs a tall window; the Done page only needs a
// compact confirmation, so shrink (centered on the current rect) instead
// of leaving a giant mostly-empty window on screen.
void shrink_window_for_done(UiState& st)
{
    RECT wr{0, 0, st.s(620), st.s(320)};
    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(st.hwnd, GWL_STYLE));
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    RECT cur{};
    if (!GetWindowRect(st.hwnd, &cur))
        return;
    const int nw = wr.right - wr.left, nh = wr.bottom - wr.top;
    const int cx = (cur.left + cur.right) / 2, cy = (cur.top + cur.bottom) / 2;
    SetWindowPos(st.hwnd, nullptr, cx - nw / 2, cy - nh / 2, nw, nh,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void do_install(UiState& st)
{
    st.stage = UiState::Stage::Busy;
    st.status = L"Installing\u2026";
    st.status_error = false;
    InvalidateRect(st.hwnd, nullptr, FALSE);
    UpdateWindow(st.hwnd);
    const bool system = !g_opt.no_system && g_elevated;
    const bool ok = install_product(st.install_dir, st.choices, system, st.status);
    st.install_ok = ok;
    st.status_error = !ok;
    st.stage = UiState::Stage::Done;
    shrink_window_for_done(st);
    InvalidateRect(st.hwnd, nullptr, FALSE);
}

void do_uninstall(UiState& st)
{
    if (!g_elevated && !g_opt.no_system) {
        std::wstring args = L"--uninstall --auto-uninstall";
        if (st.remove_data)
            args += L" --remove-data";
        if (!elevate_and_relaunch(args)) {
            st.status = L"Administrator rights are required to uninstall.";
            st.status_error = true;
            invalidate_rect(st.hwnd, st.rc_status);
            return;
        }
        PostMessageW(st.hwnd, WM_CLOSE, 0, 0);
        return;
    }
    st.stage = UiState::Stage::Busy;
    close_running_app();
    if (!spawn_temp_uninstaller(st.install_dir, st.remove_data, g_opt.no_system)) {
        st.stage = UiState::Stage::Idle;
        st.status = L"Could not prepare the uninstaller.";
        st.status_error = true;
        invalidate_rect(st.hwnd, st.rc_status);
        return;
    }
    PostMessageW(st.hwnd, WM_CLOSE, 0, 0);
}

LRESULT CALLBACK setup_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    UiState* st = reinterpret_cast<UiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        st = static_cast<UiState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st)
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    switch (msg) {
    case WM_PAINT:
        paint_setup(*st);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SETTINGCHANGE:
        // Windows light/dark or accent changed: reload theme (full repaint is
        // correct here, the whole palette changes).
        st->theme = load_theme(0);
        apply_window_theme(hwnd, st->theme);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSELEAVE: {
        st->mouse_leave_armed = false;
        auto clear_hover = [&](const RECT& r, bool& hover) {
            if (hover) {
                hover = false;
                invalidate_rect(hwnd, r);
            }
        };
        clear_hover(st->rc_primary, st->hover_primary);
        clear_hover(st->rc_secondary, st->hover_secondary);
        clear_hover(st->rc_remove_data, st->hover_remove_data);
        clear_hover(st->rc_desktop, st->hover_desktop);
        clear_hover(st->rc_startmenu, st->hover_startmenu);
        clear_hover(st->rc_assoc, st->hover_assoc);
        clear_hover(st->rc_launch, st->hover_launch);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (!st->mouse_leave_armed) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            if (TrackMouseEvent(&tme))
                st->mouse_leave_armed = true;
        }
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        auto in = [&](const RECT& r) { return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom; };
        // Flicker fix: only invalidate rects whose hover state changed.
        auto update_hover = [&](const RECT& r, bool& hover) {
            const bool now = in(r);
            if (now != hover) {
                hover = now;
                invalidate_rect(hwnd, r);
            }
        };
        update_hover(st->rc_primary, st->hover_primary);
        update_hover(st->rc_secondary, st->hover_secondary);
        update_hover(st->rc_remove_data, st->hover_remove_data);
        update_hover(st->rc_desktop, st->hover_desktop);
        update_hover(st->rc_startmenu, st->hover_startmenu);
        update_hover(st->rc_assoc, st->hover_assoc);
        update_hover(st->rc_launch, st->hover_launch);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        auto in = [&](const RECT& r) { return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom; };
        if (st->stage == UiState::Stage::Done) {
            if (in(st->rc_primary)) {
                if (st->mode == UiState::Mode::Install && st->install_ok && st->choices.launch)
                    launch_app_unelevated(join_ws(st->install_dir, L"LightCompressor.exe"));
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            return 0;
        }
        if (st->stage != UiState::Stage::Idle)
            return 0;
        auto toggle = [&](RECT r, bool& value) {
            if (in(r)) {
                value = !value;
                invalidate_rect(hwnd, r);
                return true;
            }
            return false;
        };
        if (st->mode == UiState::Mode::Uninstall) {
            if (toggle(st->rc_remove_data, st->remove_data))
                return 0;
            if (in(st->rc_primary)) {
                do_uninstall(*st);
                return 0;
            }
        } else {
            if (in(st->rc_assoc)) {
                set_all_assoc(st->choices, !all_assoc(st->choices));
                invalidate_rect(hwnd, st->rc_assoc);
                return 0;
            }
            if (toggle(st->rc_desktop, st->choices.desktop))
                return 0;
            if (toggle(st->rc_startmenu, st->choices.start_menu))
                return 0;
            if (toggle(st->rc_launch, st->choices.launch))
                return 0;
            if (in(st->rc_primary)) {
                if (!g_elevated && !g_opt.no_system) {
                    std::wstring args = L"--auto-install " + choices_to_args(*st);
                    if (!elevate_and_relaunch(args)) {
                        st->status = L"Administrator rights are required to install for all users.";
                        st->status_error = true;
                        invalidate_rect(hwnd, st->rc_status);
                    } else {
                        PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    }
                    return 0;
                }
                do_install(*st);
                return 0;
            }
        }
        if (in(st->rc_secondary))
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void enable_dpi_awareness()
{
    using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32)
        return;
    auto fn = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return;
    using SetProcessDPIAwareFn = BOOL(WINAPI*)();
    auto aware = reinterpret_cast<SetProcessDPIAwareFn>(GetProcAddress(user32, "SetProcessDPIAware"));
    if (aware)
        aware();
}

Options parse_options()
{
    Options o;
    std::vector<std::wstring> args;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i)
            args.emplace_back(argv[i]);
        LocalFree(argv);
    }
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        if (a == L"--uninstall")
            o.uninstall_mode = true;
        else if (a == L"--elevated")
            o.elevated = true;
        else if (a == L"--unattended")
            o.unattended = true;
        else if (a == L"--no-system")
            o.no_system = true;
        else if (a == L"--no-shortcuts")
            o.no_shortcuts = true;
        else if (a == L"--no-desktop")
            o.no_desktop = true;
        else if (a == L"--no-startmenu")
            o.no_startmenu = true;
        else if (a == L"--no-shell")
            o.no_shell = true;
        else if (a == L"--no-cascade")
            o.no_cascade = true;
        else if (a == L"--no-icons")
            o.no_icons = true;
        else if (a == L"--no-associations")
            o.no_associations = true;
        else if (a == L"--no-launch")
            o.no_launch = true;
        else if (a == L"--remove-data")
            o.remove_data = true;
        else if (a == L"--auto-install") {
            o.auto_go = true;
        } else if (a == L"--auto-uninstall") {
            o.auto_go = true;
            o.uninstall_mode = true;
        } else if (a == L"--auto") {
            o.auto_go = true;
        } else if (a == L"--dir" && i + 1 < args.size()) {
            o.dir_override = args[++i];
        } else if (a == L"--assocs" && i + 1 < args.size()) {
            o.assocs_override = args[++i];
            o.has_assocs_override = true;
        } else if (a == L"--uninstall-continue") {
            o.uninstall_continue = true;
            if (i + 2 < args.size()) {
                o.uninstall_dir = args[++i];
                o.remove_data = args[++i] == L"1";
            }
        }
    }
    return o;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    enable_dpi_awareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    g_opt = parse_options();
    g_elevated = g_opt.elevated || is_elevated();

    if (g_opt.uninstall_continue) {
        std::wstring status;
        const bool ok = uninstall_cleanup(g_opt.uninstall_dir, g_opt.remove_data, !g_opt.no_system, status);
        // Self-delete the temp copy after this process exits.
        wchar_t cmd[MAX_PATH + 64] = L"";
        swprintf(cmd, std::size(cmd), L"cmd.exe /c ping -n 2 127.0.0.1 >nul & del /f /q \"%ls\"",
                 module_path().c_str());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> mutable_cmd(cmd, cmd + wcslen(cmd));
        mutable_cmd.push_back(L'\0');
        if (CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CoUninitialize();
        return ok ? 0 : 1;
    }

    if (g_opt.unattended) {
        if (g_opt.uninstall_mode) {
            const std::wstring dir = !g_opt.dir_override.empty() ? g_opt.dir_override
                                       : !g_opt.uninstall_dir.empty() ? g_opt.uninstall_dir
                                                                      : default_install_dir();
            close_running_app();
            const bool ok = spawn_temp_uninstaller(dir, g_opt.remove_data, g_opt.no_system);
            CoUninitialize();
            return ok ? 0 : 1;
        }
        const std::wstring dir = g_opt.dir_override.empty() ? default_install_dir() : g_opt.dir_override;
        InstallChoices choices = choices_from_options(g_opt);
        if (file_exists(join_ws(dir, L"LightCompressor.exe")) && !g_opt.no_associations &&
            !g_opt.has_assocs_override)
            preserve_existing_associations(choices);
        choices.launch = false; // unattended never launches
        std::wstring status;
        const bool ok = install_product(dir, choices, !g_opt.no_system && g_elevated, status);
        CoUninitialize();
        return ok ? 0 : 1;
    }

    if (!text_init()) {
        CoUninitialize();
        return 1;
    }

    auto* st = new UiState();
    st->mode = g_opt.uninstall_mode ? UiState::Mode::Uninstall : UiState::Mode::Install;
    st->theme = load_theme(0);
    HDC screen = GetDC(nullptr);
    st->dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);
    if (st->dpi < 96)
        st->dpi = 96;
    st->fonts = make_ui_fonts(st->dpi, 100);
    st->icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON, st->s(44),
                                             st->s(44), LR_DEFAULTCOLOR));
    st->install_dir = g_opt.dir_override.empty() ? default_install_dir() : g_opt.dir_override;
    st->choices = choices_from_options(g_opt);
    st->remove_data = g_opt.remove_data;
    st->os_text = os_description();
    {
        DWORD sz = 0;
        st->payload_text = resource_info(kPayloadExe, sz)
                               ? (std::wstring(L"LightCompressor.exe (") + std::to_wstring(sz / 1024) +
                                  L" KB)")
                               : L"Setup payload missing";
    }
    if (st->mode == UiState::Mode::Install) {
        st->installed_before = file_exists(join_ws(st->install_dir, L"LightCompressor.exe"));
        if (st->installed_before && !g_opt.no_associations && !g_opt.has_assocs_override)
            preserve_existing_associations(st->choices);
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = setup_proc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"LightCompressor.Setup";
    RegisterClassExW(&wc);

    const int cw = st->s(620);
    const int ch = st->s(st->mode == UiState::Mode::Install ? 640 : 320);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    RECT wr{0, 0, cw, ch};
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    const int x = work.left + ((work.right - work.left) - ww) / 2;
    const int y = work.top + ((work.bottom - work.top) - wh) / 2;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName,
                                st->mode == UiState::Mode::Uninstall ? L"Uninstall LightCompressor"
                                                                     : L"LightCompressor Setup",
                                style, x, y, ww, std::min<LONG>(wh, work.bottom - work.top), nullptr, nullptr,
                                instance, st);
    if (!hwnd) {
        delete st;
        text_shutdown();
        CoUninitialize();
        return 1;
    }
    // Pin the class icons as the window icons so the title bar, taskbar and
    // Alt-Tab show the app icon (same pattern as LightAPM's main window).
    if (wc.hIconSm)
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    if (wc.hIcon)
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    apply_window_theme(hwnd, st->theme);
    if (g_opt.auto_go) {
        UpdateWindow(hwnd);
        if (st->mode == UiState::Mode::Uninstall)
            do_uninstall(*st);
        else
            do_install(*st);
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (st->icon)
        DestroyIcon(st->icon);
    delete st;
    Canvas::release_thread_cache();
    text_shutdown();
    CoUninitialize();
    return 0;
}
