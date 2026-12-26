// SPDX-License-Identifier: MIT
// RAR reading is the single exception to the project license: it uses the
// UnRAR source code (third_party/unrar), which is freeware by Alexander
// Roshal under the terms in third_party/unrar/LICENSE.txt. UnRAR source
// code may be used in any software to handle RAR archives without
// limitations free of charge, but cannot be used to develop RAR (WinRAR)
// compatible archiver and to re-create RAR compression algorithm, which
// is proprietary. Distribution of modified UnRAR source code in separate
// form or as a part of other software is permitted, provided that full
// text of this paragraph, starting from "UnRAR source code" words, is
// included in license, or in documentation if license is not available,
// and in source code comments of resulting package. Accordingly this
// module only READS RAR archives; RAR writing does not exist here.
#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "../core/lc_api.h"

namespace lc::formats {

// List (mode 0), extract (mode 1) or test (mode 2) a RAR4/RAR5 archive,
// including multi-volume sets and solid archives. Encrypted entries and
// headers fail cleanly (no password support). Symlink entries are listed
// but never created on extract.
bool rar_process(const std::wstring& archive, int mode,
                 const std::filesystem::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0);

}  // namespace lc::formats
