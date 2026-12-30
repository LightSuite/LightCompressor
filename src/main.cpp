#include <cstdio>
#include <cwchar>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <commctrl.h>

#include "app_identity.h"
#include "app_version.h"
#include "lc_api.h"
#include "platform/shell_settings.h"
#include "text.h"
#include "ui/main_window.h"
#include "ui/progress_dialog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

void enable_per_monitor_dpi()
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32)
        return;
    using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto set_context = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
        reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
    if (set_context) {
        if (set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
            return;
        if (GetLastError() == ERROR_ACCESS_DENIED)
            return;
    }
    using SetProcessDpiAwareFn = BOOL(WINAPI*)();
    auto set_aware = reinterpret_cast<SetProcessDpiAwareFn>(
        reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDPIAware")));
    if (set_aware)
        set_aware();
}

// GUI-subsystem binaries have no console of their own: attach to the parent
// terminal (when launched from one) so printf output from the CLI works.
// Returns true when a parent console was attached (terminal launch);
// false when launched without one (Explorer/shell verb) — those jobs get
// the native Windows progress dialog instead of silent console output.
bool attach_parent_console()
{
    const bool attached = AttachConsole(ATTACH_PARENT_PROCESS) != FALSE;
    if (attached) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    }
    (void)LIGHTCOMPRESSOR_VERSION_ANSI;
    return attached;
}

// A renamed copy (LightCompressor-DEV.exe) runs in dev mode even without
// --dev. Case-insensitive "-DEV." check on the full module path.
bool exe_name_is_dev()
{
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0)
        return false;
    if (len < std::size(buf))
        buf[len] = L'\0';
    else
        buf[std::size(buf) - 1] = L'\0';
    return lc_name_is_dev(buf);
}

// CLI verbs that write to disk are refused in DEV mode: the CLI has no
// sandbox injection, so allowing it would bypass the DEV write wall.
bool is_dev_blocked_write_verb(const wchar_t* arg)
{
    return lc_cli_verb_is_dev_blocked(arg);
}

bool is_cli_command(const wchar_t* arg)
{
    // Core CLI verbs (lc::run_cli) plus the shell-integration contract verbs
    // from docs/shell-integration.md section "CLI contract".
    return wcscmp(arg, L"compress") == 0 || wcscmp(arg, L"extract") == 0 ||
           wcscmp(arg, L"list") == 0 || wcscmp(arg, L"test") == 0 ||
           wcscmp(arg, L"bench") == 0 || wcscmp(arg, L"batch") == 0 ||
           wcscmp(arg, L"open") == 0 || wcscmp(arg, L"add") == 0 ||
           wcscmp(arg, L"c2lcp") == 0 || wcscmp(arg, L"c2zip") == 0 ||
           wcscmp(arg, L"--version") == 0 || wcscmp(arg, L"-V") == 0 ||
           wcscmp(arg, L"--help") == 0 || wcscmp(arg, L"-h") == 0 ||
           wcscmp(arg, L"help") == 0;
}

// Target path for the native progress dialog title: first positional
// argument, skipping flags that take a value (same contract as CLI parsing).
std::wstring shell_job_target_path(int argc, wchar_t** argv)
{
    for (int i = 2; i < argc; ++i) {
        if (wcscmp(argv[i], L"-P") == 0 || wcscmp(argv[i], L"--profile") == 0 ||
            wcscmp(argv[i], L"-o") == 0 || wcscmp(argv[i], L"--output") == 0 ||
            wcscmp(argv[i], L"-d") == 0 || wcscmp(argv[i], L"--dest") == 0 ||
            wcscmp(argv[i], L"--to") == 0 || wcscmp(argv[i], L"--threads") == 0 ||
            wcscmp(argv[i], L"--level") == 0 || wcscmp(argv[i], L"--list") == 0) {
            ++i;
            continue;
        }
        if (argv[i][0] != L'-')
            return argv[i];
    }
    return {};
}

// Shell-launched jobs (Explorer cascade, no console) run in-process with the
// native Windows IProgressDialog owned by this main STA thread, which pumps
// its messages and applies progress updates while the job runs on a worker.
// The owner HWND is null here because this path has no application window;
// the dialog still carries the native Cancel button and taskbar presence.
int run_shell_job_progress(int argc, wchar_t** argv, const wchar_t* verb)
{
    lc::ui::ComStaScope com_scope;
    const bool extracting = wcscmp(verb, L"extract") == 0 || wcscmp(verb, L"extract-one") == 0;
    const std::wstring target = shell_job_target_path(argc, argv);
    const std::wstring title = extracting ? lc::ui::progress_extract_title(target)
                                           : lc::ui::progress_archive_title(target);
    lc::ui::ExtractionProgressSession progress;
    progress.start(nullptr, title);
    std::atomic<bool> done{false};
    int rc = 1;
    std::thread worker([&]() {
        rc = lc::run_cli_with_progress(argc, argv, [&](const lc::Progress& p) {
            const std::wstring current(p.current_file.begin(), p.current_file.end());
            progress.report(current, p.done_bytes, p.total_bytes);
            return !progress.cancelled();
        });
        done.store(true);
    });
    while (!done.load()) {
        progress.pump();
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(20);
    }
    worker.join();
    progress.finish();
    return rc;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command)
{
    enable_per_monitor_dpi();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    struct ArgvGuard {
        LPWSTR* argv = nullptr;
        ~ArgvGuard()
        {
            if (argv)
                LocalFree(argv);
        }
    } guard{argv};

    // DEV detection before AppUserModelID/mutex/CLI dispatch: exe name is
    // primary (-DEV.), a --dev token anywhere is accepted and stripped by
    // compacting argv, so `LightCompressor-DEV.exe --dev -something` (and
    // `--dev compress ...`) parses identically to prod.
    bool dev_mode = exe_name_is_dev();
    if (argv) {
        int kept = 1;
        for (int i = 1; i < argc; ++i) {
            if (std::wcscmp(argv[i], L"--dev") == 0) {
                dev_mode = true;
                continue;
            }
            argv[kept++] = argv[i];
        }
        argc = kept;
    }
    // Dev mode must be known before any data path, identity or window-class
    // lookup: it swaps in isolated folders/names so a DEV instance can run
    // beside prod without touching its data or registration.
    lc_set_dev_mode(dev_mode);
    if (dev_mode)
        lc_set_dev_sandbox_root_from_env();  // empty/invalid => all writes refused

    if (dev_mode) {
        // Fail closed: a DEV instance whose isolated config dir cannot be
        // resolved must abort, never fall back to prod %APPDATA% data.
        wchar_t buffer[MAX_PATH] = {};
        const std::wstring leaf = lc_data_folder_name();
        std::wstring dir;
        if (SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buffer) == S_OK && buffer[0]) {
            dir = std::wstring(buffer) + L"\\" + leaf;
            while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
                dir.pop_back();
        }
        const bool ends_dev =
            dir.size() >= leaf.size() &&
            dir.compare(dir.size() - leaf.size(), leaf.size(), leaf) == 0 &&
            leaf.find(L"-DEV") != std::wstring::npos;
        if (!ends_dev) {
            MessageBoxW(nullptr,
                        L"LightCompressor DEV could not resolve its isolated config folder. "
                        L"Aborting instead of touching the prod app's data.",
                        L"LightCompressor DEV", MB_ICONERROR | MB_OK);
            return 1;
        }
    }

    SetCurrentProcessExplicitAppUserModelID(lc_app_user_model_id());

    std::vector<std::wstring> initial_paths;
    if (argv && argc > 1) {
        // Shell "open"/"add" verbs launch the GUI seeded with the paths
        // (open = browse the archive, add = compress list); the verb
        // itself is skipped, flags and their values are dropped.
        const bool shell_gui_verb =
            std::wcscmp(argv[1], L"open") == 0 || std::wcscmp(argv[1], L"add") == 0;
        if (shell_gui_verb) {
            for (int i = 2; i < argc; ++i) {
                if (argv[i][0] == L'-') {
                    if (std::wcscmp(argv[i], L"--list") == 0 && i + 1 < argc)
                        ++i;  // huge selections: GUI list seeding is best-effort
                    continue;
                }
                initial_paths.emplace_back(argv[i]);
            }
        } else if (is_cli_command(argv[1])) {
            if (dev_mode && is_dev_blocked_write_verb(argv[1])) {
                if (attach_parent_console())
                    std::fwprintf(stderr,
                                  L"LightCompressor DEV: CLI write verb '%ls' is disabled in "
                                  L"DEV mode.\n",
                                  argv[1]);
                return 1;
            }
            const bool attached = attach_parent_console();
            const bool job_verb = std::wcscmp(argv[1], L"compress") == 0 ||
                                  std::wcscmp(argv[1], L"c2lcp") == 0 ||
                                  std::wcscmp(argv[1], L"c2zip") == 0 ||
                                  std::wcscmp(argv[1], L"extract") == 0 ||
                                  std::wcscmp(argv[1], L"extract-one") == 0;
            wchar_t force_buf[8] = L"";
            const bool forced =
                GetEnvironmentVariableW(L"LC_FORCE_PROGRESS", force_buf, 8) > 0;
            if (job_verb && (forced || !attached))
                return run_shell_job_progress(argc, argv, argv[1]);
            return lc::run_cli(argc, argv);
        }
        // Non-verb arguments are paths (file-association "open" style):
        // seed the GUI list with them.
        if (!shell_gui_verb) {
            for (int i = 1; i < argc; ++i) {
                if (argv[i][0] != L'-')
                    initial_paths.emplace_back(argv[i]);
            }
        }
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, lc_mutex_name());
    if (dev_mode && !mutex) {
        MessageBoxW(nullptr,
                    L"LightCompressor DEV could not create its single-instance mutex. "
                    L"Aborting instead of risking the prod app's instance.",
                    L"LightCompressor DEV", MB_ICONERROR | MB_OK);
        return 1;
    }
    // Plain launches (no paths) restore the running window. Launches with
    // paths (file associations, shell Open/Add) open a NEW window seeded
    // with those paths, so opening a second archive shows that archive
    // instead of silently discarding it behind the first window.
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS && initial_paths.empty()) {
        HWND existing = FindWindowW(lc_main_window_class_name(), nullptr);
        if (existing) {
            DWORD existing_pid = 0;
            GetWindowThreadProcessId(existing, &existing_pid);
            if (existing_pid)
                AllowSetForegroundWindow(existing_pid);
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(mutex);
        return 0;
    }

    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
        MessageBoxW(nullptr, L"LightCompressor could not initialize GDI+.", L"LightCompressor",
                    MB_ICONERROR | MB_OK);
        if (mutex)
            CloseHandle(mutex);
        return 1;
    }

    if (!text_init()) {
        MessageBoxW(nullptr, L"LightCompressor could not initialize DirectWrite text rendering.",
                    L"LightCompressor", MB_ICONERROR | MB_OK);
        Gdiplus::GdiplusShutdown(token);
        if (mutex)
            CloseHandle(mutex);
        return 1;
    }

    int exit_code = 0;
    {
        lc::ui::ComStaScope com_scope;
        MainWindow window;
        std::thread pending_assoc_thread;
        if (window.create(instance)) {
            if (!initial_paths.empty())
                window.add_initial_paths(initial_paths);
            window.show(show_command);
            // First launch after installation: apply the installer's pending
            // file associations as this user (exactly once) on a background
            // worker after the window is shown, so startup never freezes on
            // registry/hash work. apply_state initializes COM itself.
            pending_assoc_thread = std::thread([]() {
                (void)lc::shellcfg::apply_pending_associations();
            });
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (pending_assoc_thread.joinable())
                pending_assoc_thread.join();
            exit_code = static_cast<int>(msg.wParam);
        } else {
            MessageBoxW(nullptr, L"LightCompressor could not create its main window.",
                        L"LightCompressor", MB_ICONERROR | MB_OK);
            exit_code = 1;
        }
    }

    text_shutdown();
    Gdiplus::GdiplusShutdown(token);
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return exit_code;
}
