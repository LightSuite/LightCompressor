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
#include <string>
#include <vector>

#include "../app_identity.h"
#include "assoc_hash.h"
#include "shell_settings.h"

namespace lc::shellcfg {
namespace {

constexpr wchar_t kProgId[] = L"LightCompressor.Archive";
constexpr wchar_t kAppName[] = L"LightCompressor";
constexpr wchar_t kPackageName[] = L"LightCompressor.ShellExtension";
constexpr wchar_t kShellSettingsSubkey[] = L"Software\\LightCompressor\\Shell";

// Mirrors setup kAssocExts order (src/setup/setup.cpp).
struct AssocExt {
    const wchar_t* label; // e.g. L"ZIP"
    const wchar_t* ext;   // with dot, e.g. L".zip"
};
constexpr AssocExt kAssocExts[] = {
    {L"LCP", L".lcp"},         {L"ZIP", L".zip"},         {L"ZIPX", L".zipx"},
    {L"7Z", L".7z"},           {L"RAR", L".rar"},         {L"TAR", L".tar"},
    {L"TAR.GZ", L".tar.gz"},   {L"TGZ", L".tgz"},         {L"TAR.BZ2", L".tar.bz2"},
    {L"TAR.XZ", L".tar.xz"},   {L"TAR.ZST", L".tar.zst"}, {L"TAR.LZ4", L".tar.lz4"},
    {L"TAR.BR", L".tar.br"},   {L"GZ", L".gz"},           {L"BZ2", L".bz2"},
    {L"XZ", L".xz"},           {L"ZST", L".zst"},         {L"LZ4", L".lz4"},
    {L"BR", L".br"},           {L"LZMA", L".lzma"},       {L"CAB", L".cab"},
    {L"ISO", L".iso"},
};
constexpr size_t kAssocCount = std::size(kAssocExts);

// Only formats the core actually opens are listed at all, so every
// association is safe to claim as the effective default.
bool opens_in_lightcompressor(const wchar_t* ext)
{
    // Table extensions are stored lowercase.
    return std::wcscmp(ext, L".lcp") == 0 || std::wcscmp(ext, L".zip") == 0 ||
           std::wcscmp(ext, L".zipx") == 0 || std::wcscmp(ext, L".7z") == 0 ||
           std::wcscmp(ext, L".rar") == 0 || std::wcscmp(ext, L".tar") == 0 ||
           std::wcscmp(ext, L".tar.gz") == 0 || std::wcscmp(ext, L".tgz") == 0 ||
           std::wcscmp(ext, L".tar.bz2") == 0 || std::wcscmp(ext, L".tar.xz") == 0 ||
           std::wcscmp(ext, L".tar.zst") == 0 || std::wcscmp(ext, L".tar.lz4") == 0 ||
           std::wcscmp(ext, L".tar.br") == 0 || std::wcscmp(ext, L".gz") == 0 ||
           std::wcscmp(ext, L".bz2") == 0 || std::wcscmp(ext, L".xz") == 0 ||
           std::wcscmp(ext, L".zst") == 0 || std::wcscmp(ext, L".lz4") == 0 ||
           std::wcscmp(ext, L".br") == 0 || std::wcscmp(ext, L".lzma") == 0 ||
           std::wcscmp(ext, L".cab") == 0 || std::wcscmp(ext, L".iso") == 0;
}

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

void reg_delete_default_value(const wchar_t* subkey)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, nullptr);
        RegCloseKey(key);
    }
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

std::wstring read_backup_value(const std::wstring& ini, const wchar_t* key, bool& present)
{
    wchar_t buf[MAX_PATH * 4] = L"";
    const DWORD n = GetPrivateProfileStringW(L"Assoc", key, L"\x1", buf,
                                             static_cast<DWORD>(std::size(buf)), ini.c_str());
    present = !(n == 1 && buf[0] == L'\x01');
    return present ? std::wstring(buf, n) : std::wstring();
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

// Best-effort: runs a PowerShell script hidden and waits for it (setup.cpp
// semantics). Never fatal here; callers turn a bad exit into a note.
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
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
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

} // namespace

OptionsState read_state(const std::wstring& exe_path)
{
    OptionsState st;
    st.extensions.reserve(kAssocCount);
    st.assoc_on.reserve(kAssocCount);
    for (size_t i = 0; i < kAssocCount; ++i) {
        st.extensions.push_back(kAssocExts[i].label);
        std::wstring progid;
        st.assoc_on.push_back(effective_progid(kAssocExts[i].ext, progid) &&
                              lower_ws(progid) == lower_ws(kProgId));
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
                 std::wstring& note)
{
    error.clear();
    note.clear();
    // DEV sandbox: never write ProgID associations/defaults, shortcuts or
    // shell settings, and never run the PowerShell package registration.
    if (lc_dev_mode())
        return true;
    const std::wstring exe = exe_path.empty() ? module_path() : exe_path;
    const std::wstring dir = parent_dir(exe);

    // --- Associations (HKCU) ---------------------------------------------
    const std::wstring ini = backup_ini_path();
    SHCreateDirectoryExW(nullptr, parent_dir(ini).c_str(), nullptr);

    const std::wstring progid_key = std::wstring(L"Software\\Classes\\") + kProgId;
    if (!reg_set_string(HKEY_CURRENT_USER, progid_key.c_str(), nullptr, L"LightCompressor Archive") ||
        !reg_set_string(HKEY_CURRENT_USER, (progid_key + L"\\DefaultIcon").c_str(), nullptr,
                        L"\"" + exe + L"\",0") ||
        !reg_set_string(HKEY_CURRENT_USER, (progid_key + L"\\shell\\open\\command").c_str(), nullptr,
                        L"\"" + exe + L"\" \"%1\""))
        append_msg(error, L"Could not register the LightCompressor archive type for this user.");

    for (size_t i = 0; i < kAssocCount; ++i) {
        const bool on = i < state.assoc_on.size() && state.assoc_on[i];
        const std::wstring ext_key = L"Software\\Classes\\" + std::wstring(kAssocExts[i].ext);
        bool saved_present = false;
        const std::wstring saved = read_backup_value(ini, kAssocExts[i].ext + 1, saved_present);
        if (on) {
            // Save the previous ProgID once; never overwrite a saved value.
            if (!saved_present) {
                std::wstring previous;
                if (effective_progid(kAssocExts[i].ext, previous) &&
                    lower_ws(previous) == lower_ws(kProgId))
                    previous.clear(); // ours already: "no previous owner recorded"
                WritePrivateProfileStringW(L"Assoc", kAssocExts[i].ext + 1, previous.c_str(),
                                           ini.c_str());
            }
            if (!reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, kProgId))
                append_msg(error, L"Could not associate ." + std::wstring(kAssocExts[i].label) +
                                      L" with LightCompressor.");
            // The Classes value alone does not change the effective default
            // on Windows 10/11: Explorer follows the hash-protected
            // UserChoice/UserChoiceLatest key. Write it (with the verified
            // hash) so double-click really opens LightCompressor. A failure
            // here (unknown hash scheme, self-check mismatch) is reported as
            // a note, not a hard error: the registration still applied.
            else if (opens_in_lightcompressor(kAssocExts[i].ext)) {
                if (!assoc_hash::set_default(kAssocExts[i].ext, kProgId))
                    append_msg(note, L"Could not set LightCompressor as the default app for ." +
                                         std::wstring(kAssocExts[i].label) +
                                         L" (Windows kept the previous default); pick it in "
                                         L"Settings > Default apps.");
                else if (std::wcscmp(kAssocExts[i].ext, L".tar") == 0 ||
                         std::wcscmp(kAssocExts[i].ext, L".gz") == 0 ||
                         std::wcscmp(kAssocExts[i].ext, L".tgz") == 0 ||
                         std::wcscmp(kAssocExts[i].ext, L".tar.gz") == 0)
                    // Verified live: hashes validate (cssxn verifier), yet
                    // Explorer still shows the app picker for the tar/gz
                    // family on this Windows build (native ArchiveFolder
                    // handler). Only the Settings UI choice sticks there.
                    append_msg(note, L"Windows protects the .tar/.gz default: if double-click "
                                     L"shows the app picker, choose LightCompressor once in "
                                     L"Settings > Default apps for .tar, .gz, .tgz, .tar.gz.");
            }
        } else {
            // Drop our per-user choice first so the extension falls back,
            // then restore the saved previous owner when one was recorded.
            assoc_hash::clear_default(kAssocExts[i].ext, kProgId);
            if (saved_present && !saved.empty()) {
                if (!reg_set_string(HKEY_CURRENT_USER, ext_key.c_str(), nullptr, saved))
                    append_msg(error, L"Could not restore the previous handler for ." +
                                          std::wstring(kAssocExts[i].label) + L".");
                else if (!assoc_hash::set_default(kAssocExts[i].ext, saved))
                    append_msg(note, L"Could not restore the previous default app for ." +
                                         std::wstring(kAssocExts[i].label) +
                                         L"; pick it in Settings > Default apps.");
            } else {
                reg_delete_default_value(ext_key.c_str());
            }
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSH, nullptr, nullptr);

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
                append_msg(note, L"Explorer menu registration failed (exit " + std::wstring(buf) +
                                     L"); the rest of the options were applied.");
            }
        } else {
            append_msg(note, L"The Explorer menu files (LightCompressor.identity.msix / "
                             L"lcshellext.dll) are not next to the exe, so the menu was not "
                             L"registered; the rest of the options were applied.");
        }
    } else {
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
    apply_state(st, module_path(), error, note);
    return true;
}

} // namespace lc::shellcfg
