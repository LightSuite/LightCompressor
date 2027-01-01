#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <string>

#include <windows.h>

#include "../app_identity.h"
#include "../app_version.h"
#include "../assoc_support.h"
#include "assoc_registry.h"
#include "ui_scale.h"
#include "window_placement.h"

// Pure placeholder tests for the app shell: no window, no user state.
static int checks = 0;
static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++checks;                                                       \
        if (!(cond)) {                                                  \
            ++failures;                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

int main()
{
    CHECK(LIGHTCOMPRESSOR_VERSION_MAJOR == 0);
    CHECK(LIGHTCOMPRESSOR_VERSION_MINOR == 2);
    CHECK(LIGHTCOMPRESSOR_VERSION_PATCH == 6);
    CHECK(std::wcscmp(LIGHTCOMPRESSOR_VERSION_WIDE, L"0.2.6") == 0);
    CHECK(std::strcmp(LIGHTCOMPRESSOR_VERSION_ANSI, "0.2.6") == 0);

    // DEV identity (src/app_identity.h): off by default, DEV variants on,
    // prod variants again when switched back off.
    CHECK(!lc_dev_mode());
    CHECK(std::wstring(lc_data_folder_name()) == L"LightCompressor");
    CHECK(std::wstring(lc_mutex_name()) == L"Local\\LightCompressor.SingleInstance");
    CHECK(std::wstring(lc_app_user_model_id()) == L"LightSuite.LightCompressor");
    CHECK(std::wstring(lc_main_window_class_name()) == L"LightCompressor.MainWindow");
    CHECK(std::wstring(lc_options_window_class_name()) == L"LightCompressor.OptionsWindow");
    CHECK(std::wstring(lc_title_suffix()).empty());
    lc_set_dev_mode(true);
    CHECK(lc_dev_mode());
    CHECK(std::wstring(lc_data_folder_name()) == L"LightCompressor-DEV");
    CHECK(std::wstring(lc_mutex_name()) ==
          L"Local\\LightCompressor-DEV.SingleInstance");
    CHECK(std::wstring(lc_app_user_model_id()) == L"LightSuite.LightCompressor-DEV");
    CHECK(std::wstring(lc_main_window_class_name()) ==
          L"LightCompressor-DEV.MainWindow");
    CHECK(std::wstring(lc_options_window_class_name()) ==
          L"LightCompressor-DEV.OptionsWindow");
    CHECK(std::wstring(lc_title_suffix()) == L" (DEV)");
    lc_set_dev_mode(false);
    CHECK(!lc_dev_mode());
    CHECK(std::wstring(lc_data_folder_name()) == L"LightCompressor");
    CHECK(std::wstring(lc_mutex_name()) == L"Local\\LightCompressor.SingleInstance");
    CHECK(std::wstring(lc_app_user_model_id()) == L"LightSuite.LightCompressor");
    CHECK(std::wstring(lc_title_suffix()).empty());
    CHECK(std::wstring(lc_add_archive_class_name()) == L"LightCompressor.AddArchive");
    lc_set_dev_mode(true);
    CHECK(std::wstring(lc_add_archive_class_name()) ==
          L"LightCompressor-DEV.AddArchive");
    lc_set_dev_mode(false);

    // DEV exe-name detection helper (pure string, no filesystem).
    CHECK(!lc_name_is_dev(nullptr));
    CHECK(!lc_name_is_dev(L""));
    CHECK(!lc_name_is_dev(L"LightCompressor.exe"));
    CHECK(!lc_name_is_dev(L"C:\\dev\\LightCompressor.exe"));
    CHECK(!lc_name_is_dev(L"LightCompressor-DEV2.exe"));
    CHECK(lc_name_is_dev(L"C:\\Program Files\\LightCompressor\\LightCompressor-DEV.exe"));
    CHECK(lc_name_is_dev(L"c:\\x\\lightcompressor-dev.exe"));

    // DEV write sandbox wall. Prod mode: no wall (identical to before).
    lc_set_dev_sandbox_root(L"");
    CHECK(lc_dev_write_allowed(L"C:\\anywhere\\out.lcp"));
    CHECK(lc_dev_write_allowed(L""));
    lc_set_dev_mode(true);
    CHECK(lc_dev_sandbox_root().empty());
    // DEV without an injected root: fail closed for every write.
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L""));
    // Relative / empty root is rejected (fail closed).
    lc_set_dev_sandbox_root(L"relative\\root");
    CHECK(lc_dev_sandbox_root().empty());
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox\\out.lcp"));
    // Injected absolute root (mixed slashes / trailing separator normalized).
    lc_set_dev_sandbox_root(L"C:/FAKE/Sandbox/");
    CHECK(lc_dev_write_allowed(L"C:\\fake\\sandbox\\out.lcp"));
    CHECK(lc_dev_write_allowed(L"c:\\FAKE\\Sandbox\\sub\\dir\\a.zip"));
    CHECK(lc_dev_write_allowed(L"C:\\fake\\sandbox"));
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox2\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox-evil\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\other\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox\\..\\evil.lcp"));
    CHECK(!lc_dev_write_allowed(L"C:\\fake\\sandbox\\..\\sandbox2\\out.lcp"));
    CHECK(lc_dev_write_allowed(L"C:\\fake\\sandbox\\..\\sandbox\\ok.lcp"));
    CHECK(!lc_dev_write_allowed(L"relative\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L"C:relative\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L""));
    // Drive root as sandbox: everything on that drive only.
    lc_set_dev_sandbox_root(L"C:\\");
    CHECK(lc_dev_write_allowed(L"C:\\out.lcp"));
    CHECK(lc_dev_write_allowed(L"c:\\folder\\out.lcp"));
    CHECK(!lc_dev_write_allowed(L"D:\\out.lcp"));
    lc_set_dev_sandbox_root(L"");
    lc_set_dev_mode(false);
    CHECK(lc_dev_write_allowed(L"C:\\anywhere\\out.lcp"));

    // CLI DEV wall (shared helper used by cli_main.cpp and main.cpp): write
    // verbs refused in DEV only; read-only/list/bench/help/version stay.
    CHECK(!lc_cli_should_refuse(false, L"compress"));
    lc_set_dev_mode(true);
    CHECK(lc_cli_should_refuse(true, L"compress"));
    CHECK(lc_cli_should_refuse(lc_dev_mode(), L"extract"));
    CHECK(lc_cli_should_refuse(true, L"extract-one"));
    CHECK(lc_cli_should_refuse(true, L"batch"));
    CHECK(lc_cli_should_refuse(true, L"c2lcp"));
    CHECK(lc_cli_should_refuse(true, L"c2zip"));
    CHECK(!lc_cli_should_refuse(true, L"list"));
    CHECK(!lc_cli_should_refuse(true, L"test"));
    CHECK(!lc_cli_should_refuse(true, L"bench"));
    CHECK(!lc_cli_should_refuse(true, L"help"));
    CHECK(!lc_cli_should_refuse(true, L"--help"));
    CHECK(!lc_cli_should_refuse(true, L"--version"));
    CHECK(!lc_cli_should_refuse(true, L"-V"));
    CHECK(!lc_cli_should_refuse(true, nullptr));
    {
        wchar_t a0[] = L"LightCompressor-cli.exe";
        wchar_t a1[] = L"--dev";
        wchar_t a2[] = L"--version";
        wchar_t a3[] = L"--dev";
        wchar_t* av[] = { a0, a1, a2, a3 };
        int ac = 4;
        CHECK(lc_strip_dev_flag(ac, av));
        CHECK(ac == 2);
        CHECK(std::wcscmp(av[0], L"LightCompressor-cli.exe") == 0);
        CHECK(std::wcscmp(av[1], L"--version") == 0);
    }
    lc_set_dev_mode(false);

    // DEV write wall rejects a junction inside the sandbox root (real path).
    {
        wchar_t tmp[MAX_PATH] = {};
        const DWORD tl = GetTempPathW(MAX_PATH, tmp);
        bool fixture_ok = tl > 0 && tl < MAX_PATH;
        const std::wstring base = std::wstring(tmp) + L"LightCompressor-reparse-test-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring root = base + L"\\sandbox";
        const std::wstring outside = base + L"\\outside";
        const std::wstring link = root + L"\\link";
        if (fixture_ok)
            fixture_ok = CreateDirectoryW(base.c_str(), nullptr) &&
                         CreateDirectoryW(root.c_str(), nullptr) &&
                         CreateDirectoryW(outside.c_str(), nullptr);
        bool junction_ok = false;
        if (fixture_ok) {
            std::wstring cmd = L"cmd.exe /d /c mklink /J \"" + link + L"\" \"" + outside + L"\"";
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                               nullptr, nullptr, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 15000);
                DWORD code = 1;
                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                junction_ok = code == 0 && lc_path_is_reparse_point(link);
            }
        }
        CHECK(fixture_ok);
        CHECK(junction_ok);
        if (fixture_ok && junction_ok) {
            lc_set_dev_sandbox_root(root);
            lc_set_dev_mode(true);
            CHECK(lc_dev_write_allowed(root + L"\\out.lcp"));
            CHECK(lc_dev_write_allowed(root + L"\\sub\\out.lcp"));
            CHECK(!lc_dev_write_allowed(link));
            CHECK(!lc_dev_write_allowed(link + L"\\evil.lcp"));
            CHECK(!lc_dev_write_allowed(root + L"\\link\\..\\..\\outside\\evil.lcp"));
            lc_set_dev_sandbox_root(L"");
            lc_set_dev_mode(false);
        }
        if (fixture_ok) {
            if (junction_ok)
                RemoveDirectoryW(link.c_str());
            RemoveDirectoryW(outside.c_str());
            RemoveDirectoryW(root.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }

    // Supported association registration: pure validation helpers only (no
    // hash-forging engines, no registry access in tests).
    {
        using namespace lc::assocreg;
        CHECK(valid_progid(L"LightCompressor.Archive"));
        CHECK(!valid_progid(nullptr));
        CHECK(!valid_progid(L""));
        CHECK(!valid_progid(L"bad\\progid"));
        CHECK(!valid_progid(L"bad/progid"));
        CHECK(!valid_progid(L"bad:progid"));
        CHECK(progid_equal(L"LightCompressor.Archive", L"lightcompressor.archive"));
        CHECK(!progid_equal(L"LightCompressor.Archive", L"WinRAR.ZIP"));
        CHECK(is_own_choice(L"lightcompressor.archive", L"LightCompressor.Archive"));
        CHECK(!is_own_choice(L"WinRAR.ZIP", L"LightCompressor.Archive"));
        CHECK(!is_own_choice(L"", L"LightCompressor.Archive"));
        CHECK(!is_own_choice(L"LightCompressor.Archive", L""));

        CHECK(valid_extension(L".zip"));
        CHECK(valid_extension(L".tar.gz"));
        CHECK(valid_extension(L".001"));
        CHECK(!valid_extension(nullptr));
        CHECK(!valid_extension(L""));
        CHECK(!valid_extension(L"zip"));
        CHECK(!valid_extension(L"."));
        CHECK(!valid_extension(L".."));
        CHECK(!valid_extension(L".a\\b"));
        CHECK(!valid_extension(L".a/b"));
        CHECK(!valid_extension(L".a:b"));
        CHECK(!valid_extension(L".a..b"));
        CHECK(!valid_extension(L".a."));
        for (const lc::assoc::AssocExt& a : lc::assoc::kInstallAssocExts)
            CHECK(valid_extension(a.ext));
    }

    // Association/support list audit (docs/formats-support.md): every offered
    // extension is truly openable; unsupported legacy formats are absent from
    // the shared install/shell list and from the deployed shell manifest.
    {
        using namespace lc::assoc;
        CHECK(kInstallAssocCount == 22);
        const wchar_t* const writable[] = {
            L".lcp", L".zip", L".zipx", L".7z", L".tar", L".tar.gz", L".tgz",
            L".tar.bz2", L".tar.xz", L".tar.zst", L".tar.lz4", L".tar.br", L".gz",
            L".bz2", L".xz", L".zst", L".lz4", L".br", L".cab"};
        for (const wchar_t* ext : writable)
            CHECK(is_supported_ext(ext));
        const wchar_t* const read_only[] = {L".rar", L".lzma", L".iso"};
        for (const wchar_t* ext : read_only)
            CHECK(is_supported_ext(ext));
        CHECK(is_supported_ext(L".001"));
        const wchar_t* const unsupported[] = {L".tz", L".z", L".lzh", L".lz"};
        for (const wchar_t* ext : unsupported)
            CHECK(!is_supported_ext(ext));
        for (const AssocExt& a : kInstallAssocExts) {
            const bool ro = std::wcscmp(a.ext, L".rar") == 0 ||
                            std::wcscmp(a.ext, L".lzma") == 0 ||
                            std::wcscmp(a.ext, L".iso") == 0;
            CHECK(a.writable == !ro);
        }

        // Deployed shell manifest must mirror the shared list and never offer
        // unsupported formats in open-with or context-menu registrations.
        wchar_t exe[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::string manifest;
        if (n > 0 && n < MAX_PATH) {
            std::wstring dir(exe, n);
            const size_t slash = dir.find_last_of(L"\\/");
            if (slash != std::wstring::npos)
                dir.resize(slash);
            const std::wstring path = dir + L"\\..\\resources\\shellext\\AppxManifest.xml";
            std::ifstream in(path.c_str(), std::ios::binary);
            if (in)
                manifest.assign(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
        }
        CHECK(!manifest.empty());
        auto has = [&](const std::string& needle) {
            return manifest.find(needle) != std::string::npos;
        };
        auto narrow = [](const wchar_t* s) {
            std::string out;
            for (; s && *s; ++s)
                out.push_back(static_cast<char>(*s));
            return out;
        };
        // Manifest schema allows single-dot extensions only; multi-dot tar
        // variants are associated by setup/shell_settings explicitly.
        for (const AssocExt& a : kInstallAssocExts) {
            const std::wstring ext = a.ext;
            if (ext.find(L'.', 1) != std::wstring::npos)
                continue;
            CHECK(has("<uap:FileType>" + narrow(a.ext) + "</uap:FileType>"));
        }
        CHECK(has("<uap:FileType>.001</uap:FileType>"));
        for (const wchar_t* ext : unsupported) {
            CHECK(!has("<uap:FileType>" + narrow(ext) + "</uap:FileType>"));
            CHECK(!has("Type=\"" + narrow(ext) + "\""));
        }
        // Context menu: one generic (*/Directory) command with a shared
        // LightSuite Verb Id prefix so Windows groups Light apps together in
        // alphabetical order; per-command GetState hides unsupported types.
        CHECK(has("<desktop5:ItemType Type=\"*\">"));
        CHECK(has("<desktop5:ItemType Type=\"Directory\">"));
        CHECK(has("desktop5:Verb Id=\"LightSuiteLightCompressor\""));
        CHECK(!has("<desktop5:Verb Id=\"LightCompressor\""));
        CHECK(!has("<desktop5:ItemType Type=\".zip\">"));
    }

    // Supported association claims: empty request list is a no-op and clears
    // stale results; unsafe extensions/ProgIDs are rejected without touching
    // the registry.
    {
        std::vector<lc::assocreg::ClaimRequest> reqs;
        std::vector<bool> out{true};
        CHECK(!lc::assocreg::apply_claims(reqs, out, false));
        CHECK(out.empty());
        reqs.push_back(lc::assocreg::ClaimRequest{L"..\\evil", L"LightCompressor.Archive", true});
        CHECK(!lc::assocreg::apply_claims(reqs, out, false));
        CHECK(out.size() == 1 && !out[0]);
        reqs.clear();
        reqs.push_back(lc::assocreg::ClaimRequest{L".lc-no-such-ext", L"", true});
        CHECK(!lc::assocreg::apply_claims(reqs, out, false));
        CHECK(out.size() == 1 && !out[0]);
    }

    // Resolution-adaptive UI DPI (1024x640 logical main window).
    CHECK(resolve_ui_dpi(96, 1920, 1040, 1024, 640) == 96);
    CHECK(resolve_ui_dpi(96, 3840, 2120, 1024, 640) == 196);
    CHECK(resolve_ui_dpi(144, 3840, 2120, 1024, 640) == 196);
    CHECK(resolve_ui_dpi(96, 1366, 728, 1024, 640) == 96);
    CHECK(resolve_ui_dpi(144, 1920, 1040, 1024, 640) == 139);
    CHECK(resolve_ui_dpi(96, 2560, 1400, 1024, 640) == 129);
    CHECK(resolve_ui_dpi(144, 2560, 1400, 1024, 640) == 144);
    CHECK(resolve_ui_dpi(0, 1920, 1040, 1024, 640) == 96);
    CHECK(resolve_ui_dpi(-1, 0, 0, 1024, 640) == 96);

    // Window placement clamp: centered default, off-screen pulled in, sizes
    // clamped to the work area, negative-monitor coordinates preserved.
    {
        using lc::placement::WindowPlacement;
        WindowPlacement p;
        p.w = 1024;
        p.h = 640;
        WindowPlacement c = lc::placement::clamp_window_placement(p, 0, 0, 1920, 1040);
        CHECK(c.position_set);
        CHECK(c.x == (1920 - 1024) / 2);
        CHECK(c.y == (1040 - 640) / 2);
        WindowPlacement off;
        off.x = 5000;
        off.y = -3000;
        off.w = 2000;
        off.h = 1500;
        off.position_set = true;
        c = lc::placement::clamp_window_placement(off, 0, 0, 1920, 1040);
        CHECK(c.w == 1920 && c.h == 1040);
        CHECK(c.x == 0 && c.y == 0);
        WindowPlacement left;
        left.x = -1920;
        left.y = 0;
        left.w = 1024;
        left.h = 640;
        left.position_set = true;
        c = lc::placement::clamp_window_placement(left, -1920, 0, 0, 1040);
        CHECK(c.x == -1920 && c.y == 0);
        WindowPlacement tiny;
        tiny.w = 100;
        tiny.h = 100;
        c = lc::placement::clamp_window_placement(tiny, 0, 0, 800, 500, 940, 600);
        CHECK(c.w == 800 && c.h == 500);
        CHECK(c.x == 0 && c.y == 0);
        tiny.maximized = true;
        c = lc::placement::clamp_window_placement(tiny, 0, 0, 1920, 1040);
        CHECK(c.maximized);
    }

    if (failures != 0) {
        std::fprintf(stderr, "TEST_FAILED %d of %d checks\n", failures, checks);
        return 1;
    }
    std::printf("TEST_OK %d checks\n", checks);
    return 0;
}

