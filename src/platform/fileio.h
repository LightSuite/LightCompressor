// SPDX-License-Identifier: MIT
// Win32 file helpers for the core (header-only): UTF-8 conversion,
// positional I/O, recursive input walk, content classification.
// No UI dependencies; safe to include from core and platform code.
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../core/profile.h"

namespace lc::platform {

// ---- string conversion -------------------------------------------------

inline std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0,
                                nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::wstring to_lower_wide(std::wstring s) {
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}
inline std::string to_lower_ascii(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// ---- path helpers --------------------------------------------------------

inline std::wstring path_basename(std::wstring p) {
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    std::size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

inline std::wstring join_path(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    wchar_t last = a.back();
    if (last == L'\\' || last == L'/') return a + b;
    return a + L"\\" + b;
}

inline std::string extension_of(const std::wstring& p) {
    std::wstring name = path_basename(p);
    std::size_t pos = name.rfind(L'.');
    if (pos == std::wstring::npos || pos == 0) return {};
    return to_lower_ascii(wide_to_utf8(name.substr(pos + 1)));
}

inline std::wstring slashes_to_back(std::wstring s) {
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
    }
    return s;
}

// ---- basic file operations ----------------------------------------------

inline bool path_exists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES;
}
inline bool path_is_dir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
inline bool path_is_file(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Last-write time as unix seconds (0 when unavailable).
inline std::int64_t file_modified_unix(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    ULARGE_INTEGER v{};
    v.LowPart = d.ftLastWriteTime.dwLowDateTime;
    v.HighPart = d.ftLastWriteTime.dwHighDateTime;
    constexpr std::uint64_t kEpochDelta100ns = 116444736000000000ull;
    if (v.QuadPart <= kEpochDelta100ns) return 0;
    return static_cast<std::int64_t>((v.QuadPart - kEpochDelta100ns) / 10000000ull);
}

inline std::uint64_t file_size_of(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (static_cast<std::uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

// Create `dir` and every missing parent. Returns false on failure.
inline bool ensure_dir(const std::wstring& dir) {
    if (dir.empty()) return true;
    if (path_is_dir(dir)) return true;
    std::wstring cur;
    std::size_t i = 0;
    if (dir.size() >= 2 && dir[1] == L':') {
        cur = dir.substr(0, 2);
        i = 2;
    }
    while (i < dir.size()) {
        std::size_t slash = dir.find_first_of(L"\\/", i);
        std::wstring part = dir.substr(i, slash == std::wstring::npos ? std::wstring::npos
                                                                     : slash - i);
        if (!part.empty() && part != L".") {
            cur = cur.empty() ? part : join_path(cur, part);
            if (!path_is_dir(cur)) {
                if (!CreateDirectoryW(cur.c_str(), nullptr)) {
                    if (!path_is_dir(cur)) return false;
                }
            }
        }
        if (slash == std::wstring::npos) break;
        i = slash + 1;
    }
    return path_is_dir(dir);
}

inline bool ensure_parent_dir(const std::wstring& file) {
    std::size_t pos = file.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return true;
    return ensure_dir(file.substr(0, pos));
}

// Positional read of exactly `len` bytes (len may be 0).
inline bool read_at(const std::wstring& path, std::uint64_t offset, std::uint8_t* dst,
                    std::size_t len) {
    if (len == 0) return true;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER off{};
    off.QuadPart = static_cast<LONGLONG>(offset);
    bool ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) != FALSE;
    std::size_t done = 0;
    while (ok && done < len) {
        DWORD want = static_cast<DWORD>((len - done) > (1u << 30) ? (1u << 30) : (len - done));
        DWORD got = 0;
        ok = ReadFile(h, dst + done, want, &got, nullptr) != FALSE && got > 0;
        done += got;
    }
    CloseHandle(h);
    return ok && done == len;
}

inline bool write_at(const std::wstring& path, std::uint64_t offset, const std::uint8_t* src,
                     std::size_t len) {
    if (len == 0) return true;
    // Parallel chunk workers may hold positional write handles to the
    // same output file at once, so sharing must allow other writers.
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER off{};
    off.QuadPart = static_cast<LONGLONG>(offset);
    bool ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) != FALSE;
    std::size_t done = 0;
    while (ok && done < len) {
        DWORD want = static_cast<DWORD>((len - done) > (1u << 30) ? (1u << 30) : (len - done));
        DWORD wrote = 0;
        ok = WriteFile(h, src + done, want, &wrote, nullptr) != FALSE && wrote > 0;
        done += wrote;
    }
    CloseHandle(h);
    return ok && done == len;
}

// Shared positional handles for hot paths. Opening a file per slice costs
// a CreateFile+close per chunk slice (and an NTFS metadata flush per
// write close); one handle per file for the whole operation + positional
// I/O removes both. Overlapped handles are safe for concurrent
// positioned operations from many threads; synchronous handles must be
// used from one thread at a time (or duplicated per thread).
inline HANDLE open_shared_read(const std::wstring& path, bool overlapped) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING,
                       FILE_FLAG_RANDOM_ACCESS |
                           (overlapped ? FILE_FLAG_OVERLAPPED : 0u),
                       nullptr);
}

inline HANDLE open_shared_write_overlapped(const std::wstring& path) {
    return CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING,
                       FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED, nullptr);
}

inline bool read_at_handle(HANDLE h, std::uint64_t offset, std::uint8_t* dst,
                           std::size_t len, bool overlapped) {
    if (len == 0) return true;
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    // One event per call: concurrent overlapped ops on a shared handle
    // must not wait with a NULL event (completions can be misattributed
    // to the wrong OVERLAPPED when several are outstanding).
    HANDLE ev = overlapped ? CreateEventW(nullptr, TRUE, FALSE, nullptr)
                           : nullptr;
    if (overlapped && ev == nullptr) return false;
    struct EvGuard {
        HANDLE h;
        ~EvGuard() { if (h) CloseHandle(h); }
    } ev_guard{ev};
    std::size_t done = 0;
    while (done < len) {
        DWORD want = static_cast<DWORD>((len - done) > (1u << 30) ? (1u << 30) : (len - done));
        DWORD got = 0;
        bool ok = false;
        if (overlapped) {
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.hEvent = ev;
            ov.Offset = static_cast<DWORD>(offset);
            ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
            ok = ReadFile(h, dst + done, want, &got, &ov) != FALSE;
            if (!ok && GetLastError() == ERROR_IO_PENDING)
                ok = GetOverlappedResult(h, &ov, &got, TRUE) != FALSE;
        } else {
            LARGE_INTEGER off{};
            off.QuadPart = static_cast<LONGLONG>(offset);
            ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) != FALSE &&
                 ReadFile(h, dst + done, want, &got, nullptr) != FALSE;
        }
        if (!ok || got == 0) return false;
        done += got;
        offset += got;
    }
    return true;
}

inline bool write_at_handle(HANDLE h, std::uint64_t offset, const std::uint8_t* src,
                            std::size_t len) {
    if (len == 0) return true;
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return false;
    struct EvGuard {
        HANDLE h;
        ~EvGuard() { CloseHandle(h); }
    } ev_guard{ev};
    std::size_t done = 0;
    while (done < len) {
        DWORD want = static_cast<DWORD>((len - done) > (1u << 30) ? (1u << 30) : (len - done));
        DWORD wrote = 0;
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ov.Offset = static_cast<DWORD>(offset + done);
        ov.OffsetHigh = static_cast<DWORD>((offset + done) >> 32);
        bool ok = WriteFile(h, src + done, want, &wrote, &ov) != FALSE;
        if (!ok && GetLastError() == ERROR_IO_PENDING)
            ok = GetOverlappedResult(h, &ov, &wrote, TRUE) != FALSE;
        if (!ok || wrote == 0) return false;
        done += wrote;
    }
    return true;
}

inline bool write_all(HANDLE h, const std::uint8_t* src, std::size_t len) {
    std::size_t done = 0;
    while (done < len) {
        DWORD want = static_cast<DWORD>((len - done) > (1u << 30) ? (1u << 30) : (len - done));
        DWORD wrote = 0;
        if (!WriteFile(h, src + done, want, &wrote, nullptr) || wrote == 0) return false;
        done += wrote;
    }
    return true;
}

inline bool remove_all(const std::wstring& p) {
    if (!path_exists(p)) return true;
    if (path_is_file(p)) {
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        return DeleteFileW(p.c_str()) != FALSE;
    }
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(join_path(p, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
                continue;
            remove_all(join_path(p, fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(p.c_str()) != FALSE;
}

// ---- input walk ----------------------------------------------------------

struct InputEntry {
    std::wstring full_path;    // on disk
    std::wstring stored_rel;   // archive-relative, '/' separators
    bool is_dir = false;
    std::uint64_t size = 0;
    core::ContentClass content_class = core::ContentClass::Unknown;
    std::string extension;
};

inline core::ContentClass classify(const std::string& ext, const std::wstring& full,
                                   bool is_dir) {
    if (is_dir) return core::ContentClass::Unknown;
    static const std::set<std::string> kCompressed = {
        "zip", "zipx", "7z", "rar", "gz", "tgz", "bz2", "xz", "zst", "lz4", "cab", "jpg",
        "jpeg", "png", "gif", "webp", "mp3", "mp4", "m4a", "mov", "avi", "mkv", "webm",
        "opus", "ogg", "flac", "br", "woff2", "iso", "wim", "swm", "xz", "lcp"};
    static const std::set<std::string> kText = {
        "txt", "md", "log", "cpp", "cc", "h", "hpp", "c", "py", "js", "ts", "json", "xml",
        "csv", "ini", "cfg", "html", "htm", "css", "rs", "go", "java", "sh", "bat", "ps1",
        "yaml", "yml", "toml", "rst", "asm", "sql", "lua", "php"};
    static const std::set<std::string> kAudio = {"wav", "pcm", "raw", "aiff", "aif"};
    static const std::set<std::string> kImage = {"bmp", "tiff", "tif", "ppm", "pgm", "pbm"};
    static const std::set<std::string> kExe = {"exe", "dll", "sys", "com", "scr", "msi",
                                               "elf", "so", "dylib"};

    core::ContentClass by_ext = core::ContentClass::Data;
    if (kCompressed.count(ext)) by_ext = core::ContentClass::AlreadyCompressed;
    else if (kText.count(ext)) by_ext = core::ContentClass::Text;
    else if (kAudio.count(ext)) by_ext = core::ContentClass::AudioSamples;
    else if (kImage.count(ext)) by_ext = core::ContentClass::RawImage;
    else if (kExe.count(ext)) by_ext = core::ContentClass::Executable;
    else if (ext.empty()) by_ext = core::ContentClass::Unknown;

    // Magic sniffing can only upgrade a few classes.
    std::uint8_t magic[12] = {};
    if (read_at(full, 0, magic, 12)) {
        if ((magic[0] == 'M' && magic[1] == 'Z') || (magic[0] == 0x7f && magic[1] == 'E' &&
                                                     magic[2] == 'L' && magic[3] == 'F'))
            return core::ContentClass::Executable;
        if (magic[0] == 'R' && magic[1] == 'I' && magic[2] == 'F' && magic[3] == 'F' &&
            magic[8] == 'W' && magic[9] == 'A' && magic[10] == 'V' && magic[11] == 'E')
            return core::ContentClass::AudioSamples;
    }
    return by_ext;
}

inline void walk_dir_recursive(const std::wstring& dir_full, const std::wstring& rel_prefix,
                               const std::wstring& exclude_lower,
                               std::vector<InputEntry>& out) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(join_path(dir_full, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<WIN32_FIND_DATAW> items;
    do {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
            continue;
        items.push_back(fd);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(items.begin(), items.end(), [](const WIN32_FIND_DATAW& a,
                                             const WIN32_FIND_DATAW& b) {
        return std::wcscmp(a.cFileName, b.cFileName) < 0;
    });
    for (const auto& e : items) {
        std::wstring full = join_path(dir_full, e.cFileName);
        std::wstring rel =
            rel_prefix.empty() ? e.cFileName : rel_prefix + L"/" + e.cFileName;
        if (!exclude_lower.empty() && to_lower_wide(full) == exclude_lower) continue;
        const bool isdir = (e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        InputEntry in;
        in.full_path = full;
        in.stored_rel = rel;
        in.is_dir = isdir;
        in.size = isdir ? 0
                        : ((static_cast<std::uint64_t>(e.nFileSizeHigh) << 32) | e.nFileSizeLow);
        in.extension = extension_of(full);
        in.content_class = classify(in.extension, full, isdir);
        out.push_back(in);
        if (isdir) walk_dir_recursive(full, rel, exclude_lower, out);
    }
}

// Expand user inputs (files/dirs, recursive) into stored entries.
// `exclude_full` (the output archive itself) is skipped when inside a walked dir.
inline bool collect_inputs(const std::vector<std::wstring>& inputs,
                           const std::wstring& exclude_full, std::vector<InputEntry>& out,
                           std::wstring& error) {
    const std::wstring exclude_lower =
        exclude_full.empty() ? std::wstring{} : to_lower_wide(exclude_full);
    std::set<std::wstring> seen;
    auto push_unique = [&](const InputEntry& e) {
        std::wstring key = to_lower_wide(e.stored_rel);
        if (seen.insert(key).second) out.push_back(e);
    };
    for (const auto& input : inputs) {
        if (!path_exists(input)) {
            error = L"input not found: " + input;
            return false;
        }
        std::wstring base = path_basename(input);
        if (base.empty()) {
            error = L"invalid input path: " + input;
            return false;
        }
        if (path_is_file(input)) {
            if (!exclude_lower.empty() && to_lower_wide(input) == exclude_lower) continue;
            InputEntry e;
            e.full_path = input;
            e.stored_rel = base;
            e.is_dir = false;
            e.size = file_size_of(input);
            e.extension = extension_of(input);
            e.content_class = classify(e.extension, input, false);
            push_unique(e);
        } else {
            InputEntry root;
            root.full_path = input;
            root.stored_rel = base;
            root.is_dir = true;
            root.size = 0;
            root.extension = {};
            root.content_class = core::ContentClass::Unknown;
            push_unique(root);
            walk_dir_recursive(input, base, exclude_lower, out);
            // walk_dir_recursive appends directly; dedupe that tail too.
            std::set<std::wstring> uniq;
            std::vector<InputEntry> cleaned;
            for (auto& e : out) {
                if (uniq.insert(to_lower_wide(e.stored_rel)).second) cleaned.push_back(e);
            }
            out = std::move(cleaned);
        }
    }
    return true;
}

}  // namespace lc::platform
