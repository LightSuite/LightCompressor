// SPDX-License-Identifier: MIT
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cwchar>
#include <string>

// DEV sandbox identity (header-only, so no TU-list changes): a renamed
// copy (LightCompressor-DEV.exe) or a --dev token (stripped in wWinMain
// before CLI/shell-verb dispatch) selects isolated data/identity. The
// exe-name check is primary; --dev is accepted for convenience. Set once
// from wWinMain before any data path, AppUserModelID, mutex or window
// class lookup; tests set it before constructing any window state.
inline bool& lc_dev_mode_storage()
{
    static bool dev = false;
    return dev;
}

inline void lc_set_dev_mode(bool dev)
{
    lc_dev_mode_storage() = dev;
}

inline bool lc_dev_mode()
{
    return lc_dev_mode_storage();
}

// Data folder leaf name under %APPDATA% for the current mode.
inline const wchar_t* lc_data_folder_name()
{
    return lc_dev_mode() ? L"LightCompressor-DEV" : L"LightCompressor";
}

inline const wchar_t* lc_mutex_name()
{
    return lc_dev_mode() ? L"Local\\LightCompressor-DEV.SingleInstance"
                         : L"Local\\LightCompressor.SingleInstance";
}

inline const wchar_t* lc_app_user_model_id()
{
    return lc_dev_mode() ? L"LightSuite.LightCompressor-DEV"
                         : L"LightSuite.LightCompressor";
}

inline const wchar_t* lc_main_window_class_name()
{
    return lc_dev_mode() ? L"LightCompressor-DEV.MainWindow"
                         : L"LightCompressor.MainWindow";
}

inline const wchar_t* lc_options_window_class_name()
{
    return lc_dev_mode() ? L"LightCompressor-DEV.OptionsWindow"
                         : L"LightCompressor.OptionsWindow";
}

inline const wchar_t* lc_shell_job_class_name()
{
    return lc_dev_mode() ? L"LightCompressor-DEV.ShellJob"
                         : L"LightCompressor.ShellJob";
}

inline const wchar_t* lc_add_archive_class_name()
{
    return lc_dev_mode() ? L"LightCompressor-DEV.AddArchive"
                         : L"LightCompressor.AddArchive";
}

inline const wchar_t* lc_title_suffix()
{
    return lc_dev_mode() ? L" (DEV)" : L"";
}

// Pure exe-path check used by wWinMain (module path): a "-DEV." component in
// the executable file name (case-insensitive) selects DEV mode.
inline bool lc_name_is_dev(const wchar_t* path)
{
    if (!path)
        return false;
    std::wstring name(path);
    for (wchar_t& c : name)
        if (c >= L'a' && c <= L'z')
            c = static_cast<wchar_t>(c - L'a' + L'A');
    return name.find(L"-DEV.") != std::wstring::npos;
}

// ---- DEV write sandbox -------------------------------------------------------
// In DEV mode every compress/extract/drag-temp write must land inside an
// explicitly injected sandbox root (absolute folder path, env LC_DEV_SANDBOX
// or lc_set_dev_sandbox_root). Empty/unresolvable root => fail closed: every
// write is refused. Prod mode ignores the wall entirely (always allowed).

inline std::wstring& lc_dev_sandbox_root_storage()
{
    static std::wstring root;
    return root;
}

inline bool lc_is_abs_path(const std::wstring& p)
{
    if (p.size() >= 3 && ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) &&
        p[1] == L':' && (p[2] == L'\\' || p[2] == L'/'))
        return true;
    return p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\';
}

// Absolute, backslash-normalized path with trailing separators stripped
// (drive root "C:\" kept); empty when the input is relative or unresolvable.
inline std::wstring lc_normalize_abs_path(const std::wstring& p)
{
    if (!lc_is_abs_path(p))
        return {};
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(),
                               nullptr);
    if (n == 0)
        return {};
    if (n >= buffer.size()) {
        buffer.resize(static_cast<size_t>(n) + 1);
        n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(),
                             nullptr);
        if (n == 0 || n >= buffer.size())
            return {};
    }
    std::wstring out(buffer.data(), n);
    for (wchar_t& c : out)
        if (c == L'/')
            c = L'\\';
    while (out.size() > 3 && out.back() == L'\\')
        out.pop_back();
    return out;
}

inline void lc_set_dev_sandbox_root(const std::wstring& root)
{
    const std::wstring normalized = lc_normalize_abs_path(root);
    lc_dev_sandbox_root_storage() = normalized;  // invalid/relative => empty (fail closed)
}

inline const std::wstring& lc_dev_sandbox_root()
{
    return lc_dev_sandbox_root_storage();
}

inline void lc_set_dev_sandbox_root_from_env()
{
    const wchar_t* const kEnv = L"LC_DEV_SANDBOX";
    const DWORD len = GetEnvironmentVariableW(kEnv, nullptr, 0);
    if (len == 0) {
        lc_set_dev_sandbox_root(std::wstring());
        return;
    }
    std::wstring value(len, L'\0');
    const DWORD got = GetEnvironmentVariableW(kEnv, value.data(), len);
    if (got == 0 || got >= len) {
        lc_set_dev_sandbox_root(std::wstring());
        return;
    }
    value.resize(got);
    lc_set_dev_sandbox_root(value);
}

inline bool lc_path_within_root(const std::wstring& full, const std::wstring& root)
{
    if (full.empty() || root.empty() || full.size() < root.size())
        return false;
    for (size_t i = 0; i < root.size(); ++i) {
        wchar_t a = full[i];
        wchar_t b = root[i];
        if (a >= L'a' && a <= L'z')
            a = static_cast<wchar_t>(a - L'a' + L'A');
        if (b >= L'a' && b <= L'z')
            b = static_cast<wchar_t>(b - L'a' + L'A');
        if (a != b)
            return false;
    }
    if (root.back() == L'\\')
        return true;  // drive/UNC root already ends at a separator boundary
    return full.size() == root.size() || full[root.size()] == L'\\';
}

// CLI verbs that write to disk: refused in DEV mode (the CLI has no sandbox
// injection, so allowing them would bypass the DEV write wall). Shared by
// the GUI entry point and the console CLI entry point.
inline bool lc_cli_verb_is_dev_blocked(const wchar_t* verb)
{
    if (!verb)
        return false;
    return std::wcscmp(verb, L"compress") == 0 || std::wcscmp(verb, L"extract") == 0 ||
           std::wcscmp(verb, L"extract-one") == 0 || std::wcscmp(verb, L"batch") == 0 ||
           std::wcscmp(verb, L"c2lcp") == 0 || std::wcscmp(verb, L"c2zip") == 0;
}

// Pure decision: should a CLI write verb be refused in this mode?
inline bool lc_cli_should_refuse(bool dev_mode, const wchar_t* verb)
{
    return dev_mode && lc_cli_verb_is_dev_blocked(verb);
}

// Removes every "--dev" token from argv in place (keeping argv[0]); returns
// true when at least one token was found.
inline bool lc_strip_dev_flag(int& argc, wchar_t** argv)
{
    if (!argv || argc < 1)
        return false;
    bool found = false;
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::wcscmp(argv[i], L"--dev") == 0) {
            found = true;
            continue;
        }
        argv[kept++] = argv[i];
    }
    argc = kept;
    return found;
}

inline bool lc_path_is_reparse_point(const std::wstring& p)
{
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// Real (final) path of an existing directory via GetFinalPathNameByHandleW,
// device prefix stripped; empty on failure.
inline std::wstring lc_final_dir_path(const std::wstring& dir)
{
    HANDLE h = CreateFileW(dir.c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    std::wstring out;
    DWORD needed = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed > 0) {
        std::wstring buffer(static_cast<size_t>(needed) + 1, L'\0');
        const DWORD n = GetFinalPathNameByHandleW(
            h, buffer.data(), static_cast<DWORD>(buffer.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n > 0 && n < buffer.size()) {
            out.assign(buffer.data(), n);
            if (out.rfind(L"\\\\?\\UNC\\", 0) == 0)
                out = L"\\\\" + out.substr(8);
            else if (out.rfind(L"\\\\?\\", 0) == 0)
                out.erase(0, 4);
            for (wchar_t& c : out)
                if (c == L'/')
                    c = L'\\';
            while (out.size() > 3 && out.back() == L'\\')
                out.pop_back();
        }
    }
    CloseHandle(h);
    return out;
}

// True when `path` may be written by the current mode: always in prod; in
// DEV only when the injected sandbox root is set, contains `path` lexically,
// and the real path (resolved through the sandbox root handle) stays under
// the real root with no junction/symlink (reparse point) on the way.
inline bool lc_dev_write_allowed(const std::wstring& path)
{
    if (!lc_dev_mode())
        return true;
    const std::wstring& root = lc_dev_sandbox_root();
    if (root.empty())
        return false;
    const std::wstring full = lc_normalize_abs_path(path);
    if (full.empty())
        return false;
    if (!lc_path_within_root(full, root))
        return false;

    // Lexical pass done. Reparse hardening (Windows only; prod never gets here).
    const DWORD root_attrs = GetFileAttributesW(root.c_str());
    if (root_attrs == INVALID_FILE_ATTRIBUTES || !(root_attrs & FILE_ATTRIBUTE_DIRECTORY))
        return true;  // root does not exist yet (pure/lexical fixtures): wall = lexical
    const std::wstring real_root = lc_final_dir_path(root);
    if (real_root.empty())
        return false;  // existing root whose real path cannot be resolved: fail closed

    // Reject any junction/symlink component at or below the root (the root
    // itself is the sandbox boundary and is resolved by handle instead).
    size_t pos = root.size();
    while (pos < full.size()) {
        while (pos < full.size() && full[pos] == L'\\')
            ++pos;
        if (pos >= full.size())
            break;
        const size_t next_sep = full.find(L'\\', pos);
        const std::wstring prefix =
            next_sep == std::wstring::npos ? full : full.substr(0, next_sep);
        if (prefix.size() > root.size() && lc_path_is_reparse_point(prefix))
            return false;
        if (next_sep == std::wstring::npos)
            break;
        pos = next_sep + 1;
    }

    // Deepest existing parent real path: since no component below the root is
    // a reparse point, the real target is the real root plus the same tail.
    const std::wstring tail = full.size() > root.size() ? full.substr(root.size()) : L"";
    std::wstring real_target = real_root;
    if (!tail.empty()) {
        if (real_target.back() == L'\\' && tail.front() == L'\\')
            real_target += tail.substr(1);
        else if (real_target.back() != L'\\' && tail.front() != L'\\')
            real_target += L"\\" + tail;
        else
            real_target += tail;
    }
    return lc_path_within_root(real_target, real_root);
}
