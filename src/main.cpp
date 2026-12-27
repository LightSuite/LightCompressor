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
#include "ui/theme.h"
#include "ui/gfx.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windowsx.h>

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
// the small progress window instead of silent console output.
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

// ---- Shell job progress window (WinRAR-style mini window, Light theme) ------
// Shown when a job verb (c2lcp/c2zip/extract/...) is launched without a
// console (Explorer cascade): the job runs on a worker thread driving
// run_cli_with_progress; this window shows phase/current file, a bar,
// percent and elapsed time, and offers Cancel. Fully custom-painted with
// the Light family Canvas/theme (same look as the main window).

struct ShellJobState {
    std::mutex mutex;
    std::string phase;
    std::wstring current;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    double fraction = -1.0;
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    int result = 1;
    std::thread worker;
    std::chrono::steady_clock::time_point started;
};

ShellJobState* g_shell_job = nullptr;
std::wstring g_job_section_text;
bool g_job_failed = false;
bool g_job_hover_cancel = false;
bool g_job_cancelled = false;
HWND g_job_hwnd = nullptr;
int g_job_dpi = 96;
Canvas g_job_canvas;
Theme g_job_theme;
UiFont g_job_font_section;
UiFont g_job_font_label;
UiFont g_job_font_small;
UiFont g_job_font_button;
UiFont g_job_font_icon;
int g_job_cancel_l = 0, g_job_cancel_t = 0, g_job_cancel_r = 0, g_job_cancel_b = 0;
std::wstring g_job_file_text;
std::wstring g_job_status_text;
double g_job_fraction = -1.0;
bool g_job_show_cancel = true;
std::wstring g_job_button_label = L"Cancel";

int job_scale(int logical)
{
    return MulDiv(logical, g_job_dpi, 96);
}

std::wstring job_base_name(const std::wstring& p)
{
    const std::size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

std::wstring job_widen_phase(const std::string& s)
{
    return std::wstring(s.begin(), s.end());
}

void job_snapshot(std::wstring& file_text, std::wstring& status_text, double& frac)
{
    ShellJobState* job = g_shell_job;
    if (!job) {
        frac = -1.0;
        return;
    }
    std::string phase;
    std::wstring current;
    std::uint64_t done = 0, total = 0;
    {
        std::lock_guard<std::mutex> lock(job->mutex);
        phase = job->phase;
        current = job->current;
        done = job->done;
        total = job->total;
        frac = job->fraction;
    }
    if (g_job_failed) {
        file_text = L"The operation failed.";
        status_text.clear();
        return;
    }
    if (g_job_cancelled) {
        file_text = L"Cancelling…";
    } else if (!current.empty()) {
        file_text = job_base_name(current);
    } else if (!phase.empty()) {
        file_text = job_widen_phase(phase);
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - job->started).count();
    wchar_t buf[128] = L"";
    const int pct = frac >= 0.0 ? static_cast<int>(frac * 100.0 + 0.5) : 0;
    swprintf(buf, std::size(buf), L"%d%%  elapsed %d:%02d", pct,
             static_cast<int>(elapsed) / 60, static_cast<int>(elapsed) % 60);
    if (total > 0) {
        wchar_t extra[64] = L"";
        swprintf(extra, std::size(extra), L"  %llu / %llu MB",
                 static_cast<unsigned long long>(done / (1024 * 1024)),
                 static_cast<unsigned long long>(total / (1024 * 1024)));
        wcscat(buf, extra);
    }
    status_text = buf;
}

void job_paint(HDC target = nullptr)
{
    if (!g_job_hwnd)
        return;
    PAINTSTRUCT ps{};
    HDC dc = target ? target : BeginPaint(g_job_hwnd, &ps);
    if (!dc) {
        return;
    }
    RECT client{};
    GetClientRect(g_job_hwnd, &client);
    const int w = client.right - client.left;
    const int h = client.bottom - client.top;
    if (w <= 0 || h <= 0 ||
        !g_job_canvas.begin(dc, w, h, g_job_theme.bg, g_job_dpi)) {
        if (!target)
            EndPaint(g_job_hwnd, &ps);
        return;
    }
    const int S16 = job_scale(16), S12 = job_scale(12), S8 = job_scale(8);
    const int radius = job_scale(8);

    auto pt_in = [&](int l, int t, int r, int b, const POINT& p) {
        return p.x >= l && p.x < r && p.y >= t && p.y < b;
    };
    POINT cursor{};
    GetCursorPos(&cursor);
    ScreenToClient(g_job_hwnd, &cursor);

    // Card.
    g_job_canvas.boxed(S16, S16, w - S16, h - S16, radius, g_job_theme.card,
                       g_job_theme.border);
    const int card_l = S16 + S12, card_r = w - S16 - S12;
    int y = S16 + S12;

    // Section title = window role text (e.g. "Creating archive").
    g_job_canvas.text(g_job_font_section, g_job_section_text,
                      {card_l, y, card_r, y + job_scale(18)}, DT_LEFT | DT_VCENTER,
                      g_job_theme.text);
    y += job_scale(24);

    // Current file line.
    g_job_canvas.text(g_job_font_label, g_job_file_text,
                      {card_l, y, card_r, y + job_scale(18)}, DT_LEFT | DT_VCENTER,
                      g_job_theme.text2);
    y += job_scale(26);

    // Progress bar (accent fill on track).
    {
        const int track_t = y, track_b = y + job_scale(5);
        g_job_canvas.round_fill(card_l, track_t, card_r, track_b, job_scale(3),
                                g_job_fraction > 0.0 ? g_job_theme.track
                                                     : g_job_theme.border);
        const double fraction = std::clamp(g_job_fraction, 0.0, 1.0);
        if (fraction > 0.0) {
            const int fill_r =
                card_l + static_cast<int>((card_r - card_l) * fraction);
            g_job_canvas.round_fill(card_l, track_t,
                                    std::max<int>(fill_r, card_l + job_scale(8)),
                                    track_b, job_scale(4), g_job_theme.accent);
        }
        y = track_b + S12;
    }

    // Status line (percent + elapsed + MB).
    g_job_canvas.text(g_job_font_small, g_job_status_text,
                      {card_l, y, card_r, y + job_scale(16)}, DT_LEFT | DT_VCENTER,
                      g_job_theme.accent);
    y += job_scale(22);

    // Cancel / Close button (custom, accent = cancel, neutral = close).
    g_job_cancel_l = card_r - job_scale(96);
    g_job_cancel_t = h - S16 - job_scale(30);
    g_job_cancel_r = card_r;
    g_job_cancel_b = g_job_cancel_t + job_scale(26);
    const RECT btn{g_job_cancel_l, g_job_cancel_t, g_job_cancel_r, g_job_cancel_b};
    const bool hover = pt_in(g_job_cancel_l, g_job_cancel_t, g_job_cancel_r,
                             g_job_cancel_b, cursor);
    const bool accent = g_job_button_label == L"Cancel";
    if (accent) {
        const COLORREF fill =
            hover ? blend_color(g_job_theme.accent, g_job_theme.dark ? RGB(255, 255, 255)
                                                                      : RGB(0, 0, 0),
                                  0.10)
                  : g_job_theme.accent;
        g_job_canvas.boxed(btn.left, btn.top, btn.right, btn.bottom, radius, fill,
                           g_job_theme.accent);
        g_job_canvas.text(g_job_font_button, g_job_button_label, btn,
                          DT_CENTER | DT_VCENTER, g_job_theme.on_accent);
    } else {
        g_job_canvas.boxed(btn.left, btn.top, btn.right, btn.bottom, radius,
                           hover ? g_job_theme.hover : g_job_theme.control,
                           blend_color(g_job_theme.border, g_job_theme.text2, 0.45));
        g_job_canvas.text(g_job_font_button, g_job_button_label, btn,
                          DT_CENTER | DT_VCENTER, g_job_theme.text);
    }

    g_job_canvas.end(0, 0);
    if (!target)
        EndPaint(g_job_hwnd, &ps);
}

void job_update_snapshot()
{
    if (!g_shell_job)
        return;
    double frac = -1.0;
    job_snapshot(g_job_file_text, g_job_status_text, frac);
    g_job_fraction = frac;
    if (g_job_hwnd && IsWindowVisible(g_job_hwnd))
        InvalidateRect(g_job_hwnd, nullptr, FALSE);
}

LRESULT CALLBACK shell_job_wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CREATE: {
        g_job_hwnd = hwnd;
        g_job_theme = load_theme();
        g_job_dpi = GetDpiForWindow(hwnd);
        if (g_job_dpi <= 0)
            g_job_dpi = 96;
        g_job_font_section = make_ui_font(13, 600, L"Segoe UI Variable Text", g_job_dpi);
        g_job_font_label = make_ui_font(12, 400, L"Segoe UI Variable Text", g_job_dpi);
        g_job_font_small = make_ui_font(11, 400, L"Segoe UI Variable Text", g_job_dpi);
        g_job_font_button = make_ui_font(12, 600, L"Segoe UI Variable Text", g_job_dpi);
        g_job_font_icon = make_icon_font(16, g_job_dpi);
        SetTimer(hwnd, 1, 80, nullptr);
        return 0;
    }
    case WM_TIMER:
        job_update_snapshot();
        return 0;
    case WM_MOUSEMOVE: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const bool hover = pt.x >= g_job_cancel_l && pt.x < g_job_cancel_r &&
                           pt.y >= g_job_cancel_t && pt.y < g_job_cancel_b;
        if (hover != g_job_hover_cancel) {
            g_job_hover_cancel = hover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (pt.x >= g_job_cancel_l && pt.x < g_job_cancel_r && pt.y >= g_job_cancel_t &&
            pt.y < g_job_cancel_b) {
            if (g_job_failed) {
                DestroyWindow(hwnd);
            } else if (g_shell_job && !g_job_cancelled) {
                g_shell_job->cancel.store(true);
                g_job_cancelled = true;
                g_job_button_label = L"Cancelling…";
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_PAINT:
        job_paint();
        return 0;
    case WM_PRINTCLIENT:
        job_paint(reinterpret_cast<HDC>(wparam));
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        if (g_shell_job && !g_shell_job->finished.load() && !g_job_failed) {
            g_shell_job->cancel.store(true);
            return 0;  // destroyed by the pump loop once the job stops
        }
        DestroyWindow(hwnd);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

void job_mark_failed()
{
    g_job_failed = true;
    g_job_button_label = L"Close";
    g_job_show_cancel = true;
    SetWindowTextW(g_job_hwnd,
                   (std::wstring(L"LightCompressor") + lc_title_suffix()).c_str());
    job_update_snapshot();
    InvalidateRect(g_job_hwnd, nullptr, FALSE);
}

int run_shell_job_window(int argc, wchar_t** argv, const wchar_t* verb)
{
    // Title from the verb + first positional argument (flags with values
    // like -P/-o/--to are skipped along with their values).
    std::wstring target;
    for (int i = 2; i < argc; ++i) {
        if (wcscmp(argv[i], L"-P") == 0 || wcscmp(argv[i], L"--profile") == 0 ||
            wcscmp(argv[i], L"-o") == 0 || wcscmp(argv[i], L"--output") == 0 ||
            wcscmp(argv[i], L"-d") == 0 || wcscmp(argv[i], L"--dest") == 0 ||
            wcscmp(argv[i], L"--to") == 0 || wcscmp(argv[i], L"--threads") == 0 ||
            wcscmp(argv[i], L"--level") == 0 || wcscmp(argv[i], L"--list") == 0) {
            ++i;
            continue;
        }
        if (argv[i][0] != L'-') {
            target = argv[i];
            break;
        }
    }
    const bool extracting = wcscmp(verb, L"extract") == 0;
    g_job_section_text = extracting ? L"Extracting" : L"Creating archive";
    // DirectWrite must be up before any Canvas text (the job path returns
    // before the GUI branch's text_init call).
    if (!text_init())
        return lc::run_cli(argc, argv);
    std::wstring title = extracting ? L"Extracting " : L"Creating archive ";
    title += job_base_name(target);
    title += lc_title_suffix();  // before truncation so "(DEV)" survives
    if (title.size() > 52)
        title.resize(52);

    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = shell_job_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = lc_shell_job_class_name();
        wc.hbrBackground = nullptr;  // custom-painted background
        RegisterClassW(&wc);
        registered = true;
    }
    g_job_dpi = GetDpiForSystem();
    if (g_job_dpi <= 0)
        g_job_dpi = 96;
    const int w = job_scale(400), h = job_scale(188);
    RECT work_area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    const int ox = work_area.left + ((work_area.right - work_area.left) - w) / 2;
    const int oy = work_area.top + ((work_area.bottom - work_area.top) - h) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, lc_shell_job_class_name(),
                                title.c_str(), WS_CAPTION | WS_SYSMENU | WS_POPUP,
                                ox, oy, w, h, nullptr, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
    if (!hwnd)
        return lc::run_cli(argc, argv);
    ShowWindow(hwnd, SW_SHOW);

    ShellJobState job;
    job.started = std::chrono::steady_clock::now();
    g_shell_job = &job;
    g_job_failed = false;
    g_job_cancelled = false;
    g_job_button_label = L"Cancel";
    job.worker = std::thread([&]() {
        auto progress = [&](const lc::Progress& p) {
            {
                std::lock_guard<std::mutex> lock(job.mutex);
                job.phase = p.phase;
                job.current = std::wstring(p.current_file.begin(), p.current_file.end());
                job.done = p.done_bytes;
                job.total = p.total_bytes;
                job.fraction = p.fraction;
            }
            return !job.cancel.load();
        };
        job.result = lc::run_cli_with_progress(argc, argv, progress);
        job.finished.store(true);
    });

    // Pump until the worker finishes; then close (success) or stay open
    // with the error until the user closes (failure).
    bool closing = false;
    while (true) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                closing = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (closing && job.finished.load())
            break;
        if (job.finished.load()) {
            if (job.result == 0) {
                DestroyWindow(hwnd);
                break;
            }
            if (!g_job_failed) {
                job_mark_failed();
            }
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT)
                    closing = true;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!IsWindow(hwnd))
                break;
        }
        Sleep(30);
    }
    if (job.worker.joinable())
        job.worker.join();
    g_shell_job = nullptr;
    g_job_canvas.discard();
    g_job_hwnd = nullptr;
    text_shutdown();
    return job.result;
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
                return run_shell_job_window(argc, argv, argv[1]);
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
        MainWindow window;
        if (window.create(instance)) {
            // First launch after installation: apply the installer's
            // pending file associations as this user (runs exactly once).
            (void)lc::shellcfg::apply_pending_associations();
            if (!initial_paths.empty())
                window.add_initial_paths(initial_paths);
            window.show(show_command);
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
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
