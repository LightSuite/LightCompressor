// SPDX-License-Identifier: MIT
// Foreign-format interop (ZIP read/write, TAR, GZ, ZSTD, LZ4 frame) behind
// one tiny API. Implemented in src/formats/formats.cpp; the core (lc_api)
// dispatches here by magic sniffing. ZIP writing uses DEFLATE from the
// vendored zlib; ZSTD uses the vendored zstd streaming decoder; LZ4 frame
// is an internal decoder (single frame, linked/independent blocks). Kinds
// only sniffed (bz2, xz, 7z, rar, iso, cab, zipx methods, split volumes)
// return a clean unsupported-format error — never a crash, never shelling
// out to 7z.exe. Support truth table: docs/formats-support.md.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../core/lc_api.h"

namespace lc::formats {

// Sniff magic bytes. Returns "lcp", "zip", "tar", "gz", "bz2", "xz", "zst",
// "7z", "rar", "iso", or "" when unknown.
std::string sniff_format(const std::wstring& path);

// Write a ZIP archive (store + deflate, ZIP64 when needed) at zip_path
// containing the given input files/dirs (recursive, relative names).
// zip_method: 8 = deflate (universally compatible), 93 = Zstandard
// (APPNOTE method 93; much faster + smaller, needs a zstd-capable reader).
bool zip_write(const std::vector<std::wstring>& inputs,
               const std::wstring& zip_path, const ProgressFn& progress,
               std::wstring& error, int zip_method = 8, int zstd_level = 3,
               int deflate_level = 6, unsigned threads = 0);

// Write an archive in the foreign format implied by archive_path's
// extension (.gz/.zst/.lz4/.bz2/.xz/.br single-file, .tar[.gz|.bz2|.xz|
// .zst|.lz4|.br], .zip/.zipx, .cab, .7z). effort: 0=fast, 1=default,
// 2=maximum, 3=ultra (same ladder as the native profiles).
bool archive_write(const std::vector<std::wstring>& inputs,
                   const std::wstring& archive_path, int effort,
                   unsigned threads, const ProgressFn& progress,
                   std::wstring& error);

// Extract/list/test ZIP, TAR, GZ (single-file), TAR.GZ/TAR.BZ2/TAR.XZ via
// zlib where applicable. Unsupported kinds fill error and return false.
bool any_extract(const std::wstring& archive, const std::wstring& dest_dir,
                 const ProgressFn& progress, std::wstring& error);
// Extract only entries whose names (as returned by any_list) are in
// `entry_names`. Unknown names and an empty selection are an error.
bool any_extract_entries(const std::wstring& archive, const std::wstring& dest_dir,
                         const std::vector<std::wstring>& entry_names,
                         const ProgressFn& progress, std::wstring& error);
bool any_list(const std::wstring& archive,
              std::vector<ArchiveEntryInfo>& entries, std::wstring& error);
bool any_test(const std::wstring& archive, const ProgressFn& progress,
              std::wstring& error);

}  // namespace lc::formats
