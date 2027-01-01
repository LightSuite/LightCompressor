// SPDX-License-Identifier: MIT
// Runtime per-user shell integration (see shell_settings.h and
// docs/shell-integration.md). HKCU only: no admin, no HKLM writes.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

#include "../app_identity.h"
#include "../app_version.h"
#include "../assoc_support.h"
#include "assoc_registry.h"
#include "shell_settings.h"

namespace lc::shellcfg {
namespace {

constexpr wchar_t kProgId[] = L"LightCompressor.Archive";
constexpr wchar_t kAppName[] = L"LightCompressor";
constexpr wchar_t kPackageName[] = L"LightCompressor.ShellExtension";
constexpr wchar_t kShellSettingsSubkey[] = L"Software\\LightCompressor\\Shell";

// Shared supported association list (src\assoc_support.h).
using lc::assoc::kInstallAssocExts;
constexpr size_t kAssocCount = lc::assoc::kInstallAssocCount;
const auto& kAssocExts = kInstallAssocExts;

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

std::wstring known_folder(int csidl)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    if (SHGetFolderPathW(nullptr, csidl, nullptr, 0, buf) == S_OK)
        return buf;
    return L"";
}

std::wstring module_path()
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return std::wstring(buf, n);
}

// Directory holding the exe (and, for shell_available, the manifest + DLL).
std::wstring exe_dir(const std::wstring& exe_path)
{
    return parent_dir(exe_path.empty() ? module_path() : exe_path);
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

bool reg_set_string(HKEY root, const wchar_t* subkey, const wchar_t* name, const std::wstring& value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG r =
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

bool reg_set_dword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    const LONG r =
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

bool reg_delete_value_tracked(HKEY root, const wchar_t* subkey, const wchar_t* name)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return false;
    const LSTATUS st = RegDeleteValueW(key, name);
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

bool classes_default_progid(const wchar_t* ext, std::wstring& out)
{
    return reg_get_string(HKEY_CURRENT_USER,
                          (L"Software\\Classes\\" + std::wstring(ext)).c_str(), nullptr, out);
}

bool hklm_classes_progid(const wchar_t* ext, std::wstring& out)
{
    return reg_get_string(HKEY_LOCAL_MACHINE,
                          (L"Software\\Classes\\" + std::wstring(ext)).c_str(), nullptr, out);
}

bool delete_classes_default(HKEY root, const wchar_t* subkey)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return false;
    const LSTATUS st = RegDeleteValueW(key, nullptr);
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

// Effective ProgID for an extension: the per-user choice keys win (they are
// what Explorer double-click actually follows), then the HKCU Classes
// override, then the HKCR merged view (HKLM installer registration).
// Returns false if none. Mirrors LightMusic shell_integration's probe order.
bool effective_progid(const wchar_t* ext, std::wstring& out)
{
    const std::wstring fe = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" +
                            std::wstring(ext);
    // UserChoiceLatest (Windows 11 24H2+): ProgId subkey value, then parent value.
    if (reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoiceLatest\\ProgId").c_str(), L"ProgId",
                       out) ||
        reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoiceLatest").c_str(), L"ProgId", out))
        return true;
    if (reg_get_string(HKEY_CURRENT_USER, (fe + L"\\UserChoice").c_str(), L"ProgId", out))
        return true;
    const std::wstring subkey = L"Software\\Classes\\" + std::wstring(ext);
    if (reg_get_string(HKEY_CURRENT_USER, subkey.c_str(), nullptr, out))
        return true;
    return reg_get_string(HKEY_CLASSES_ROOT, ext, nullptr, out);
}

bool shell_available_in(const std::wstring& dir)
{
    return file_exists(join_ws(dir, L"LightCompressor.identity.msix")) &&
           file_exists(join_ws(dir, L"lcshellext.dll"));
}

std::wstring backup_ini_path()
{
    return join_ws(join_ws(known_folder(CSIDL_APPDATA), kAppName), L"assoc-backup.ini");
}

// Loads the [Assoc] backup section once per apply_state and writes it back
// once if any entry was added (never overwrites an existing saved value).
struct BackupIni {
    std::wstring path;
    std::vector<std::pair<std::wstring, std::wstring>> entries;
    bool loaded = false;
    bool dirty = false;

    void load(const std::wstring& ini)
    {
        if (loaded)
            return;
        loaded = true;
        path = ini;
        std::vector<wchar_t> buf(64 * 1024, L'\0');
        const DWORD n = GetPrivateProfileSectionW(L"Assoc", buf.data(),
                                                  static_cast<DWORD>(buf.size()), path.c_str());
        size_t pos = 0;
        while (pos < n) {
            const std::wstring line(&buf[pos]);
            pos += line.size() + 1;
            if (line.empty())
                continue;
            const size_t eq = line.find(L'=');
            if (eq == std::wstring::npos)
                continue;
            entries.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
    }

    bool find(const std::wstring& key, std::wstring& value) const
    {
        for (const auto& kv : entries) {
            if (_wcsicmp(kv.first.c_str(), key.c_str()) == 0) {
                value = kv.second;
                return true;
            }
        }
        return false;
    }

    bool save(const std::wstring& key, const std::wstring& value)
    {
        std::wstring existing;
        if (find(key, existing))
            return true;
        entries.emplace_back(key, value);
        dirty = true;
        return true;
    }

    bool flush()
    {
        if (!dirty)
            return true;
        std::wstring section;
        for (const auto& kv : entries) {
            section += kv.first;
            section += L'=';
            section += kv.second;
            section += L'\0';
        }
        section += L'\0';
        dirty = false;
        return WritePrivateProfileSectionW(L"Assoc", section.c_str(), path.c_str()) != 0;
    }
};

bool reg_ensure_string(HKEY root, const wchar_t* subkey, const wchar_t* name,
                       const std::wstring& value, bool* changed = nullptr)
{
    if (changed)
        *changed = false;
    std::wstring current;
    if (reg_get_string(root, subkey, name, current) && current == value)
        return true;
    const bool ok = reg_set_string(root, subkey, name, value);
    if (ok && changed)
        *changed = true;
    return ok;
}

// Shell settings: HKCU first, HKLM fallback, default true (setup semantics).
bool shell_setting(const wchar_t* name)
{
    DWORD value = 1;
    if (reg_get_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, name, value))
        return value != 0;
    if (reg_get_dword(HKEY_LOCAL_MACHINE, kShellSettingsSubkey, name, value))
        return value != 0;
    return true;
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

bool delete_file_if_exists(const std::wstring& path)
{
    if (DeleteFileW(path.c_str()))
        return true;
    const DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

void append_msg(std::wstring& acc, const std::wstring& msg)
{
    if (!acc.empty())
        acc += L" ";
    acc += msg;
}

// ---------------------------------------------------------- sparse package -

// Stops only the COM surrogate hosting our shell DLL, never explorer.exe, so
// the sparse package can be re-registered/removed without waiting on dllhost.
void stop_shell_surrogate()
{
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

// Best-effort: runs a PowerShell script hidden and waits for it (setup.cpp
// semantics). On timeout the helper is terminated so Apply never leaves a
// stuck child and settles with a clear failure code. Never fatal here.
DWORD run_powershell(const std::wstring& script)
{
    const std::wstring cmdline =
        L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" + script + L"\"";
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
    DWORD code = 0;
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        code = ERROR_TIMEOUT;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

bool developer_mode_enabled()
{
    DWORD value = 0;
    return reg_get_dword(HKEY_LOCAL_MACHINE,
                         L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AppModelUnlock",
                         L"AllowDevelopmentWithoutDevLicense", value) &&
           value == 1;
}

// Cheap presence probe for the sparse shell package in the current user's
// AppModel package repository (no PowerShell spawn). Used to skip redundant
// Add-AppxPackage/Remove-AppxPackage work on repeated Apply calls.
bool shell_package_registered_with_prefix(const std::wstring& prefix)
{
    const wchar_t* path =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return false;
    bool found = false;
    for (DWORD index = 0;; ++index) {
        wchar_t name[512] = L"";
        DWORD len = static_cast<DWORD>(std::size(name));
        const LSTATUS rc = RegEnumKeyExW(key, index, name, &len, nullptr, nullptr, nullptr,
                                         nullptr);
        if (rc == ERROR_NO_MORE_ITEMS)
            break;
        if (rc == ERROR_SUCCESS && _wcsnicmp(name, prefix.c_str(), prefix.size()) == 0) {
            found = true;
            break;
        }
    }
    RegCloseKey(key);
    return found;
}

bool shell_package_registered()
{
    return shell_package_registered_with_prefix(L"LightCompressor.ShellExtension_");
}

bool shell_package_registered_current()
{
    return shell_package_registered_with_prefix(
        std::wstring(L"LightCompressor.ShellExtension_") + LIGHTCOMPRESSOR_VERSION_WIDE + L".0_");
}

// Opens Windows Settings > Default apps for this registered application so
// the user can confirm protected defaults. Non-blocking; the per-app filter
// URI falls back to the generic Default apps page.
bool launch_default_apps_settings()
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const wchar_t* const uris[] = {
        L"ms-settings:defaultapps?registeredAppUser=LightCompressor",
        L"ms-settings:defaultapps",
    };
    bool ok = false;
    for (const wchar_t* uri : uris) {
        const HINSTANCE r =
            ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) > 32) {
            ok = true;
            break;
        }
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}

} // namespace

OptionsState read_state(const std::wstring& exe_path)
{
    OptionsState st;
    st.extensions.reserve(kAssocCount);
    st.assoc_on.reserve(kAssocCount);
    for (size_t i = 0; i < kAssocCount; ++i) {
        st.extensions.push_back(kAssocExts[i].label);
        std::wstring claimed;
        const bool is_claimed = classes_default_progid(kAssocExts[i].ext, claimed) &&
                                lower_ws(claimed) == lower_ws(kProgId);
        std::wstring progid;
        const bool is_effective = effective_progid(kAssocExts[i].ext, progid) &&
                                  lower_ws(progid) == lower_ws(kProgId);
        st.assoc_on.push_back(is_claimed || is_effective);
    }
    st.desktop_shortcut = file_exists(desktop_lnk());
    st.start_menu_shortcut = file_exists(startmenu_app_lnk());
    st.shell_integrate = shell_setting(L"Integrate");
    st.shell_cascade = true; // cascade-only menu; legacy Cascade value ignored
    st.shell_icons = shell_setting(L"Icons");
    st.shell_available = shell_available_in(exe_dir(exe_path));
    return st;
}

bool apply_state(const OptionsState& state, const std::wstring& exe_path, std::wstring& error,
                 std::wstring& note, bool interactive)
{
    error.clear();
    note.clear();
    // DEV sandbox: never write ProgID associations/claims, shortcuts or
    // shell settings, and never run the PowerShell package registration.
    if (lc_dev_mode())
        return true;
    const std::wstring exe = exe_path.empty() ? module_path() : exe_path;
    const std::wstring dir = parent_dir(exe);

    // --- Associations (HKCU, supported registration only) -----------------
    const std::wstring ini = backup_ini_path();
    SHCreateDirectoryExW(nullptr, parent_dir(ini).c_str(), nullptr);
    BackupIni backup;
    backup.load(ini);

    bool assoc_changed = false;
    bool changed = false;
    const std::wstring progid_key = std::wstring(L"Software\\Classes\\") + kProgId;
    if (!reg_ensure_string(HKEY_CURRENT_USER, progid_key.c_str(), nullptr,
                           L"LightCompressor Archive", &changed))
        append_msg(error, L"Could not register the LightCompressor archive type for this user.");
    assoc_changed = assoc_changed || changed;
    if (!reg_ensure_string(HKEY_CURRENT_USER, (progid_key + L"\\DefaultIcon").c_str(), nullptr,
                           L"\"" + exe + L"\",0", &changed))
        append_msg(error, L"Could not register the LightCompressor archive type for this user.");
    assoc_changed = assoc_changed || changed;
    if (!reg_ensure_string(HKEY_CURRENT_USER, (progid_key + L"\\shell\\open\\command").c_str(),
                           nullptr, L"\"" + exe + L"\" \"%1\"", &changed))
        append_msg(error, L"Could not register the LightCompressor archive type for this user.");
    assoc_changed = assoc_changed || changed;

    // Windows Default apps capabilities for the current user (the installer
    // writes the HKLM copy; this per-user mirror tracks the Options subset).
    const std::wstring caps_key = L"Software\\LightCompressor\\Capabilities";
    if (!reg_ensure_string(HKEY_CURRENT_USER, caps_key.c_str(), L"ApplicationName", kAppName,
                           &changed))
        append_msg(error, L"Could not register LightCompressor in Windows Default apps.");
    assoc_changed = assoc_changed || changed;
    if (!reg_ensure_string(HKEY_CURRENT_USER, caps_key.c_str(), L"ApplicationDescription",
                           L"LightCompressor - fast file compression and archive extraction",
                           &changed))
        append_msg(error, L"Could not register LightCompressor in Windows Default apps.");
    assoc_changed = assoc_changed || changed;
    if (!reg_ensure_string(HKEY_CURRENT_USER, caps_key.c_str(), L"ApplicationIcon",
                           exe + L",0", &changed))
        append_msg(error, L"Could not register LightCompressor in Windows Default apps.");
    assoc_changed = assoc_changed || changed;
    if (!reg_ensure_string(HKEY_CURRENT_USER, L"Software\\RegisteredApplications",
                           kAppName, L"Software\\LightCompressor\\Capabilities", &changed))
        append_msg(error, L"Could not register LightCompressor in Windows Default apps.");
    assoc_changed = assoc_changed || changed;

    std::vector<lc::assocreg::ClaimRequest> claims;
    enum class ClaimKind { Enable, Disable };
    struct ClaimTag {
        ClaimKind kind;
        size_t ext_index;
    };
    std::vector<ClaimTag> tags;
    for (size_t i = 0; i < kAssocCount; ++i) {
        const bool on = i < state.assoc_on.size() && state.assoc_on[i];
        const std::wstring ext = kAssocExts[i].ext;
        const std::wstring ext_key = L"Software\\Classes\\" + ext;
        const std::wstring backup_key = ext.substr(1);
        const std::wstring fa_key = caps_key + L"\\FileAssociations";
        std::wstring saved;
        const bool saved_present = backup.find(backup_key, saved);
        if (on) {
            // Save the previous ProgID once; never overwrite a saved value.
            if (!saved_present) {
                std::wstring previous;
                if (effective_progid(ext.c_str(), previous) &&
                    lower_ws(previous) == lower_ws(kProgId))
                    previous.clear(); // ours already: "no previous owner recorded"
                backup.save(backup_key, previous);
            }
            claims.push_back(lc::assocreg::ClaimRequest{ext, kProgId, true});
            tags.push_back(ClaimTag{ClaimKind::Enable, i});
            if (!reg_ensure_string(HKEY_CURRENT_USER, fa_key.c_str(), ext.c_str(), kProgId,
                                   &changed))
                append_msg(error, L"Could not register LightCompressor for ." +
                                      std::wstring(kAssocExts[i].label) + L".");
            assoc_changed = assoc_changed || changed;
        } else {
            claims.push_back(lc::assocreg::ClaimRequest{ext, kProgId, false});
            tags.push_back(ClaimTag{ClaimKind::Disable, i});
            // Restore the previous owner only when our claim (or our empty
            // shadow from a previous uncheck) is the current HKCU value. An
            // empty value is written only to shadow an installer HKLM claim
            // for this same ProgID; otherwise the HKCU value is removed.
            std::wstring current;
            const bool had = reg_get_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, current);
            const bool ours = had && (current.empty() || lower_ws(current) == lower_ws(kProgId));
            if (ours) {
                if (saved_present && !saved.empty()) {
                    if (current != saved) {
                        if (!reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, saved))
                            append_msg(error, L"Could not restore the previous handler for ." +
                                                  std::wstring(kAssocExts[i].label) + L".");
                        else
                            assoc_changed = true;
                    }
                } else {
                    std::wstring hklm;
                    const bool hklm_ours =
                        hklm_classes_progid(ext.c_str(), hklm) &&
                        lower_ws(hklm) == lower_ws(kProgId);
                    if (hklm_ours) {
                        if (current != L"") {
                            if (!reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, L""))
                                append_msg(error, L"Could not restore the previous handler for ." +
                                                      std::wstring(kAssocExts[i].label) + L".");
                            else
                                assoc_changed = true;
                        }
                    } else if (delete_classes_default(HKEY_CURRENT_USER, ext_key.c_str())) {
                        assoc_changed = true;
                    }
                }
            }
            if (reg_delete_value_tracked(HKEY_CURRENT_USER, fa_key.c_str(), ext.c_str()))
                assoc_changed = true;
        }
    }
    if (!backup.flush())
        append_msg(error, L"Could not save the association backup.");
    if (!claims.empty()) {
        std::vector<bool> results;
        const bool changed_any =
            lc::assocreg::apply_claims(claims, results, /*notify=*/false);
        assoc_changed = assoc_changed || changed_any;
        for (size_t i = 0; i < claims.size() && i < results.size(); ++i) {
            if (tags[i].kind != ClaimKind::Enable)
                continue;
            const lc::assoc::AssocExt& spec = kAssocExts[tags[i].ext_index];
            if (!results[i])
                append_msg(error, L"Could not associate ." + std::wstring(spec.label) +
                                      L" with LightCompressor.");
        }
    }
    // Windows protects the user's effective default with UserChoice. Our
    // registration never writes those keys; when another app remains the
    // effective default, tell the user (and open Default apps when asked).
    bool needs_confirmation = false;
    for (size_t i = 0; i < kAssocCount; ++i) {
        if (!(i < state.assoc_on.size() && state.assoc_on[i]))
            continue;
        std::wstring effective;
        if (!effective_progid(kAssocExts[i].ext, effective) ||
            lower_ws(effective) != lower_ws(kProgId)) {
            needs_confirmation = true;
            break;
        }
    }
    if (needs_confirmation) {
        append_msg(note,
                   L"LightCompressor is registered, but Windows keeps another app as the "
                   L"default for some formats. Confirm LightCompressor in Settings > "
                   L"Default apps.");
        if (interactive && assoc_changed && !launch_default_apps_settings())
            append_msg(note, L"Could not open Windows Default apps settings.");
    }
    // One non-blocking refresh, only when something actually changed.
    if (assoc_changed)
        lc::assocreg::notify_changed();

    // --- Shortcuts (per-user) --------------------------------------------
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool own_com = SUCCEEDED(co);
    if (state.desktop_shortcut) {
        SHCreateDirectoryExW(nullptr, known_folder(CSIDL_DESKTOPDIRECTORY).c_str(), nullptr);
        if (!create_link(desktop_lnk(), exe, L"", dir, L"LightCompressor - file compressor", exe))
            append_msg(error, L"Could not create the Desktop shortcut.");
    } else if (!delete_file_if_exists(desktop_lnk())) {
        append_msg(error, L"Could not remove the Desktop shortcut.");
    }
    if (state.start_menu_shortcut) {
        const std::wstring group = startmenu_group();
        SHCreateDirectoryExW(nullptr, group.c_str(), nullptr);
        if (!create_link(startmenu_app_lnk(), exe, L"", dir, L"LightCompressor - file compressor",
                         exe))
            append_msg(error, L"Could not create the Start Menu shortcut.");
        // Mirror setup: uninstall entry only when Uninstall.exe sits by the exe.
        const std::wstring uninst = join_ws(dir, L"Uninstall.exe");
        if (file_exists(uninst) &&
            !create_link(startmenu_uninstall_lnk(), uninst, L"--uninstall", dir,
                         L"Uninstall LightCompressor", exe))
            append_msg(error, L"Could not create the Start Menu uninstall shortcut.");
    } else {
        delete_file_if_exists(startmenu_app_lnk());
        delete_file_if_exists(startmenu_uninstall_lnk());
        RemoveDirectoryW(startmenu_group().c_str()); // only succeeds when empty
    }
    if (own_com)
        CoUninitialize();

    // --- Shell settings (HKCU; the DLL reads HKCU first, then HKLM) -------
    if (!reg_set_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, L"Integrate",
                       state.shell_integrate ? 1 : 0) ||
        !reg_set_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, L"Cascade", 1) ||
        !reg_set_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, L"Icons",
                       state.shell_icons ? 1 : 0))
        append_msg(error, L"Could not save the Explorer menu settings.");

    // --- Sparse identity package (best-effort; partial = note) ----------
    // Signed .msix + -ExternalLocation (Microsoft sparse-package pattern):
    // trust the cert per-user, register, retry once on 0x80073CFB.
    if (state.shell_integrate) {
        if (shell_available_in(dir)) {
            if (!shell_package_registered_current()) {
                stop_shell_surrogate();
                const std::wstring msix = join_ws(dir, L"LightCompressor.identity.msix");
                const std::wstring cer = join_ws(dir, L"lc-sign.cer");
                std::wstring script =
                    L"if (Test-Path '" + cer +
                    L"') { Import-Certificate -FilePath '" + cer +
                    L"' -CertStoreLocation 'Cert:\\CurrentUser\\TrustedPeople' -ErrorAction SilentlyContinue | Out-Null }; "
                    L"try { Add-AppxPackage -Path '" + msix + L"' -ExternalLocation '" + dir +
                    L"' -ErrorAction Stop } catch { "
                    L"if ($_.Exception.Message -match '80073CFB') { "
                    L"Get-AppxPackage -Name '" + std::wstring(kPackageName) +
                    L"' | Remove-AppxPackage -ErrorAction SilentlyContinue; "
                    L"Add-AppxPackage -Path '" + msix + L"' -ExternalLocation '" + dir +
                    L"' -ErrorAction Stop } else { exit 1 } }";
                const DWORD code = run_powershell(script);
                if (code != 0) {
                    wchar_t buf[128] = L"";
                    swprintf(buf, std::size(buf), L"%lu", code);
                    append_msg(note, L"Explorer menu registration failed (exit " +
                                         std::wstring(buf) +
                                         L"); the rest of the options were applied.");
                }
            }
        } else {
            append_msg(note, L"The Explorer menu files (LightCompressor.identity.msix / "
                             L"lcshellext.dll) are not next to the exe, so the menu was not "
                             L"registered; the rest of the options were applied.");
        }
    } else if (shell_package_registered()) {
        stop_shell_surrogate();
        const std::wstring script = L"$p = Get-AppxPackage -Name '" + std::wstring(kPackageName) +
                                    L"' -ErrorAction SilentlyContinue; "
                                    L"if ($p) { Remove-AppxPackage -Package $p.PackageFullName "
                                    L"-ErrorAction SilentlyContinue }";
        if (run_powershell(script) != 0)
            append_msg(note, L"The Explorer menu package could not be removed; the rest of the "
                             L"options were applied.");
    }

    return error.empty();
}

bool apply_pending_associations()
{
    // DEV sandbox: do not apply the installer's pending associations and
    // do not consume the prod FirstLaunchDone flag.
    if (lc_dev_mode())
        return false;
    DWORD done = 0;
    if (reg_get_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, L"FirstLaunchDone", done) &&
        done != 0)
        return false;

    std::wstring pending;
    const bool have_pending =
        reg_get_string(HKEY_LOCAL_MACHINE, kShellSettingsSubkey, L"PendingAssocs", pending);

    // Mark first: exactly once, even if the apply below partially fails
    // (the previous defaults are already backed up by then).
    reg_set_dword(HKEY_CURRENT_USER, kShellSettingsSubkey, L"FirstLaunchDone", 1);
    if (!have_pending || pending.empty())
        return false;

    OptionsState st = read_state(module_path());
    for (size_t i = 0; i < kAssocCount; ++i) {
        const std::wstring needle = std::wstring(L",") + kAssocExts[i].ext + L",";
        st.assoc_on[i] = (L"," + lower_ws(pending) + L",").find(needle) != std::wstring::npos;
    }
    st.shell_integrate = shell_setting(L"Integrate");
    st.shell_cascade = true;
    st.shell_icons = shell_setting(L"Icons");
    std::wstring error, note;
    apply_state(st, module_path(), error, note, /*interactive=*/true);
    return true;
}

} // namespace lc::shellcfg
