// SPDX-License-Identifier: MIT
// RAR reading via the vendored UnRAR source code (freeware by Alexander
// Roshal; see third_party/unrar/LICENSE.txt). Required license paragraph:
// "UnRAR source code may be used in any software to handle RAR archives
// without limitations free of charge, but cannot be used to develop RAR
// (WinRAR) compatible archiver and to re-create RAR compression algorithm,
// which is proprietary. Distribution of modified UnRAR source code in
// separate form or as a part of other software is permitted, provided
// that full text of this paragraph, starting from "UnRAR source code"
// words, is included in license, or in documentation if license is not
// available, and in source code comments of resulting package."
// This file only READS RAR archives; it never creates them.
// The vendored UnRAR sources carry their own copyright notices in-file.
#include "rar_reader.h"

#include <windows.h>

#include <algorithm>
#include <ctime>
#include <system_error>

#include "../../third_party/unrar/dll.hpp"

namespace lc::formats {
namespace {

namespace fs = std::filesystem;

// Mirror of the entry-name normalization used by formats.cpp selection
// (kept local so this TU stays independent of formats.cpp internals).
std::wstring rar_norm_name(std::wstring name) {
    for (auto& c : name)
        if (c == L'\\') c = L'/';
    while (!name.empty() && name.back() == L'/') name.pop_back();
    while (name.size() >= 2 && name[0] == L'.' && name[1] == L'/')
        name.erase(0, 2);
    if (name == L".") name.clear();
    return name;
}

bool rar_entry_selected(const std::set<std::wstring>* selected,
                        const std::wstring& name) {
    if (!selected) return true;
    return selected->count(rar_norm_name(name)) > 0;
}

// Mirror of formats.cpp safe_relative (zip-slip guard) for paths that
// UnRAR will write verbatim via DllDestName.
bool rar_safe_relative(const std::wstring& raw_in, std::wstring& clean) {
    std::wstring raw = raw_in;
    for (auto& c : raw)
        if (c == L'\\') c = L'/';
    if (raw.empty()) return false;
    if (raw[0] == L'/') return false;
    if (raw.size() >= 2 && raw[1] == L':' &&
        ((raw[0] >= L'A' && raw[0] <= L'Z') || (raw[0] >= L'a' && raw[0] <= L'z')))
        return false;
    clean.clear();
    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t slash = raw.find(L'/', pos);
        std::wstring comp = raw.substr(
            pos, slash == std::wstring::npos ? std::wstring::npos : slash - pos);
        if (!comp.empty() && comp != L".") {
            if (comp == L"..") return false;
            if (comp.size() >= 2 && comp[1] == L':') return false;
            if (!clean.empty()) clean += L'/';
            clean += comp;
        }
        if (slash == std::wstring::npos) break;
        pos = slash + 1;
    }
    return !clean.empty();
}

bool rar_ensure_dir(const fs::path& p) {
    std::error_code ec;
    if (p.empty()) return true;
    fs::create_directories(p, ec);
    return !ec;
}

std::int64_t rar_dos_to_unix(std::uint16_t dostime, std::uint16_t dosdate) {
    std::tm tm{};
    tm.tm_sec = (dostime & 0x1F) * 2;
    tm.tm_min = (dostime >> 5) & 0x3F;
    tm.tm_hour = (dostime >> 11) & 0x1F;
    tm.tm_mday = dosdate & 0x1F;
    tm.tm_mon = ((dosdate >> 5) & 0x0F) - 1;
    tm.tm_year = ((dosdate >> 9) & 0x7F) + 80;
    if (tm.tm_mday < 1 || tm.tm_mon < 0 || tm.tm_mon > 11) return 0;
    std::time_t t = std::mktime(&tm);
    return t == static_cast<std::time_t>(-1) ? 0 : static_cast<std::int64_t>(t);
}

std::int64_t rar_filetime_to_unix(std::uint32_t low, std::uint32_t high) {
    ULARGE_INTEGER li{};
    li.LowPart = low;
    li.HighPart = high;
    const std::uint64_t kEpochDiff100ns = 116444736000000000ull;
    if (li.QuadPart < kEpochDiff100ns) return 0;
    return static_cast<std::int64_t>((li.QuadPart - kEpochDiff100ns) / 10000000ull);
}

std::string narrow_lossy(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w) s.push_back(c < 128 ? static_cast<char>(c) : '?');
    return s;
}

struct RarCtx {
    const ProgressFn* progress = nullptr;
    std::uint64_t total = 0;
    std::uint64_t base_done = 0;
    std::uint64_t cur_done = 0;
    std::wstring cur_name;
    const char* phase = "Extracting";
    bool cancelled = false;
};

int CALLBACK rar_callback(UINT msg, LPARAM user_data, LPARAM p1, LPARAM p2) {
    auto* ctx = reinterpret_cast<RarCtx*>(user_data);
    switch (msg) {
        case UCM_PROCESSDATA: {
            if (!ctx || !ctx->progress || !(*ctx->progress)) return 1;
            ctx->cur_done += static_cast<std::uint64_t>(p2);
            std::uint64_t done = ctx->base_done + ctx->cur_done;
            double frac = ctx->total > 0
                              ? static_cast<double>(done) /
                                    static_cast<double>(ctx->total)
                              : 1.0;
            if (frac > 1.0) frac = 1.0;
            Progress prog;
            prog.fraction = frac;
            prog.done_bytes = done;
            prog.total_bytes = ctx->total;
            prog.phase = ctx->phase;
            prog.current_file = narrow_lossy(ctx->cur_name);
            if (!(*ctx->progress)(prog)) {
                ctx->cancelled = true;
                return -1;
            }
            return 1;
        }
        case UCM_CHANGEVOLUME:
        case UCM_CHANGEVOLUMEW:
            // Accept the next-volume name UnRAR constructed (same dir).
            return 1;
        case UCM_NEEDPASSWORD:
        case UCM_NEEDPASSWORDW:
            return 0;  // no password available -> clean error upstream
        case UCM_LARGEDICT: {
            // p1 = required dictionary size in KiB. Cap at 4 GiB.
            std::uint64_t kib = static_cast<std::uint64_t>(p1);
            return kib <= (4ull * 1024 * 1024) ? 1 : 0;
        }
        default:
            return 1;
    }
}

std::wstring rar_error_text(int code, bool cancelled) {
    if (cancelled) return L"Cancelled.";
    switch (code) {
        case ERAR_BAD_DATA: return L"Corrupt RAR archive (bad data).";
        case ERAR_BAD_ARCHIVE: return L"Corrupt RAR archive (bad structure).";
        case ERAR_UNKNOWN_FORMAT: return L"Unknown RAR archive format.";
        case ERAR_EOPEN: return L"Cannot open RAR archive or a required volume is missing.";
        case ERAR_ECREATE: return L"Cannot create extracted file.";
        case ERAR_EREAD: return L"Read failed inside RAR archive.";
        case ERAR_EWRITE: return L"Write failed while extracting RAR archive.";
        case ERAR_BAD_PASSWORD:
        case ERAR_MISSING_PASSWORD:
            return L"Encrypted RAR entries are not supported (no password).";
        case ERAR_LARGE_DICT:
        case ERAR_USER_LIMIT:
            return L"RAR dictionary too large to decode safely.";
        case ERAR_NO_MEMORY: return L"Out of memory while decoding RAR archive.";
        case ERAR_SMALL_BUF: return L"Corrupt RAR archive (unexpected end of data).";
        default: return L"RAR extraction failed.";
    }
}

}  // namespace

bool rar_process(const std::wstring& archive, int mode,
                 const std::filesystem::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected,
                 std::uint64_t selected_total) {
    RAROpenArchiveDataEx adata{};
    std::wstring arc_w = archive;
    adata.ArcNameW = arc_w.data();
    adata.OpenMode = (mode == 0) ? RAR_OM_LIST : RAR_OM_EXTRACT;
    adata.Callback = &rar_callback;
    RarCtx ctx;
    ctx.progress = &progress;
    ctx.phase = (mode == 2) ? "Testing" : "Extracting";
    adata.UserData = reinterpret_cast<LPARAM>(&ctx);
    HANDLE harcd = RAROpenArchiveEx(&adata);
    if (!harcd || adata.OpenResult != 0) {
        if (adata.OpenResult == ERAR_MISSING_PASSWORD ||
            adata.OpenResult == ERAR_BAD_PASSWORD) {
            error = L"Encrypted RAR headers are not supported (no password).";
        } else {
            error = rar_error_text(adata.OpenResult != 0 ? adata.OpenResult
                                                         : ERAR_BAD_ARCHIVE,
                                   false);
            if (adata.OpenResult == 0)
                error = L"Cannot open RAR archive: " + archive;
        }
        if (harcd) RARCloseArchive(harcd);
        return false;
    }
    RARSetCallback(harcd, &rar_callback,
                   reinterpret_cast<LPARAM>(&ctx));

    bool ok = true;
    std::wstring failmsg;
    // First pass in list mode collects entries (and, for extract/test,
    // the total for progress). Streaming archives are then re-read via
    // the same handle sequence below: in extract/test modes we process
    // files as headers arrive, so totals come from selected_total when
    // given, else from a pre-scan list pass in the caller (GUI lists
    // first). For standalone extract/test we do a quick header-only
    // pre-pass by reopening in LIST mode.
    std::vector<ArchiveEntryInfo> scanned;
    if (mode != 0) {
        // Pre-scan with a second handle in LIST mode to learn sizes and
        // validate all paths before writing anything.
        RAROpenArchiveDataEx ldata{};
        std::wstring arc_w2 = archive;
        ldata.ArcNameW = arc_w2.data();
        ldata.OpenMode = RAR_OM_LIST;
        HANDLE hlist = RAROpenArchiveEx(&ldata);
        if (!hlist) {
            RARCloseArchive(harcd);
            error = rar_error_text(ldata.OpenResult, false);
            return false;
        }
        RARHeaderDataEx hd{};
        int rc;
        while ((rc = RARReadHeaderEx(hlist, &hd)) == 0) {
            ArchiveEntryInfo info;
            info.name = hd.FileNameW;
            info.size = (static_cast<std::uint64_t>(hd.UnpSizeHigh) << 32) |
                        hd.UnpSize;
            info.is_dir = (hd.Flags & RHDF_DIRECTORY) != 0;
            info.modified_unix = (hd.MtimeLow || hd.MtimeHigh)
                                     ? rar_filetime_to_unix(hd.MtimeLow, hd.MtimeHigh)
                                     : rar_dos_to_unix(static_cast<std::uint16_t>(hd.FileTime),
                                                       static_cast<std::uint16_t>(hd.FileTime >> 16));
            info.crc32 = hd.FileCRC;
            scanned.push_back(std::move(info));
            int prc = RARProcessFileW(hlist, RAR_SKIP, nullptr, nullptr);
            if (prc != 0) {
                ok = false;
                failmsg = rar_error_text(prc, false);
                break;
            }
        }
        RARCloseArchive(hlist);
        if (!ok) {
            RARCloseArchive(harcd);
            error = failmsg;
            return false;
        }
        if (entries && mode == 0) *entries = scanned;
        ctx.total = selected_total;
        if (ctx.total == 0) {
            for (const auto& e : scanned)
                if (!e.is_dir) ctx.total += e.size;
        }
        // Path safety pre-check for everything we would write.
        if (mode == 1) {
            for (const auto& e : scanned) {
                if (e.is_dir) continue;
                if (selected && !rar_entry_selected(selected, e.name)) continue;
                std::wstring clean;
                if (!rar_safe_relative(e.name, clean)) {
                    RARCloseArchive(harcd);
                    error = L"Unsafe entry path in archive: " + e.name;
                    return false;
                }
            }
        }
        if (entries) *entries = scanned;
    }

    RARHeaderDataEx hd{};
    int rc;
    size_t scan_index = 0;
    while (ok && (rc = RARReadHeaderEx(harcd, &hd)) == 0) {
        std::wstring name = hd.FileNameW;
        bool is_dir = (hd.Flags & RHDF_DIRECTORY) != 0;
        std::uint64_t file_size = (static_cast<std::uint64_t>(hd.UnpSizeHigh) << 32) |
                                  hd.UnpSize;
        if (mode == 0) {
            if (entries) {
                ArchiveEntryInfo info;
                info.name = name;
                info.size = file_size;
                info.is_dir = is_dir;
                info.modified_unix =
                    (hd.MtimeLow || hd.MtimeHigh)
                        ? rar_filetime_to_unix(hd.MtimeLow, hd.MtimeHigh)
                        : rar_dos_to_unix(static_cast<std::uint16_t>(hd.FileTime),
                                          static_cast<std::uint16_t>(hd.FileTime >> 16));
                info.crc32 = hd.FileCRC;
                entries->push_back(std::move(info));
            }
            int prc = RARProcessFileW(harcd, RAR_SKIP, nullptr, nullptr);
            if (prc != 0) {
                ok = false;
                failmsg = rar_error_text(prc, ctx.cancelled);
            }
            continue;
        }
        const bool take = rar_entry_selected(selected, name);
        const bool is_link = hd.RedirType != 0;
        ctx.cur_name = name;
        ctx.cur_done = 0;
        if (is_dir || is_link || !take) {
            if (is_dir && mode == 1 && take) {
                std::wstring clean;
                if (rar_safe_relative(name, clean))
                    rar_ensure_dir(dest_dir / fs::path(clean));
            }
            int prc = RARProcessFileW(harcd, RAR_SKIP, nullptr, nullptr);
            if (prc != 0) {
                ok = false;
                failmsg = rar_error_text(prc, ctx.cancelled);
                break;
            }
            ctx.base_done += take && !is_dir ? file_size : 0;
            ++scan_index;
            continue;
        }
        if (mode == 2) {
            int prc = RARProcessFileW(harcd, RAR_TEST, nullptr, nullptr);
            if (prc != 0) {
                ok = false;
                failmsg = rar_error_text(prc, ctx.cancelled);
                break;
            }
        } else {
            std::wstring clean;
            rar_safe_relative(name, clean);  // validated in pre-scan
            fs::path rel_path(clean);
            fs::path full_abs = dest_dir / rel_path;
            if (!rar_ensure_dir(full_abs.parent_path())) {
                ok = false;
                failmsg = L"Cannot create directory: " + full_abs.parent_path().wstring();
                break;
            }
            std::wstring dest_full = full_abs.wstring();
            int prc = RARProcessFileW(harcd, RAR_EXTRACT, nullptr,
                                      dest_full.data());
            if (prc != 0) {
                std::error_code ec;
                fs::remove(full_abs, ec);
                ok = false;
                failmsg = rar_error_text(prc, ctx.cancelled);
                if (hd.Flags & RHDF_ENCRYPTED)
                    failmsg = L"Encrypted RAR entries are not supported (no password).";
                break;
            }
        }
        ctx.base_done += file_size;
        ++scan_index;
        (void)scan_index;
    }
    if (ok && rc != ERAR_END_ARCHIVE) {
        ok = false;
        failmsg = rar_error_text(rc, ctx.cancelled);
    }
    RARCloseArchive(harcd);
    if (!ok) {
        error = failmsg;
        return false;
    }
    if (progress) {
        Progress prog;
        prog.fraction = 1.0;
        prog.done_bytes = ctx.total;
        prog.total_bytes = ctx.total;
        prog.phase = ctx.phase;
        prog.current_file = narrow_lossy(archive);
        progress(prog);
    }
    return true;
}

}  // namespace lc::formats
