// SPDX-License-Identifier: MIT
// Application service contract between GUI/CLI/shell and the compression
// engine. Fixed by the parent session for the M1 local-release push; the
// core agent implements it, everyone else codes against it. Do not rename
// these signatures without updating all callers in the same change.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "profile.h"

namespace lc {

struct Progress {
    double fraction = 0.0;          // 0..1 over the whole job
    std::uint64_t done_bytes = 0;
    std::uint64_t total_bytes = 0;
    std::string phase;              // "Compressing", "Extracting", ...
    std::string current_file;       // wide path widened lossily; display only
};

// Return false from the callback to cancel the job.
using ProgressFn = std::function<bool(const Progress&)>;

struct JobOptions {
    core::ProfileId profile = core::ProfileId::Default;
    // Tuning overrides (CLI --level/--no-lzma; defaults keep profile law):
    int zstd_level_override = -1000;  // -1000 = none; else -131072..22 (zstd)
    bool no_lzma = false;             // true = never pick LZMA2 chunks
    unsigned threads = 0;           // 0 = auto (hardware_concurrency)
    bool passwordless = true;       // encryption is post-MVP; reserved
    std::wstring archive_path;      // output archive (compress) / input (extract)
    std::wstring dest_dir;          // extract destination directory
};

struct ArchiveEntryInfo {
    std::wstring name;              // as stored (relative path)
    std::uint64_t size = 0;
    std::uint64_t compressed_size = 0;
    bool is_dir = false;
    std::int64_t modified_unix = 0;  // 0 = unknown (ZIP/TAR carry real times)
    std::uint32_t crc32 = 0;         // 0 = unknown (ZIP entries carry CRC32)
    std::uint32_t method = 0;        // 0 unknown/store, 1 zstd, 2 lzma2, 8 deflate
};

// Compress files/dirs (recursively) into opts.archive_path.
// Format is chosen by extension: ".lcp" native, ".zip" interop.
// On failure returns false and fills error (English, user-facing).
bool compress_paths(const std::vector<std::wstring>& inputs,
                    const JobOptions& opts, const ProgressFn& progress,
                    std::wstring& error);

// Extract opts.archive_path into opts.dest_dir (created if needed).
// Dispatches by magic sniffing: LCP native, ZIP/TAR/GZ/ZIPX via formats,
// anything else is a clean "unsupported format" error.
bool extract_archive(const JobOptions& opts, const ProgressFn& progress,
                     std::wstring& error);

// List entries of opts.archive_path. Native and ZIP/TAR/GZ supported.
bool list_archive(const JobOptions& opts,
                  std::vector<ArchiveEntryInfo>& entries,
                  std::wstring& error);

// Verify integrity of every chunk/entry without writing output.
bool test_archive(const JobOptions& opts, const ProgressFn& progress,
                  std::wstring& error);

// Extract only the named entries (paths as returned by list_archive) from
// opts.archive_path into opts.dest_dir. Used by the archive browser for
// "extract selected" and drag-out. Unknown names are an error.
bool extract_entries(const JobOptions& opts,
                     const std::vector<std::wstring>& entry_names,
                     const ProgressFn& progress, std::wstring& error);

// Console CLI entry (compress/extract/list/test/bench, --version/--help).
// Implemented in src/core/cli.cpp; main.cpp forwards here.
int run_cli(int argc, wchar_t** argv);

// Same CLI with a caller progress callback (shell-launched jobs drive a
// small progress window through it; returning false cancels the job).
// argv[1] must be a job verb (compress/c2lcp/c2zip/extract/...).
int run_cli_with_progress(int argc, wchar_t** argv, const ProgressFn& progress);

}  // namespace lc
