// SPDX-License-Identifier: MIT
// Foreign-format interop (ZIP/TAR/single-file codecs, CAB, 7z, ISO and
// read-only RAR) behind one tiny API. Implemented in
// src/formats/formats.cpp (+ rar_reader.cpp for RAR); the core (lc_api)
// dispatches here by magic sniffing. All processing is in-process — never
// shelling out to 7z.exe, never writing RAR. ZIP writing uses vendored
// libdeflate (method 8) and zstd (method 93); other codecs are the
// vendored zstd/bzip2/LZMA SDK/LZ4/Brotli sets compiled by
// scripts/build-objects.ps1. Support truth table (normative):
// docs/formats-support.md.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../core/lc_api.h"

namespace lc::formats {

// Sniff magic bytes. Returns "lcp", "zip", "tar", "gz", "bz2", "xz", "zst",
// "lz4", "7z", "rar", "cab", "iso", "br" or "lzma" (extension fallback:
// those two have no magic), or "" when unknown.
std::string sniff_format(const std::wstring& path);

// Write a ZIP archive (ZIP64 when needed) at zip_path containing the
// given input files/dirs (recursive, relative names). Entries compress
// in parallel (libdeflate or vendored zstd), then local headers and the
// central directory are written sequentially.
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

// Extract/list/test the sniffed foreign kinds (ZIP, TAR and its compressed
// streams, single-file codecs, CAB, 7z, ISO, RAR read-only; see
// docs/formats-support.md for the normative matrix). Unsupported kinds
// fill error and return false. Note the lc_api dispatcher only routes
// zip/tar/gz into any_extract_entries below.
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
