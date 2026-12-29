// SPDX-License-Identifier: MIT
// Single source of truth for archive extensions the core can open
// (docs/formats-support.md). Used by the installer association grid,
// runtime Options shell settings, Explorer shell extension and the
// open-as-archive fallback so no component offers an unsupported format.
#pragma once

#include <cstddef>
#include <cwchar>

namespace lc::assoc {

struct AssocExt {
    const wchar_t* label;  // Options/installer checkbox label, e.g. L"ZIP"
    const wchar_t* ext;    // extension with dot, e.g. L".zip"
    bool writable;         // false = read/list/extract only (RAR, LZMA, ISO)
};

// Installer = Options association grid, mirroring the format truth table.
// Read-only formats stay offered for browsing/extraction; unsupported
// legacy formats (.tz/.z/.lzh/.lz) are deliberately absent.
inline constexpr AssocExt kInstallAssocExts[] = {
    {L"LCP", L".lcp", true},         {L"ZIP", L".zip", true},
    {L"ZIPX", L".zipx", true},       {L"7Z", L".7z", true},
    {L"RAR", L".rar", false},        {L"TAR", L".tar", true},
    {L"TAR.GZ", L".tar.gz", true},   {L"TGZ", L".tgz", true},
    {L"TAR.BZ2", L".tar.bz2", true}, {L"TAR.XZ", L".tar.xz", true},
    {L"TAR.ZST", L".tar.zst", true}, {L"TAR.LZ4", L".tar.lz4", true},
    {L"TAR.BR", L".tar.br", true},   {L"GZ", L".gz", true},
    {L"BZ2", L".bz2", true},         {L"XZ", L".xz", true},
    {L"ZST", L".zst", true},         {L"LZ4", L".lz4", true},
    {L"BR", L".br", true},           {L"LZMA", L".lzma", false},
    {L"CAB", L".cab", true},         {L"ISO", L".iso", false},
};
inline constexpr size_t kInstallAssocCount =
    sizeof(kInstallAssocExts) / sizeof(kInstallAssocExts[0]);

// Recognized for shell open/context-menu browsing, but too generic to claim
// as a default file association (split-volume first part).
inline constexpr const wchar_t* kShellOnlyExts[] = {L".001"};
inline constexpr size_t kShellOnlyCount = sizeof(kShellOnlyExts) / sizeof(kShellOnlyExts[0]);

inline bool is_supported_ext(const wchar_t* ext)
{
    if (!ext || !*ext)
        return false;
    for (const AssocExt& a : kInstallAssocExts) {
        if (std::wcscmp(ext, a.ext) == 0)
            return true;
    }
    for (const wchar_t* extra : kShellOnlyExts) {
        if (std::wcscmp(ext, extra) == 0)
            return true;
    }
    return false;
}

}  // namespace lc::assoc
