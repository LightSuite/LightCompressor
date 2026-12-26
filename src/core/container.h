// SPDX-License-Identifier: MIT
// Internal .lcp native container API (implemented by container.cpp).
// The public contract is lc_api.h; this header is for core-internal use
// (bench/selftest) and must not be depended on by UI/shell/setup code.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lc_api.h"

namespace lc::core {

// True when the file at `path` starts with the LCPVOL01 volume magic.
bool is_lcp_archive(const std::wstring& path);

// Native (.lcp) implementations behind lc_api.h dispatch.
bool lcp_compress(const std::vector<std::wstring>& inputs, const JobOptions& opts,
                  const ProgressFn& progress, std::wstring& error);
bool lcp_extract(const JobOptions& opts, const ProgressFn& progress, std::wstring& error);
bool lcp_extract_entries(const JobOptions& opts,
                         const std::vector<std::wstring>& entry_names,
                         const ProgressFn& progress, std::wstring& error);
bool lcp_list(const JobOptions& opts, std::vector<ArchiveEntryInfo>& entries,
              std::wstring& error);
bool lcp_test(const JobOptions& opts, const ProgressFn& progress, std::wstring& error);

}  // namespace lc::core
