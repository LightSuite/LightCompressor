// SPDX-License-Identifier: MIT
// Console CLI for LightCompressor (compress/extract/list/test/bench).
// main.cpp forwards here; this file owns no GUI state and is safe to
// call from a console subsystem binary as well.
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../app_version.h"
#include "../platform/fileio.h"
#include "lc_api.h"

namespace lc {
namespace {

namespace plat = lc::platform;

void print_console_line(const char* text) {
    std::fputs(text, stdout);
    std::fflush(stdout);
}

void print_help() {
    print_console_line(
        "LightCompressor " LIGHTCOMPRESSOR_VERSION_ANSI "\n"
        "Usage:\n"
        "  LightCompressor compress [-P profile] [-o archive.lcp] [--threads N] [--level N] [--no-lzma] <files...>\n"
        "  LightCompressor c2lcp <files...>   (shell verb: <name>.lcp next to the first input)\n"
        "  LightCompressor c2zip <files...>   (shell verb: <name>.zip next to the first input)\n"
        "  LightCompressor extract [-o|--to dest_dir] [--here] [--threads N] <archive...>\n"
        "  LightCompressor extract-one <archive> <dest_dir> <entry...>\n"
        "  LightCompressor list <archive>\n"
        "  LightCompressor test <archive>\n"
        "  LightCompressor bench [-P profile] [--threads N] <file-or-dir>\n"
        "  LightCompressor --version | --help\n"
        "Profiles: Store, Fast, Default, Maximum, Ultra\n"
        "Exit codes: 0 ok, 1 failure, 2 usage error\n");
}

bool parse_profile(const wchar_t* text, core::ProfileId& out) {
    std::wstring s = plat::to_lower_wide(text);
    if (s == L"store" || s == L"0") out = core::ProfileId::Store;
    else if (s == L"fast" || s == L"1") out = core::ProfileId::Fast;
    else if (s == L"default" || s == L"2") out = core::ProfileId::Default;
    else if (s == L"maximum" || s == L"max" || s == L"3") out = core::ProfileId::Maximum;
    else if (s == L"ultra" || s == L"4") out = core::ProfileId::Ultra;
    else return false;
    return true;
}

bool parse_threads(const wchar_t* text, unsigned& out) {
    if (!text || !*text) return false;
    wchar_t* end = nullptr;
    long v = std::wcstol(text, &end, 10);
    if (end == text || *end != L'\0' || v < 0 || v > 256) return false;
    out = static_cast<unsigned>(v);
    return true;
}

int fail(const std::wstring& error) {
    std::string msg = plat::wide_to_utf8(error);
    std::fprintf(stderr, "error: %s\n", msg.c_str());
    return 1;
}
int usage_fail(const wchar_t* what) {
    std::string msg = plat::wide_to_utf8(what);
    std::fprintf(stderr, "error: %s\n", msg.c_str());
    print_help();
    return 2;
}

// Optional caller-supplied progress (shell progress window); thread-local
// so the console CLI path is untouched when unset.
thread_local ProgressFn g_progress_override;

// Throttled progress printer (new line per 5% step, or on phase change).
ProgressFn make_progress_printer() {
    if (g_progress_override)
        return g_progress_override;
    struct State {
        double last = -1.0;
        std::string phase;
    };
    auto state = std::make_shared<State>();
    return [state](const Progress& p) {
        if (p.total_bytes == 0) return true;
        if (p.phase != state->phase || p.fraction - state->last >= 0.05 ||
            (p.fraction >= 1.0 && state->last < 1.0)) {
            state->last = p.fraction;
            state->phase = p.phase;
            std::printf("%s %.0f%% (%llu/%llu bytes)\n", p.phase.c_str(),
                        p.fraction * 100.0,
                        static_cast<unsigned long long>(p.done_bytes),
                        static_cast<unsigned long long>(p.total_bytes));
            std::fflush(stdout);
        }
        return true;
    };
}

std::wstring default_archive_name(const std::vector<std::wstring>& inputs) {
    if (inputs.empty()) return L"archive.lcp";
    std::wstring base = plat::path_basename(inputs[0]);
    if (base.empty()) base = L"archive";
    return base + L".lcp";
}

struct ParsedArgs {
    core::ProfileId profile = core::ProfileId::Default;
    bool has_profile = false;
    int zstd_level = -1000;
    bool no_lzma = false;
    unsigned threads = 0;
    std::wstring output;
    std::wstring dest;
    bool here = false;            // shell verb: extract next to each archive
    std::wstring list_file;       // shell verb: UTF-8 paths, one per line
    std::vector<std::wstring> positional;
    bool ok = true;
    const wchar_t* bad = L"invalid arguments";
};

ParsedArgs parse_args(int argc, wchar_t** argv, int start) {
    ParsedArgs r;
    for (int i = start; i < argc; ++i) {
        const wchar_t* a = argv[i];
        auto need_value = [&](const wchar_t* flag) -> const wchar_t* {
            if (i + 1 >= argc) {
                r.ok = false;
                r.bad = flag;
                return nullptr;
            }
            return argv[++i];
        };
        if (std::wcscmp(a, L"-P") == 0 || std::wcscmp(a, L"--profile") == 0) {
            const wchar_t* v = need_value(a);
            if (!v || !parse_profile(v, r.profile)) { r.ok = false; r.bad = L"invalid profile (Store|Fast|Default|Maximum|Ultra)"; return r; }
            r.has_profile = true;
        } else if (std::wcscmp(a, L"-o") == 0 || std::wcscmp(a, L"--output") == 0 ||
                   std::wcscmp(a, L"-d") == 0 || std::wcscmp(a, L"--dest") == 0 ||
                   std::wcscmp(a, L"--to") == 0) {
            const wchar_t* v = need_value(a);
            if (!v) return r;
            r.output = v;
            r.dest = v;
        } else if (std::wcscmp(a, L"--here") == 0) {
            r.here = true;
        } else if (std::wcscmp(a, L"--list") == 0) {
            const wchar_t* v = need_value(a);
            if (!v) return r;
            r.list_file = v;
        } else if (std::wcscmp(a, L"--level") == 0) {
            const wchar_t* v = need_value(a);
            if (!v) return r;
            wchar_t* end = nullptr;
            long lv = std::wcstol(v, &end, 10);
            if (end == v || lv < -131072 || lv > 22) { r.ok = false; r.bad = L"invalid --level value (-131072..22)"; return r; }
            r.zstd_level = static_cast<int>(lv);
        } else if (std::wcscmp(a, L"--no-lzma") == 0) {
            r.no_lzma = true;
        } else if (std::wcscmp(a, L"--threads") == 0) {
            const wchar_t* v = need_value(a);
            if (!v || !parse_threads(v, r.threads)) { r.ok = false; r.bad = L"invalid --threads value"; return r; }
        } else if (a[0] == L'-' && a[1] != L'\0') {
            r.ok = false;
            r.bad = a;
            return r;
        } else {
            r.positional.push_back(a);
        }
    }
    // Shell spill-over: --list <file> carries UTF-8 paths, one per line.
    if (r.ok && !r.list_file.empty()) {
        HANDLE h = CreateFileW(r.list_file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            r.ok = false;
            r.bad = L"cannot open --list file";
            return r;
        }
        std::string content;
        char buf[8192];
        DWORD got = 0;
        while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
            content.append(buf, got);
        CloseHandle(h);
        std::size_t pos = 0;
        while (pos <= content.size()) {
            std::size_t nl = content.find('\n', pos);
            std::string line = content.substr(pos, nl == std::string::npos
                                                       ? std::string::npos
                                                       : nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty())
                r.positional.push_back(plat::utf8_to_wide(line));
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }
    return r;
}

std::wstring parent_of(const std::wstring& p) {
    std::wstring s = p;
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    std::size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : s.substr(0, pos);
}

std::wstring stem_of(const std::wstring& p) {
    std::wstring base = plat::path_basename(p);
    std::size_t dot = base.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0) return base;
    return base.substr(0, dot);
}

// Shell "Compress to" verbs: <stem><ext> next to the first input, or
// "Archive<ext>" next to it for multi-selections (matches the menu titles).
std::wstring sibling_archive_name(const std::vector<std::wstring>& inputs,
                                  const wchar_t* ext) {
    const std::wstring& first = inputs[0];
    const std::wstring name =
        inputs.size() == 1 ? stem_of(first) + ext : std::wstring(L"Archive") + ext;
    const std::wstring dir = parent_of(first);
    return dir.empty() ? name : plat::join_path(dir, name);
}

std::wstring absolute_lower_cli(const std::wstring& p) {
    wchar_t buf[32768] = L"";
    DWORD n = GetFullPathNameW(p.c_str(), 32768, buf, nullptr);
    std::wstring s = n > 0 && n < 32768 ? std::wstring(buf, n) : p;
    for (wchar_t& c : s)
        if (c == L'/')
            c = L'\\';
    while (s.size() > 3 && s.back() == L'\\')
        s.pop_back();
    return plat::to_lower_wide(s);
}

int cmd_shell_compress(int argc, wchar_t** argv, const wchar_t* ext) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"no input files");
    JobOptions opts;
    opts.archive_path = sibling_archive_name(a.positional, ext);
    // "Compress to <name>.zip" on <name>.zip (or .lcp on .lcp) would name
    // the input itself: pick "<name> (1).zip", "(2)", ... instead of
    // overwriting (and corrupting) the source.
    auto is_input = [&](const std::wstring& candidate) {
        std::wstring abs = absolute_lower_cli(candidate);
        for (const std::wstring& in : a.positional)
            if (abs == absolute_lower_cli(in))
                return true;
        return false;
    };
    if (is_input(opts.archive_path)) {
        std::wstring dir = parent_of(opts.archive_path);
        std::wstring base = stem_of(opts.archive_path);
        for (int n = 1;; ++n) {
            std::wstring name = base + L" (" + std::to_wstring(n) + L")" + ext;
            std::wstring candidate = dir.empty() ? name : plat::join_path(dir, name);
            if (!is_input(candidate)) {
                opts.archive_path = candidate;
                break;
            }
        }
    }
    std::wstring error;
    if (!compress_paths(a.positional, opts, make_progress_printer(), error)) return fail(error);
    std::printf("OK %s -> %s\n", plat::wide_to_utf8(a.positional[0]).c_str(),
                plat::wide_to_utf8(opts.archive_path).c_str());
    return 0;
}

int cmd_compress(int argc, wchar_t** argv) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"compress needs at least one input file or directory");
    JobOptions opts;
    opts.profile = a.profile;
    opts.zstd_level_override = a.zstd_level;
    opts.no_lzma = a.no_lzma;
    opts.threads = a.threads;
    opts.archive_path = a.output.empty() ? default_archive_name(a.positional) : a.output;
    std::wstring error;
    if (!compress_paths(a.positional, opts, make_progress_printer(), error)) return fail(error);
    std::printf("OK %s -> %s\n", plat::wide_to_utf8(a.positional[0]).c_str(),
                plat::wide_to_utf8(opts.archive_path).c_str());
    return 0;
}

int cmd_extract(int argc, wchar_t** argv) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"extract needs an archive path");
    // Shell verbs: --to <dir> (Extract to "<name>\") extracts the single
    // archive into <dir>; --here extracts next to each archive.
    for (const std::wstring& archive : a.positional) {
        JobOptions opts;
        opts.profile = a.profile;
        opts.threads = a.threads;
        opts.archive_path = archive;
        if (a.here) {
            std::wstring dir = parent_of(archive);
            opts.dest_dir = dir.empty() ? L"." : dir;
        } else {
            opts.dest_dir = a.dest.empty() ? L"." : a.dest;
        }
        std::wstring error;
        if (!extract_archive(opts, make_progress_printer(), error)) return fail(error);
        std::printf("OK extracted %s\n", plat::wide_to_utf8(opts.archive_path).c_str());
    }
    return 0;
}

int cmd_extract_one(int argc, wchar_t** argv) {
    if (argc < 5) return usage_fail(L"extract-one needs <archive> <dest_dir> <entry...>");
    JobOptions opts;
    opts.archive_path = argv[2];
    opts.dest_dir = argv[3];
    std::vector<std::wstring> names;
    for (int i = 4; i < argc; ++i) names.emplace_back(argv[i]);
    std::wstring error;
    if (!extract_entries(opts, names, make_progress_printer(), error)) return fail(error);
    std::printf("OK extracted %zu entries from %s\n", names.size(),
                plat::wide_to_utf8(opts.archive_path).c_str());
    return 0;
}

int cmd_list(int argc, wchar_t** argv) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"list needs an archive path");
    JobOptions opts;
    opts.archive_path = a.positional[0];
    std::vector<ArchiveEntryInfo> entries;
    std::wstring error;
    if (!list_archive(opts, entries, error)) return fail(error);
    for (const auto& e : entries) {
        std::printf("%10llu  %s%s\n", static_cast<unsigned long long>(e.size),
                    plat::wide_to_utf8(e.name).c_str(), e.is_dir ? "/" : "");
    }
    std::printf("%zu entries, %llu bytes\n", entries.size(),
                [&]() {
                    unsigned long long s = 0;
                    for (const auto& e : entries) s += e.size;
                    return s;
                }());
    return 0;
}

int cmd_test(int argc, wchar_t** argv) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"test needs an archive path");
    JobOptions opts;
    opts.archive_path = a.positional[0];
    std::wstring error;
    if (!test_archive(opts, make_progress_printer(), error)) return fail(error);
    std::printf("OK %s is intact\n", plat::wide_to_utf8(opts.archive_path).c_str());
    return 0;
}

std::uint64_t tree_bytes(const std::wstring& root) {
    std::vector<plat::InputEntry> entries;
    std::wstring error;
    if (!plat::collect_inputs({root}, L"", entries, error)) return 0;
    std::uint64_t total = 0;
    for (const auto& e : entries) {
        if (!e.is_dir) total += e.size;
    }
    return total;
}

int cmd_bench(int argc, wchar_t** argv) {
    ParsedArgs a = parse_args(argc, argv, 2);
    if (!a.ok) return usage_fail(a.bad);
    if (a.positional.empty()) return usage_fail(L"bench needs a file or directory");
    const std::wstring& input = a.positional[0];
    const std::uint64_t input_bytes = tree_bytes(input);
    if (input_bytes == 0 && !plat::path_exists(input)) {
        return fail(L"input not found: " + input);
    }

    wchar_t tmp_dir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmp_dir)) return fail(L"cannot locate temp directory");
    std::wstring base = plat::join_path(tmp_dir, L"LightCompressor-bench") +
                        std::to_wstring(GetCurrentProcessId());
    std::wstring archive = base + L".lcp";
    std::wstring dest = base + L"-out";
    plat::remove_all(archive);
    plat::remove_all(dest);

    JobOptions copts;
    copts.profile = a.profile;
    copts.zstd_level_override = a.zstd_level;
    copts.no_lzma = a.no_lzma;
    copts.threads = a.threads;
    copts.archive_path = archive;
    std::wstring error;
    const auto t0 = std::chrono::steady_clock::now();
    const bool cok = compress_paths({input}, copts, nullptr, error);
    const auto t1 = std::chrono::steady_clock::now();
    if (!cok) {
        plat::remove_all(archive);
        return fail(error);
    }
    const std::uint64_t archive_bytes = plat::file_size_of(archive);
    JobOptions eopts;
    eopts.threads = a.threads;
    eopts.archive_path = archive;
    eopts.dest_dir = dest;
    const bool eok = extract_archive(eopts, nullptr, error);
    const auto t2 = std::chrono::steady_clock::now();
    plat::remove_all(archive);
    plat::remove_all(dest);
    if (!eok) return fail(error);

    const double csec = std::chrono::duration<double>(t1 - t0).count();
    const double esec = std::chrono::duration<double>(t2 - t1).count();
    const double mib = 1024.0 * 1024.0;
    std::printf("bench profile=%s input=%llu bytes archive=%llu bytes ratio=%.3f\n",
                core::profile_for(a.profile).name,
                static_cast<unsigned long long>(input_bytes),
                static_cast<unsigned long long>(archive_bytes),
                input_bytes ? static_cast<double>(archive_bytes) /
                                  static_cast<double>(input_bytes)
                            : 0.0);
    std::printf("compress: %.1f MiB/s (%.3f s)\n",
                csec > 0 ? input_bytes / mib / csec : 0.0, csec);
    std::printf("extract:  %.1f MiB/s (%.3f s)\n",
                esec > 0 ? input_bytes / mib / esec : 0.0, esec);
    return 0;
}

}  // namespace

int run_cli(int argc, wchar_t** argv) {
    if (argc < 2 || !argv[1]) {
        print_help();
        return 2;
    }
    const wchar_t* cmd = argv[1];
    if (std::wcscmp(cmd, L"--version") == 0 || std::wcscmp(cmd, L"-V") == 0 ||
        std::wcscmp(cmd, L"version") == 0) {
        std::printf("LightCompressor %s\n", LIGHTCOMPRESSOR_VERSION_ANSI);
        return 0;
    }
    if (std::wcscmp(cmd, L"--help") == 0 || std::wcscmp(cmd, L"-h") == 0 ||
        std::wcscmp(cmd, L"help") == 0) {
        print_help();
        return 0;
    }
    if (std::wcscmp(cmd, L"compress") == 0) return cmd_compress(argc, argv);
    if (std::wcscmp(cmd, L"c2lcp") == 0) return cmd_shell_compress(argc, argv, L".lcp");
    if (std::wcscmp(cmd, L"c2zip") == 0) return cmd_shell_compress(argc, argv, L".zip");
    if (std::wcscmp(cmd, L"extract") == 0) return cmd_extract(argc, argv);
    if (std::wcscmp(cmd, L"extract-one") == 0) return cmd_extract_one(argc, argv);
    if (std::wcscmp(cmd, L"list") == 0) return cmd_list(argc, argv);
    if (std::wcscmp(cmd, L"test") == 0) return cmd_test(argc, argv);
    if (std::wcscmp(cmd, L"bench") == 0) return cmd_bench(argc, argv);
    if (std::wcscmp(cmd, L"batch") == 0) {
        std::fprintf(stderr, "error: batch is not implemented yet\n");
        return 2;
    }
    return usage_fail(cmd);
}

int run_cli_with_progress(int argc, wchar_t** argv, const ProgressFn& progress) {
    g_progress_override = progress;
    const int rc = run_cli(argc, argv);
    g_progress_override = nullptr;
    return rc;
}

}  // namespace lc
