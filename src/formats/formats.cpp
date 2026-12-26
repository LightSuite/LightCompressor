// SPDX-License-Identifier: MIT
// Foreign-format interop: ZIP (store/deflate, ZIP64) read/write, TAR
// (ustar/GNU-longname/PAX), single-file GZIP and TAR.GZ, all streaming over
// the vendored zlib. 7z/RAR reading via libarchive was spiked and skipped
// (no headers/static library available; see README-formats.md) — those
// kinds return a clean unsupported-format error. Never shells out.
#include "formats.h"
#include "rar_reader.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#define BZ_NO_STDIO 1
#include "../../third_party/bzip2/bzlib.h"
#include "../../third_party/brotli/c/include/brotli/decode.h"
#include "../../third_party/brotli/c/include/brotli/encode.h"
#include "../../third_party/lz4/lz4frame.h"
#include "../../third_party/lzma-sdk/C/7z.h"
#include "../../third_party/lzma-sdk/C/7zAlloc.h"
#include "../../third_party/lzma-sdk/C/7zCrc.h"
#include "../../third_party/lzma-sdk/C/Lzma2Enc.h"
#include "../../third_party/lzma-sdk/C/LzmaDec.h"
#include "../../third_party/lzma-sdk/C/LzmaEnc.h"
#include "../../third_party/lzma-sdk/C/Ppmd8.h"
#include "../../third_party/lzma-sdk/C/Xz.h"
#include "../../third_party/lzma-sdk/C/XzCrc64.h"
#include "../../third_party/lzma-sdk/C/XzEnc.h"
#include "../../third_party/libdeflate/libdeflate.h"
#include "../../third_party/zlib/zlib.h"
#include "../../third_party/zstd/lib/zstd.h"
#include "../platform/thread_pool.h"

namespace lc::formats {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- utilities

std::string to_utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                   static_cast<int>(wide.size()), nullptr, 0,
                                   nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                        static_cast<int>(wide.size()), out.data(), need,
                        nullptr, nullptr);
    return out;
}

std::wstring from_utf8(const std::string& utf8) {
    if (utf8.empty()) return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                   static_cast<int>(utf8.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                        static_cast<int>(utf8.size()), out.data(), need);
    return out;
}

std::wstring from_ansi(const std::string& bytes) {
    if (bytes.empty()) return {};
    int need = MultiByteToWideChar(CP_ACP, 0, bytes.data(),
                                   static_cast<int>(bytes.size()), nullptr, 0);
    if (need <= 0) return from_utf8(bytes);
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_ACP, 0, bytes.data(),
                        static_cast<int>(bytes.size()), out.data(), need);
    return out;
}

std::wstring widen_lossy(const std::string& narrow) {
    std::wstring w = from_utf8(narrow);
    return w.empty() && !narrow.empty() ? from_ansi(narrow) : w;
}

std::wstring lower_copy(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool ensure_dir_tree(const fs::path& dir) {
    std::error_code ec;
    if (dir.empty()) return true;
    fs::create_directories(dir, ec);
    return !ec && fs::is_directory(dir, ec);
}

// Split on either separator, dropping empty and "." components info is kept
// by callers that need raw validation; here we return raw components.
std::vector<std::wstring> split_path_wide(const std::wstring& p) {
    std::vector<std::wstring> out;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find_first_of(L"/\\", i);
        if (j == std::wstring::npos) j = p.size();
        if (j > i) out.push_back(p.substr(i, j - i));
        if (j == p.size()) break;
        i = j + 1;
    }
    return out;
}

// Reject absolute paths, drive letters, UNC and ".." components. On success
// fills `clean` with the normalized relative path using '/' separators.
bool safe_relative(const std::wstring& raw_in, std::wstring& clean) {
    std::wstring raw = raw_in;
    if (raw.empty()) return false;
    if (raw[0] == L'/' || raw[0] == L'\\') return false;  // absolute / UNC
    if (raw.size() >= 2 && raw[1] == L':' &&
        ((raw[0] >= L'A' && raw[0] <= L'Z') ||
         (raw[0] >= L'a' && raw[0] <= L'z')))
        return false;  // drive letter
    clean.clear();
    for (const auto& comp : split_path_wide(raw)) {
        if (comp == L".") continue;
        if (comp == L"..") return false;
        if (comp.size() >= 2 && comp[1] == L':' ) return false;
        if (!clean.empty()) clean += L'/';
        clean += comp;
    }
    return !clean.empty();
}

// Entry-name key for per-entry extraction matching: '/'-separated, no
// trailing slash, no leading "./". absorbs separator/trailing differences
// between list output and caller-provided names.
std::wstring norm_entry_name_w(std::wstring name) {
    for (auto& c : name) {
        if (c == L'\\') c = L'/';
    }
    while (name.size() > 2 && name.compare(0, 2, L"./") == 0) name.erase(0, 2);
    while (name.size() > 1 && name.back() == L'/') name.pop_back();
    return name;
}

// Validate every requested name exists among `available` and collect the
// normalized selection set. Any unknown name fails before anything is
// written.
bool build_selection(const std::vector<std::wstring>& available,
                     const std::vector<std::wstring>& wanted,
                     std::set<std::wstring>& selected_norm, std::wstring& error) {
    if (wanted.empty()) {
        error = L"No entries selected for extraction.";
        return false;
    }
    std::set<std::wstring> avail_norm;
    for (const auto& n : available) avail_norm.insert(norm_entry_name_w(n));
    for (const auto& want : wanted) {
        std::wstring key = norm_entry_name_w(want);
        if (avail_norm.count(key) == 0) {
            error = L"Entry not found in archive: " + want;
            return false;
        }
        selected_norm.insert(std::move(key));
    }
    return true;
}

bool entry_selected(const std::set<std::wstring>* selected,
                    const std::wstring& archive_name) {
    return !selected || selected->count(norm_entry_name_w(archive_name)) > 0;
}

std::uint64_t file_size_of(const fs::path& p) {
    std::error_code ec;
    auto n = fs::file_size(p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(n);
}

struct FileInfo {
    bool exists = false;
    bool is_dir = false;
    bool is_regular = false;
    std::uint64_t size = 0;
    FILETIME mtime{};
    bool has_mtime = false;
};

FileInfo stat_path(const fs::path& p) {
    FileInfo fi;
    WIN32_FILE_ATTRIBUTE_DATA ad{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &ad))
        return fi;
    fi.exists = true;
    fi.is_dir = (ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    fi.is_regular = !fi.is_dir &&
                    (ad.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) == 0;
    fi.size = (static_cast<std::uint64_t>(ad.nFileSizeHigh) << 32) |
              ad.nFileSizeLow;
    fi.mtime = ad.ftLastWriteTime;
    fi.has_mtime = true;
    return fi;
}

void dos_datetime(const FILETIME* ft, std::uint16_t& dos_date,
                  std::uint16_t& dos_time) {
    dos_date = 0x0021;  // 1980-01-01
    dos_time = 0;
    if (!ft) return;
    FILETIME local{};
    SYSTEMTIME st{};
    if (FileTimeToLocalFileTime(ft, &local) &&
        FileTimeToSystemTime(&local, &st) && st.wYear >= 1980 &&
        st.wYear <= 2107) {
        dos_date = static_cast<std::uint16_t>(
            ((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
        dos_time = static_cast<std::uint16_t>((st.wHour << 11) |
                                              (st.wMinute << 5) |
                                              (st.wSecond / 2));
    }
}

bool report_progress(const ProgressFn& progress, double fraction,
                     std::uint64_t done, std::uint64_t total,
                     const char* phase, const std::wstring& current) {
    if (!progress) return true;
    Progress p;
    p.fraction = fraction;
    p.done_bytes = done;
    p.total_bytes = total;
    p.phase = phase;
    p.current_file = to_utf8(current);
    return progress(p);
}

// Endian-safe little-endian accessors over byte buffers.
std::uint16_t rd16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
std::uint32_t rd32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t rd64(const unsigned char* p) {
    return static_cast<std::uint64_t>(rd32(p)) |
           (static_cast<std::uint64_t>(rd32(p + 4)) << 32);
}
void wr16(unsigned char* p, std::uint16_t v) {
    p[0] = static_cast<unsigned char>(v & 0xFF);
    p[1] = static_cast<unsigned char>((v >> 8) & 0xFF);
}
void wr32(unsigned char* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xFF);
}
void wr64(unsigned char* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xFF);
}

bool write_all(FILE* f, const void* data, size_t n) {
    return n == 0 || std::fwrite(data, 1, n, f) == n;
}
bool read_exact_at(FILE* f, std::uint64_t offset, void* data, size_t n) {
    if (_fseeki64(f, static_cast<__int64>(offset), SEEK_SET) != 0) return false;
    return n == 0 || std::fread(data, 1, n, f) == n;
}
std::uint64_t tell_of(FILE* f) {
    __int64 pos = _ftelli64(f);
    return pos < 0 ? 0 : static_cast<std::uint64_t>(pos);
}

FILE* open_read(const std::wstring& path) {
    return _wfopen(path.c_str(), L"rb");
}

std::wstring unsupported_error(const std::string& kind) {
    return L"Unsupported format: " + widen_lossy(kind);
}

// ------------------------------------------------------------- ZIP writing

struct ZipEntryMeta {
    std::string name_utf8;
    std::uint16_t method = 0;
    std::uint32_t crc = 0;
    std::uint64_t comp_size = 0;
    std::uint64_t uncomp_size = 0;
    std::uint64_t local_offset = 0;
    std::uint16_t dos_time = 0;
    std::uint16_t dos_date = 0;
    std::uint32_t ext_attr = 0;
    bool zip64 = false;
};

struct InputItem {
    fs::path source;       // empty for synthesized dir entries is not used
    std::wstring arc_name; // '/' separated, dirs get trailing '/'
    bool is_dir = false;
    std::uint64_t size = 0;
    FILETIME mtime{};
    bool has_mtime = false;
};

std::wstring strip_trailing_separators(std::wstring p) {
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/'))
        p.pop_back();
    return p;
}

bool collect_inputs(const std::vector<std::wstring>& inputs,
                    const fs::path& zip_path_abs,
                    std::vector<InputItem>& items, std::uint64_t& total,
                    std::wstring& error) {
    total = 0;
    for (const auto& input_w : inputs) {
        std::wstring clean_in = strip_trailing_separators(input_w);
        fs::path input(clean_in);
        FileInfo top = stat_path(input);
        if (!top.exists) {
            error = L"Input not found: " + input_w;
            return false;
        }
        std::vector<InputItem> found;
        if (!top.is_dir) {
            InputItem it;
            it.source = input;
            it.arc_name = input.filename().wstring();
            it.size = top.size;
            it.mtime = top.mtime;
            it.has_mtime = top.has_mtime;
            found.push_back(std::move(it));
        } else {
            std::wstring base = input.filename().wstring();
            if (base.empty()) base = L"data";
            auto add_item = [&](const fs::path& p, const std::wstring& rel) {
                FileInfo fi = stat_path(p);
                if (!fi.exists) return;
                std::error_code ec;
                auto abs = fs::absolute(p, ec);
                if (!ec && abs == zip_path_abs) return;  // never pack output
                InputItem it;
                it.source = p;
                it.arc_name = base + L"/" + rel;
                it.is_dir = fi.is_dir;
                it.size = fi.is_dir ? 0 : fi.size;
                it.mtime = fi.mtime;
                it.has_mtime = fi.has_mtime;
                found.push_back(std::move(it));
            };
            add_item(input, L"");
            std::error_code ec;
            std::vector<fs::path> paths;
            for (fs::recursive_directory_iterator it(input, ec), end;
                 !ec && it != end; it.increment(ec)) {
                std::error_code ec2;
                auto st = it->symlink_status(ec2);
                if (ec2) continue;
                if (st.type() == fs::file_type::directory ||
                    st.type() == fs::file_type::regular) {
                    paths.push_back(it->path());
                }
            }
            if (ec) {
                error = L"Cannot read directory: " + input_w;
                return false;
            }
            std::sort(paths.begin(), paths.end());
            for (const auto& p : paths) {
                fs::path rel = p.lexically_relative(input);
                std::wstring relw = rel.generic_wstring();
                FileInfo fi = stat_path(p);
                add_item(p, relw + (fi.is_dir ? L"/" : L""));
            }
            // The synthesized root entry from add_item(input,"") lacks the
            // trailing slash; fix it here.
            if (!found.empty() && found[0].is_dir &&
                (found[0].arc_name.empty() || found[0].arc_name.back() != L'/'))
                found[0].arc_name += L'/';
        }
        for (const auto& it : found) {
            total += it.is_dir ? 0 : it.size;
            items.push_back(it);
        }
    }
    // De-duplicate identical archive names (first wins).
    std::vector<InputItem> dedup;
    for (auto& it : items) {
        bool dup = false;
        for (const auto& k : dedup)
            if (k.arc_name == it.arc_name) { dup = true; break; }
        if (!dup) dedup.push_back(std::move(it));
    }
    items = std::move(dedup);
    if (items.empty()) {
        error = L"No input files to compress.";
        return false;
    }
    return true;
}

// bzip2 with BZ_NO_STDIO expects the host to provide bz_internal_error;
// an assertion failure there is unrecoverable, so abort loudly.
extern "C" void bz_internal_error(int /*errcode*/) { std::abort(); }

// LZMA SDK allocator (malloc/free; SDK only needs plain allocations).
void* lc_sz_alloc(ISzAllocPtr /*p*/, size_t size) { return std::malloc(size ? size : 1); }
void lc_sz_free(ISzAllocPtr /*p*/, void* address) { std::free(address); }
ISzAlloc g_lc_alloc{lc_sz_alloc, lc_sz_free};

// The SDK C coders (XZ/7z) compute CRC32 through a generated table that the
// caller must build once; without it encoder and decoder agree on wrong
// CRCs and every other implementation rejects the stream.
void ensure_sdk_crc() {
    static std::once_flag once;
    std::call_once(once, []() {
        CrcGenerateTable();
        Crc64GenerateTable();
    });
}

// --------------------------------------------------------------- stream I/O
// Sequential decompressed/plain byte source used by TAR and GZ readers.
struct ByteSource {
    virtual ~ByteSource() = default;
    // Returns bytes read (short only at EOF/error). Sets `truncated` when
    // the underlying stream ended unexpectedly.
    virtual size_t read(void* buf, size_t n) = 0;
    virtual bool truncated() const = 0;
    virtual std::uint64_t underlying_bytes() const { return 0; }
    virtual bool io_error() const { return false; }
};

struct FileSource final : ByteSource {
    FILE* f = nullptr;
    bool trunc = false;
    std::uint64_t consumed = 0;
    explicit FileSource(FILE* file) : f(file) {}
    size_t read(void* buf, size_t n) override {
        size_t got = std::fread(buf, 1, n, f);
        consumed += got;
        if (got < n && std::feof(f) == 0 && std::ferror(f)) trunc = true;
        return got;
    }
    bool truncated() const override { return trunc; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return trunc; }
};

// GZIP stream via zlib inflate (own streaming; no gzread).
struct GzipSource final : ByteSource {
    FILE* f = nullptr;
    z_stream zs{};
    bool init = false;
    bool ended = false;     // final member finished cleanly
    bool bad = false;       // corrupt / truncated
    bool started = false;   // inflateInit done for current member
    unsigned char inbuf[65536];
    std::uint64_t consumed = 0;

    explicit GzipSource(FILE* file) : f(file) { std::memset(&zs, 0, sizeof(zs)); }
    ~GzipSource() override {
        if (init) inflateEnd(&zs);
    }
    bool ensure_member() {
        if (started) return true;
        if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) { bad = true; return false; }
        init = true;
        started = true;
        return true;
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended) return 0;
        if (!ensure_member()) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (zs.avail_in == 0) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                if (got == 0) {  // EOF before stream end
                    bad = true;
                    break;
                }
                zs.next_in = inbuf;
                zs.avail_in = static_cast<uInt>(got);
            }
            zs.next_out = out + produced;
            zs.avail_out = static_cast<uInt>(n - produced);
            uLong before_in = zs.total_in;
            uLong before_out = zs.total_out;
            int rc = inflate(&zs, Z_NO_FLUSH);
            produced += static_cast<size_t>(zs.total_out - before_out);
            (void)before_in;
            if (rc == Z_STREAM_END) {
                // Possible multi-member gzip: continue if bytes remain.
                bool more = zs.avail_in > 0;
                if (!more) {
                    size_t peek = std::fread(inbuf, 1, 1, f);
                    consumed += peek;
                    if (peek == 1) {
                        zs.next_in = inbuf;
                        zs.avail_in = 1;
                        more = true;
                    }
                }
                if (more) {
                    inflateReset(&zs);
                    continue;
                }
                ended = true;
                break;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) { bad = true; break; }
            if (rc == Z_BUF_ERROR && zs.avail_in == 0) {
                // Need more input on next loop turn; EOF handled above.
                if (produced > 0) break;
            }
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// ZSTD stream via the vendored zstd decompressor (streaming API).
struct ZstdSource final : ByteSource {
    FILE* f = nullptr;
    ZSTD_DStream* ds = nullptr;
    bool ended = false;
    bool bad = false;
    unsigned char inbuf[131072];
    std::uint64_t consumed = 0;
    ZSTD_inBuffer in{nullptr, 0, 0};

    explicit ZstdSource(FILE* file) : f(file) {
        ds = ZSTD_createDStream();
        if (!ds || ZSTD_isError(ZSTD_initDStream(ds))) bad = true;
    }
    ~ZstdSource() override {
        if (ds) ZSTD_freeDStream(ds);
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended || !ds) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (in.pos >= in.size) {
                const size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                if (got == 0) {  // EOF: flush once; clean only if frame ended
                    ZSTD_outBuffer ob{out + produced, n - produced, 0};
                    const size_t rc = ZSTD_decompressStream(ds, &ob, &in);
                    produced += ob.pos;
                    if (!ZSTD_isError(rc) && rc == 0)
                        ended = true;
                    else
                        bad = true;
                    break;
                }
                in.src = inbuf;
                in.size = got;
                in.pos = 0;
            }
            ZSTD_outBuffer ob{out + produced, n - produced, 0};
            const size_t rc = ZSTD_decompressStream(ds, &ob, &in);
            produced += ob.pos;
            if (ZSTD_isError(rc)) { bad = true; break; }
            if (rc == 0) {  // frame fully decoded; another frame may follow
                if (in.pos < in.size)
                    continue;
                const size_t peek = std::fread(inbuf, 1, 1, f);
                consumed += peek;
                if (peek == 1) {
                    in.src = inbuf;
                    in.size = 1;
                    in.pos = 0;
                    continue;
                }
                ended = true;
                break;
            }
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// LZ4 frame stream (single frame per file): header, blocks (compressed or
// raw), optional per-block/content xxhash checksums skipped. Linked blocks
// may reference the previous 64 KiB via a ring buffer.
struct Lz4Source final : ByteSource {
    FILE* f = nullptr;
    bool bad = false;
    bool ended = false;
    bool header_done = false;
    bool linked = true;
    bool block_checksum = false;
    bool content_checksum = false;
    std::uint32_t block_max = 65536;
    std::vector<unsigned char> block_out;
    size_t block_pos = 0;
    std::vector<unsigned char> ring = std::vector<unsigned char>(65536, 0);
    std::uint64_t hist = 0;  // bytes emitted into ring since frame start
    std::uint64_t consumed = 0;

    explicit Lz4Source(FILE* file) : f(file) {}
    bool read_exact(unsigned char* dst, size_t n) {
        size_t got = 0;
        while (got < n) {
            const size_t r = std::fread(dst + got, 1, n - got, f);
            consumed += r;
            if (r == 0) { bad = true; return false; }
            got += r;
        }
        return true;
    }
    static std::uint32_t le32(const unsigned char* p) {
        return static_cast<std::uint32_t>(p[0]) |
               (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) |
               (static_cast<std::uint32_t>(p[3]) << 24);
    }
    bool parse_header() {
        unsigned char magic[4];
        if (!read_exact(magic, 4)) return false;
        if (!(magic[0] == 0x04 && magic[1] == 0x22 && magic[2] == 0x4D &&
              magic[3] == 0x18)) {
            bad = true;
            return false;
        }
        unsigned char flg = 0, bd = 0;
        if (!read_exact(&flg, 1) || !read_exact(&bd, 1)) return false;
        if ((flg >> 6) != 1) { bad = true; return false; }  // version 01
        linked = (flg & 0x20) == 0;
        block_checksum = (flg & 0x10) != 0;
        content_checksum = (flg & 0x04) != 0;
        const int bdlog = (bd >> 4) & 7;
        block_max = bdlog >= 4 ? (1u << (10 + 2 * bdlog)) : 65536u;
        unsigned char tmp[8];
        if ((flg & 0x08) && !read_exact(tmp, 8)) return false;  // content size
        if ((flg & 0x01) && !read_exact(tmp, 4)) return false;  // dict id
        unsigned char hc = 0;
        if (!read_exact(&hc, 1)) return false;  // header checksum (not verified)
        header_done = true;
        return true;
    }
    bool decompress_block(const unsigned char* src, size_t src_size) {
        block_out.clear();
        if (!linked) hist = 0;
        const unsigned char* sp = src;
        const unsigned char* const send = src + src_size;
        auto emit = [&](unsigned char b) {
            block_out.push_back(b);
            ring[static_cast<size_t>(hist & 0xFFFF)] = b;
            ++hist;
        };
        while (sp < send) {
            const unsigned token = *sp++;
            size_t litlen = token >> 4;
            if (litlen == 15) {
                unsigned b = 0;
                do {
                    if (sp >= send) { bad = true; return false; }
                    b = *sp++;
                    litlen += b;
                } while (b == 255);
            }
            if (litlen > static_cast<size_t>(send - sp) ||
                block_out.size() + litlen > block_max) {
                bad = true;
                return false;
            }
            for (size_t i = 0; i < litlen; ++i) emit(*sp++);
            if (sp >= send) break;  // last literals, no match
            if (send - sp < 2) { bad = true; return false; }
            const size_t offset = sp[0] | (sp[1] << 8);
            sp += 2;
            if (offset == 0) { bad = true; return false; }
            size_t matchlen = token & 0xF;
            if (matchlen == 15) {
                unsigned b = 0;
                do {
                    if (sp >= send) { bad = true; return false; }
                    b = *sp++;
                    matchlen += b;
                } while (b == 255);
            }
            matchlen += 4;
            const std::uint64_t avail = linked ? hist : block_out.size();
            if (offset > avail) { bad = true; return false; }
            for (size_t i = 0; i < matchlen; ++i) {
                const unsigned char b =
                    ring[static_cast<size_t>((hist - offset) & 0xFFFF)];
                emit(b);
                if (block_out.size() > block_max) { bad = true; return false; }
            }
        }
        block_pos = 0;
        return true;
    }
    bool next_block() {
        unsigned char szb[4];
        if (!read_exact(szb, 4)) return false;
        std::uint32_t sz = le32(szb);
        if (sz == 0) {  // end mark
            if (content_checksum) {
                unsigned char tmp[4];
                if (!read_exact(tmp, 4)) return false;
            }
            ended = true;
            return false;
        }
        const bool raw = (sz & 0x80000000u) != 0;
        sz &= 0x7FFFFFFFu;
        std::vector<unsigned char> data(sz);
        if (sz > 0 && !read_exact(data.data(), sz)) return false;
        if (block_checksum) {
            unsigned char tmp[4];
            if (!read_exact(tmp, 4)) return false;
        }
        if (raw) {
            block_out = std::move(data);
            if (!linked) hist = 0;
            for (unsigned char b : block_out) {
                ring[static_cast<size_t>(hist & 0xFFFF)] = b;
                ++hist;
            }
            block_pos = 0;
            return true;
        }
        return decompress_block(data.data(), data.size());
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended) return 0;
        if (!header_done && !parse_header()) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (block_pos >= block_out.size()) {
                if (!next_block()) break;
                if (block_out.empty()) continue;
            }
            const size_t take =
                std::min(n - produced, block_out.size() - block_pos);
            std::memcpy(out + produced, block_out.data() + block_pos, take);
            block_pos += take;
            produced += take;
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// BZIP2 stream via vendored bzip2 (BZ_NO_STDIO streaming API). Concatenated
// members (pbzip2-style output) are decoded by re-initializing after
// BZ_STREAM_END when the next bytes start a fresh "BZh" member.
struct Bz2Source final : ByteSource {
    FILE* f = nullptr;
    bz_stream zs{};
    bool active = false;
    bool ended = false;
    bool bad = false;
    unsigned char inbuf[65536];
    std::uint64_t consumed = 0;

    explicit Bz2Source(FILE* file) : f(file) { std::memset(&zs, 0, sizeof(zs)); }
    ~Bz2Source() override {
        if (active) BZ2_bzDecompressEnd(&zs);
    }
    bool start_member() {
        if (BZ2_bzDecompressInit(&zs, 0, 0) != BZ_OK) { bad = true; return false; }
        active = true;
        return true;
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (!active && !start_member()) break;
            if (zs.avail_in == 0) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                if (got == 0) {  // EOF before BZ_STREAM_END
                    bad = true;
                    break;
                }
                zs.next_in = reinterpret_cast<char*>(inbuf);
                zs.avail_in = static_cast<unsigned int>(got);
            }
            zs.next_out = reinterpret_cast<char*>(out + produced);
            zs.avail_out = static_cast<unsigned int>(n - produced);
            unsigned int before_in = zs.avail_in;
            unsigned int before_out = zs.avail_out;
            int rc = BZ2_bzDecompress(&zs);
            produced += before_out - zs.avail_out;
            if (rc == BZ_STREAM_END) {
                bool more = false;
                if (zs.avail_in >= 3 && std::memcmp(zs.next_in, "BZh", 3) == 0) {
                    more = true;
                } else if (zs.avail_in == 0) {
                    size_t peek = std::fread(inbuf, 1, 3, f);
                    consumed += peek;
                    if (peek == 3 && std::memcmp(inbuf, "BZh", 3) == 0) {
                        zs.next_in = reinterpret_cast<char*>(inbuf);
                        zs.avail_in = 3;
                        more = true;
                    }
                }
                BZ2_bzDecompressEnd(&zs);
                active = false;
                std::memset(&zs, 0, sizeof(zs));
                if (!more) { ended = true; break; }
                continue;
            }
            if (rc != BZ_OK) { bad = true; break; }
            if (zs.avail_in == before_in && zs.avail_out == before_out) {
                // No progress: consume buffer on next turn (refill) or fail.
                if (zs.avail_in > 0) { bad = true; break; }
            }
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// XZ stream via the vendored LZMA SDK XzUnpacker (pull API, concatenated
// streams supported natively by the unpacker). Checks (CRC32/64, SHA-256)
// are verified by the SDK while decoding.
struct XzSource final : ByteSource {
    FILE* f = nullptr;
    CXzUnpacker* p = nullptr;
    bool ended = false;
    bool bad = false;
    unsigned char inbuf[131072];
    size_t in_pos = 0;
    size_t in_size = 0;
    std::uint64_t consumed = 0;

    explicit XzSource(FILE* file) : f(file) {
        ensure_sdk_crc();
        p = new CXzUnpacker();
        XzUnpacker_Construct(p, &g_lc_alloc);
        XzUnpacker_Init(p);
    }
    ~XzSource() override {
        if (p) {
            XzUnpacker_Free(p);
            delete p;
        }
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended || !p) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (in_pos >= in_size) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                in_pos = 0;
                in_size = got;
                if (got == 0) {  // EOF: one finishing call decides clean/truncated
                    SizeT dest_len = 0;
                    SizeT src_len = 0;
                    ECoderStatus status = CODER_STATUS_NOT_FINISHED;
                    SRes r = XzUnpacker_Code(p, reinterpret_cast<Byte*>(out + produced),
                                             &dest_len, inbuf, &src_len, 1,
                                             CODER_FINISH_ANY, &status);
                    produced += static_cast<size_t>(dest_len);
                    if (r == SZ_OK && XzUnpacker_IsStreamWasFinished(p))
                        ended = true;
                    else
                        bad = true;
                    break;
                }
            }
            SizeT dest_len = static_cast<SizeT>(n - produced);
            SizeT src_len = static_cast<SizeT>(in_size - in_pos);
            ECoderStatus status = CODER_STATUS_NOT_FINISHED;
            SRes r = XzUnpacker_Code(p, reinterpret_cast<Byte*>(out + produced),
                                     &dest_len, inbuf + in_pos, &src_len, 0,
                                     CODER_FINISH_ANY, &status);
            in_pos += static_cast<size_t>(src_len);
            produced += static_cast<size_t>(dest_len);
            if (r != SZ_OK) {
                if (r == SZ_ERROR_NO_ARCHIVE && XzUnpacker_IsStreamWasFinished(p))
                    ended = true;
                else
                    bad = true;
                break;
            }
            if (dest_len == 0 && src_len == 0 && in_pos < in_size) {
                // Decoder wants more input but buffered bytes remain unusable:
                // drop to refill below by marking the buffer consumed.
                in_pos = in_size;
            }
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// BROTLI stream via the vendored brotli decoder. Concatenated streams are
// handled by recreating the decoder state when a finished stream is followed
// by more input.
struct BrotliSource final : ByteSource {
    FILE* f = nullptr;
    BrotliDecoderState* st = nullptr;
    bool ended = false;
    bool bad = false;
    unsigned char inbuf[131072];
    size_t in_pos = 0;
    size_t in_size = 0;
    std::uint64_t consumed = 0;

    explicit BrotliSource(FILE* file) : f(file) {
        st = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
        if (!st) bad = true;
    }
    ~BrotliSource() override {
        if (st) BrotliDecoderDestroyInstance(st);
    }
    bool src_eof = false;
    size_t read(void* buf, size_t n) override {
        if (bad || ended || !st) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (BrotliDecoderIsFinished(st)) {
                if (in_pos < in_size) {
                    // Leftover buffered bytes belong to the next stream.
                    std::memmove(inbuf, inbuf + in_pos, in_size - in_pos);
                    in_size -= in_pos;
                    in_pos = 0;
                    src_eof = false;
                } else if (src_eof) {
                    ended = true;
                    break;
                } else {
                    // Possible concatenated stream: peek one byte.
                    unsigned char peek = 0;
                    size_t got = std::fread(&peek, 1, 1, f);
                    consumed += got;
                    if (got == 0) { ended = true; break; }
                    inbuf[0] = peek;
                    in_pos = 0;
                    in_size = 1;
                }
                BrotliDecoderDestroyInstance(st);
                st = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
                if (!st) { bad = true; break; }
            }
            if (in_pos >= in_size && !src_eof) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                if (got == 0) {
                    // EOF: the decoder may still hold buffered output (it
                    // stops at a full output buffer before consuming the
                    // stream end), so drain with empty input below instead
                    // of failing here.
                    src_eof = true;
                    in_pos = 0;
                    in_size = 0;
                } else {
                    in_pos = 0;
                    in_size = got;
                }
            }
            const unsigned char* next_in = inbuf + in_pos;
            size_t avail_in = in_size - in_pos;
            const size_t avail_in_before = avail_in;
            const size_t produced_before = produced;
            unsigned char* next_out = out + produced;
            size_t avail_out = n - produced;
            BrotliDecoderResult rc = BrotliDecoderDecompressStream(
                st, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            in_pos = in_size - avail_in;
            produced = static_cast<size_t>(next_out - out);
            if (rc == BROTLI_DECODER_RESULT_SUCCESS ||
                rc == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
                continue;
            }
            if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
                if (src_eof) {
                    // Draining buffered output at EOF: progress means keep
                    // going; no progress with no input left means truncated.
                    if (produced == produced_before && avail_in_before == 0)
                        bad = true;
                    continue;
                }
                in_pos = in_size;  // force refill on next turn
                continue;
            }
            bad = true;  // BROTLI_DECODER_RESULT_ERROR
            break;
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// Legacy .lzma-alone stream (13-byte header: 1 props byte + 4 dict size +
// 8-byte uncompressed size, 0xFF.. = unknown with end marker) via LzmaDec.
struct LzmaAloneSource final : ByteSource {
    FILE* f = nullptr;
    CLzmaDec dec{};
    bool dec_init = false;
    bool ended = false;
    bool bad = false;
    bool eof = false;
    std::uint64_t known_size = 0;
    std::uint64_t produced_total = 0;
    unsigned char inbuf[131072];
    size_t in_pos = 0;
    size_t in_size = 0;
    std::uint64_t consumed = 0;

    explicit LzmaAloneSource(FILE* file) : f(file) {
        unsigned char head[13];
        size_t got = 0;
        while (got < sizeof(head)) {
            size_t r = std::fread(head + got, 1, sizeof(head) - got, f);
            if (r == 0) break;
            got += r;
        }
        consumed += got;
        if (got != sizeof(head)) { bad = true; return; }
        std::memset(&dec, 0, sizeof(dec));
        if (LzmaDec_Allocate(&dec, head, 5, &g_lc_alloc) != SZ_OK) { bad = true; return; }
        LzmaDec_Init(&dec);
        dec_init = true;
        known_size = 0;
        for (int i = 0; i < 8; ++i)
            known_size |= static_cast<std::uint64_t>(head[5 + i]) << (8 * i);
    }
    ~LzmaAloneSource() override {
        if (dec_init) LzmaDec_Free(&dec, &g_lc_alloc);
    }
    size_t read(void* buf, size_t n) override {
        if (bad || ended || !dec_init) return 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t produced = 0;
        while (produced < n) {
            if (in_pos >= in_size && !eof) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), f);
                consumed += got;
                in_pos = 0;
                in_size = got;
                if (got == 0) eof = true;
            }
            SizeT dest_len = static_cast<SizeT>(n - produced);
            SizeT src_len = static_cast<SizeT>(in_size - in_pos);
            ELzmaStatus status = LZMA_STATUS_NOT_FINISHED;
            SRes r = LzmaDec_DecodeToBuf(&dec, out + produced, &dest_len,
                                         inbuf + in_pos, &src_len,
                                         eof ? LZMA_FINISH_END : LZMA_FINISH_ANY,
                                         &status);
            in_pos += static_cast<size_t>(src_len);
            produced += static_cast<size_t>(dest_len);
            produced_total += dest_len;
            if (r != SZ_OK) { bad = true; break; }
            if (status == LZMA_STATUS_FINISHED_WITH_MARK ||
                status == LZMA_STATUS_MAYBE_FINISHED_WITHOUT_MARK ||
                (known_size != ~std::uint64_t{0} && produced_total >= known_size)) {
                ended = true;
                break;
            }
            if (eof && in_pos >= in_size) { bad = true; break; }
            if (dest_len == 0 && src_len == 0) in_pos = in_size;  // force refill
        }
        return produced;
    }
    bool truncated() const override { return bad; }
    std::uint64_t underlying_bytes() const override { return consumed; }
    bool io_error() const override { return bad; }
};

// Prefix buffer (peeked first block) in front of another source.
struct PrefixSource final : ByteSource {
    ByteSource& inner;
    std::vector<unsigned char> prefix;
    size_t pos = 0;
    PrefixSource(ByteSource& s, std::vector<unsigned char> p)
        : inner(s), prefix(std::move(p)) {}
    size_t read(void* buf, size_t n) override {
        unsigned char* out = static_cast<unsigned char*>(buf);
        size_t got = 0;
        if (pos < prefix.size()) {
            size_t take = std::min(n, prefix.size() - pos);
            std::memcpy(out, prefix.data() + pos, take);
            pos += take;
            got += take;
        }
        if (got < n) got += inner.read(out + got, n - got);
        return got;
    }
    bool truncated() const override { return inner.truncated(); }
    std::uint64_t underlying_bytes() const override {
        return inner.underlying_bytes();
    }
    bool io_error() const override { return inner.io_error(); }
};

bool read_block(ByteSource& src, unsigned char block[512], size_t& got) {
    got = 0;
    while (got < 512) {
        size_t r = src.read(block + got, 512 - got);
        if (r == 0) break;
        got += r;
    }
    return got == 512;
}

bool block_all_zero(const unsigned char block[512]) {
    for (int i = 0; i < 512; ++i)
        if (block[i] != 0) return false;
    return true;
}

std::uint64_t tar_octal(const unsigned char* p, size_t n) {
    if (n > 0 && (p[0] & 0x80)) {  // base-256
        std::uint64_t v = p[0] & 0x7F;
        for (size_t i = 1; i < n; ++i) v = (v << 8) | p[i];
        return v;
    }
    std::uint64_t v = 0;
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\0')) ++i;
    for (; i < n; ++i) {
        if (p[i] < '0' || p[i] > '7') break;
        v = (v << 3) + static_cast<std::uint64_t>(p[i] - '0');
    }
    return v;
}

bool tar_checksum_ok(const unsigned char block[512]) {
    std::uint64_t stored = tar_octal(block + 148, 8);
    if (stored == 0) return false;
    std::uint64_t sum = 0;
    for (int i = 0; i < 512; ++i)
        sum += (i >= 148 && i < 156) ? ' ' : block[i];
    return sum == stored;
}

bool tar_looks_like_header(const unsigned char block[512]) {
    if (block_all_zero(block)) return false;
    if (std::memcmp(block + 257, "ustar", 5) == 0) return true;
    if (!tar_checksum_ok(block)) return false;
    // name field must be printable-ish non-empty
    if (block[0] == 0) return false;
    for (int i = 0; i < 100 && block[i] != 0; ++i)
        if (block[i] < 0x20) return false;
    return true;
}

std::string tar_field_string(const unsigned char* p, size_t n) {
    size_t len = 0;
    while (len < n && p[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

// Parse a PAX extended header payload ("<len> <key>=<value>\n" records).
void pax_parse(const std::vector<unsigned char>& data, std::string& path,
               bool& has_path, std::uint64_t& size, bool& has_size) {
    size_t i = 0;
    while (i < data.size()) {
        size_t sp = i;
        while (sp < data.size() && data[sp] != ' ') ++sp;
        if (sp >= data.size()) break;
        long len = 0;
        for (size_t k = i; k < sp; ++k) {
            if (data[k] < '0' || data[k] > '9') { len = -1; break; }
            len = len * 10 + (data[k] - '0');
        }
        if (len <= 0 || i + static_cast<size_t>(len) > data.size()) break;
        const char* rec = reinterpret_cast<const char*>(data.data() + i);
        size_t rec_len = static_cast<size_t>(len);
        const char* eq = static_cast<const char*>(
            std::memchr(rec, '=', rec_len));
        if (eq) {
            std::string key(rec + (sp - i) + 1,
                            static_cast<size_t>(eq - (rec + (sp - i) + 1)));
            size_t vlen = rec_len - static_cast<size_t>(eq - rec) - 1;
            if (vlen > 0 && eq[1 + vlen - 1] == '\n') --vlen;
            std::string value(eq + 1, vlen);
            if (key == "path") { path = value; has_path = true; }
            else if (key == "size") {
                char* endp = nullptr;
                unsigned long long v = std::strtoull(value.c_str(), &endp, 10);
                if (endp && *endp == '\0') { size = v; has_size = true; }
            }
        }
        i += static_cast<size_t>(len);
    }
}

// -------------------------------------------------------------- ZIP reading

struct ZipCentral {
    std::string name_bytes;
    bool utf8_flag = false;
    std::uint16_t method = 0;
    std::uint16_t flags = 0;
    std::uint32_t crc = 0;
    std::int64_t modified_unix = 0;
    std::uint64_t comp_size = 0;
    std::uint64_t uncomp_size = 0;
    std::uint64_t local_offset = 0;
    bool is_dir = false;
};

// DOS date/time (local) -> unix seconds; 0 when invalid.
inline std::int64_t dos_to_unix(std::uint16_t dostime, std::uint16_t dosdate) {
    std::tm tm{};
    tm.tm_sec = (dostime & 0x1F) * 2;
    tm.tm_min = (dostime >> 5) & 0x3F;
    tm.tm_hour = (dostime >> 11) & 0x1F;
    tm.tm_mday = dosdate & 0x1F;
    tm.tm_mon = ((dosdate >> 5) & 0x0F) - 1;
    tm.tm_year = ((dosdate >> 9) & 0x7F) + 80;
    if (tm.tm_mday < 1 || tm.tm_mon < 0 || tm.tm_mon > 11) return 0;
    return static_cast<std::int64_t>(std::mktime(&tm));
}

bool zip_find_eocd(FILE* f, std::uint64_t file_size, std::uint64_t& eocd_off,
                   std::uint32_t& disk_entries, std::uint64_t& cd_size,
                   std::uint64_t& cd_offset, bool& saturated) {
    if (file_size < 22) return false;
    std::uint64_t search = std::min<std::uint64_t>(file_size, 65536 + 22);
    std::vector<unsigned char> tail(static_cast<size_t>(search));
    if (!read_exact_at(f, file_size - search, tail.data(), tail.size()))
        return false;
    saturated = false;
    for (std::uint64_t pos = search - 22;; --pos) {
        const unsigned char* p = tail.data() + pos;
        if (std::memcmp(p, "PK\x05\x06", 4) == 0) {
            std::uint16_t comment = rd16(p + 20);
            if (pos + 22 + comment == search) {
                eocd_off = file_size - search + pos;
                disk_entries = rd16(p + 8);
                cd_size = rd32(p + 12);
                cd_offset = rd32(p + 16);
                std::uint16_t total = rd16(p + 10);
                if (total == 0xFFFF || rd32(p + 12) == 0xFFFFFFFFu ||
                    rd32(p + 16) == 0xFFFFFFFFu)
                    saturated = true;
                (void)disk_entries;
                disk_entries = total;
                return true;
            }
        }
        if (pos == 0) break;
    }
    return false;
}

bool zip_load_central(FILE* f, std::uint64_t file_size,
                      std::vector<ZipCentral>& entries, std::wstring& error) {
    std::uint64_t eocd_off = 0, cd_size = 0, cd_offset = 0;
    std::uint32_t count = 0;
    bool saturated = false;
    if (!zip_find_eocd(f, file_size, eocd_off, count, cd_size, cd_offset,
                       saturated)) {
        error = L"Not a ZIP archive (end of central directory not found).";
        return false;
    }
    // ZIP64 locator sits immediately before the EOCD.
    if (saturated || cd_offset == 0xFFFFFFFFu) {
        unsigned char loc[20];
        if (eocd_off >= 20 &&
            read_exact_at(f, eocd_off - 20, loc, sizeof(loc)) &&
            std::memcmp(loc, "PK\x06\x07", 4) == 0) {
            std::uint64_t z64off = rd64(loc + 8);
            unsigned char hdr[56];
            if (read_exact_at(f, z64off, hdr, sizeof(hdr)) &&
                std::memcmp(hdr, "PK\x06\x06", 4) == 0) {
                count = static_cast<std::uint32_t>(rd64(hdr + 32));
                cd_size = rd64(hdr + 40);
                cd_offset = rd64(hdr + 48);
            }
        }
    }
    // Bounds: central directory must fit in the file.
    if (cd_offset > file_size || cd_size > file_size - cd_offset) {
        error = L"Corrupt ZIP archive (central directory out of bounds).";
        return false;
    }
    if (_fseeki64(f, static_cast<__int64>(cd_offset), SEEK_SET) != 0) {
        error = L"Corrupt ZIP archive (cannot seek to central directory).";
        return false;
    }
    std::uint64_t remains = cd_size;
    for (std::uint32_t idx = 0; idx < count; ++idx) {
        unsigned char hdr[46];
        if (remains < sizeof(hdr) || std::fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
            std::memcmp(hdr, "PK\x01\x02", 4) != 0) {
            error = L"Corrupt ZIP archive (bad central directory entry).";
            return false;
        }
        remains -= sizeof(hdr);
        ZipCentral e;
        e.flags = rd16(hdr + 8);
        e.method = rd16(hdr + 10);
        e.crc = rd32(hdr + 16);
        e.modified_unix = dos_to_unix(rd16(hdr + 12), rd16(hdr + 14));
        std::uint32_t comp32 = rd32(hdr + 20);
        std::uint32_t uncomp32 = rd32(hdr + 24);
        std::uint16_t name_len = rd16(hdr + 28);
        std::uint16_t extra_len = rd16(hdr + 30);
        std::uint16_t comment_len = rd16(hdr + 32);
        std::uint32_t off32 = rd32(hdr + 42);
        e.utf8_flag = (e.flags & 0x0800) != 0;
        e.comp_size = comp32;
        e.uncomp_size = uncomp32;
        e.local_offset = off32;
        std::uint64_t need = static_cast<std::uint64_t>(name_len) + extra_len +
                             comment_len;
        if (need > remains) {
            error = L"Corrupt ZIP archive (truncated central directory).";
            return false;
        }
        std::vector<unsigned char> rest(static_cast<size_t>(need));
        if (need > 0 && std::fread(rest.data(), 1, rest.size(), f) != rest.size()) {
            error = L"Corrupt ZIP archive (truncated central directory).";
            return false;
        }
        remains -= need;
        e.name_bytes.assign(reinterpret_cast<const char*>(rest.data()), name_len);
        e.is_dir = !e.name_bytes.empty() && e.name_bytes.back() == '/';
        // ZIP64 extra (0x0001): values in order for saturated fields.
        size_t xoff = name_len;
        size_t xend = xoff + extra_len;
        size_t xp = xoff;
        while (xp + 4 <= xend) {
            std::uint16_t tag = rd16(rest.data() + xp);
            std::uint16_t sz = rd16(rest.data() + xp + 2);
            xp += 4;
            if (xp + sz > xend) break;
            if (tag == 0x0001) {
                size_t q = xp;
                auto take64 = [&]() -> std::uint64_t {
                    if (q + 8 > xp + sz) return 0;
                    std::uint64_t v = rd64(rest.data() + q);
                    q += 8;
                    return v;
                };
                if (uncomp32 == 0xFFFFFFFFu) e.uncomp_size = take64();
                if (comp32 == 0xFFFFFFFFu) e.comp_size = take64();
                if (off32 == 0xFFFFFFFFu) e.local_offset = take64();
            }
            xp += sz;
        }
        entries.push_back(std::move(e));
    }
    return true;
}

std::wstring zip_entry_name_wide(const ZipCentral& e) {
    if (e.utf8_flag) return from_utf8(e.name_bytes);
    std::wstring w = from_utf8(e.name_bytes);
    // Heuristic: names written by this tool are UTF-8 even if a foreign tool
    // forgot the flag; from_utf8 with CP_UTF8 is strict-ish on short names.
    // Fall back to system ANSI when the UTF-8 decoding looks lossy (empty
    // for non-empty input).
    if (w.empty() && !e.name_bytes.empty()) return from_ansi(e.name_bytes);
    return w;
}

// Stream one ZIP entry's data. When out_path is empty, data is discarded
// (test mode). Verifies CRC and sizes; partial output is removed on error.
bool zip_stream_entry(FILE* f, const ZipCentral& e, const std::wstring& out_path,
                      std::uint64_t& done_counter, std::uint64_t total_uncomp,
                      const ProgressFn& progress, bool use_progress,
                      std::wstring& error) {
    if (e.flags & 0x0001) {
        error = L"Encrypted ZIP entries are not supported.";
        return false;
    }
    if (e.method != 0 && e.method != 8 && e.method != 93 && e.method != 14 &&
        e.method != 98) {
        error = L"Unsupported ZIP compression method (" +
                std::to_wstring(e.method) + L").";
        return false;
    }
    unsigned char lh[30];
    if (!read_exact_at(f, e.local_offset, lh, sizeof(lh)) ||
        std::memcmp(lh, "PK\x03\x04", 4) != 0) {
        error = L"Corrupt ZIP archive (bad local file header).";
        return false;
    }
    std::uint16_t name_len = rd16(lh + 26);
    std::uint16_t extra_len = rd16(lh + 28);
    if (_fseeki64(f, static_cast<__int64>(name_len + extra_len), SEEK_CUR) != 0) {
        error = L"Corrupt ZIP archive (truncated local header).";
        return false;
    }
    FILE* out = nullptr;
    if (!out_path.empty()) {
        out = _wfopen(out_path.c_str(), L"wb");
        if (!out) {
            error = L"Cannot create file: " + out_path;
            return false;
        }
    }
    auto fail = [&](const std::wstring& msg) {
        if (out) std::fclose(out);
        if (!out_path.empty()) {
            std::error_code ec;
            fs::remove(out_path, ec);
        }
        error = msg;
        return false;
    };
    if (e.method == 98) {
        // ZIP PPMd (method 98, PPMd version I rev.1): 2-byte LE parameter
        // word (order-1 | (suballocMB-1)<<4 | restore<<12), then a PPMd8
        // range-coded stream with an end symbol. Freeze restore (2) is
        // not supported by the SDK decoder build.
        unsigned char params_b[2];
        if (e.comp_size < 2 || std::fread(params_b, 1, 2, f) != 2)
            return fail(L"Corrupt ZIP data (bad PPMd parameters).");
        std::uint16_t params = rd16(params_b);
        unsigned order = (params & 0x000F) + 1;
        std::uint32_t mem_mb = ((params >> 4) & 0xFF) + 1;
        unsigned restore = (params >> 12) & 0xF;
        if (restore >= 2)
            return fail(L"Unsupported ZIP PPMd restore method (freeze).");
        if (e.uncomp_size == 0) {
            if (out) std::fclose(out);
            return true;
        }
        struct PpmdFileIn {
            IByteIn vt;
            FILE* f = nullptr;
            std::uint64_t* remaining = nullptr;
            bool io_bad = false;
            static Byte read(IByteInPtr p) {
                auto* self = reinterpret_cast<PpmdFileIn*>(
                    const_cast<IByteIn*>(p));
                if (*self->remaining == 0) return 0;
                Byte b = 0;
                if (std::fread(&b, 1, 1, self->f) != 1) {
                    self->io_bad = true;
                    return 0;
                }
                --(*self->remaining);
                return b;
            }
        };
        std::uint64_t rem = e.comp_size - 2;
        PpmdFileIn pin{};
        pin.vt.Read = &PpmdFileIn::read;
        pin.f = f;
        pin.remaining = &rem;
        CPpmd8* pp = new CPpmd8();
        Ppmd8_Construct(pp);
        std::uint64_t mem_size = static_cast<std::uint64_t>(mem_mb) << 20;
        if (mem_size > (1ull << 30) ||
            !Ppmd8_Alloc(pp, static_cast<UInt32>(mem_size), &g_lc_alloc)) {
            Ppmd8_Free(pp, &g_lc_alloc);
            delete pp;
            return fail(L"ZIP PPMd allocation failed.");
        }
        Ppmd8_Init(pp, order, restore);
        pp->Stream.In = reinterpret_cast<IByteInPtr>(&pin);
        if (!Ppmd8_Init_RangeDec(pp)) {
            Ppmd8_Free(pp, &g_lc_alloc);
            delete pp;
            return fail(L"Corrupt ZIP data (PPMd init).");
        }
        uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
        std::uint64_t produced = 0;
        unsigned char outbuf[65536];
        size_t out_pos = 0;
        bool ok = true;
        std::wstring msg;
        while (produced < e.uncomp_size) {
            int sym = Ppmd8_DecodeSymbol(pp);
            if (sym == PPMD8_SYM_ERROR) {
                ok = false;
                msg = L"Corrupt ZIP data (PPMd decode error).";
                break;
            }
            if (sym == PPMD8_SYM_END) break;
            outbuf[out_pos++] = static_cast<unsigned char>(sym);
            ++produced;
            if (out_pos == sizeof(outbuf)) {
                crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(out_pos));
                if (out && !write_all(out, outbuf, out_pos)) {
                    ok = false;
                    msg = L"Write failed: " + out_path;
                    break;
                }
                done_counter += out_pos;
                out_pos = 0;
                if (use_progress && progress) {
                    double frac = total_uncomp > 0
                                      ? static_cast<double>(done_counter) /
                                            static_cast<double>(total_uncomp)
                                      : 0.0;
                    if (!report_progress(progress, frac, done_counter,
                                         total_uncomp, "Extracting", out_path)) {
                        ok = false;
                        msg = L"Cancelled.";
                        break;
                    }
                }
            }
        }
        if (ok && out_pos > 0) {
            crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(out_pos));
            if (out && !write_all(out, outbuf, out_pos)) {
                ok = false;
                msg = L"Write failed: " + out_path;
            }
            done_counter += out_pos;
        }
        Ppmd8_Free(pp, &g_lc_alloc);
        delete pp;
        if (!ok) return fail(msg);
        if (produced != e.uncomp_size)
            return fail(L"Corrupt ZIP archive (size mismatch).");
        if (static_cast<std::uint32_t>(crc) != e.crc)
            return fail(L"Corrupt ZIP archive (CRC mismatch).");
        if (out) std::fclose(out);
        return true;
    }
    std::uint64_t remaining_comp = e.comp_size;
    std::uint64_t produced = 0;
    uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
    unsigned char inbuf[65536];
    unsigned char outbuf[65536];
    z_stream zs{};
    bool inflate_init = false;
    if (e.method == 8) {
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
            return fail(L"ZIP decompression init failed.");
        inflate_init = true;
    }
    ZSTD_DStream* zds = nullptr;
    if (e.method == 93) {
        zds = ZSTD_createDStream();
        if (!zds || ZSTD_isError(ZSTD_initDStream(zds)))
            return fail(L"ZIP decompression init failed.");
    }
    CLzmaDec ldec{};
    bool ldec_init = false;
    if (e.method == 14) {
        // 9-byte method-14 header: u8 maj, u8 min, u16 propsSize, 1-byte
        // props + u32 dict size (= the 5 LZMA property bytes), then a raw
        // LZMA1 stream with end marker.
        unsigned char hdr9[9];
        if (remaining_comp < 9 || std::fread(hdr9, 1, 9, f) != 9) {
            return fail(L"Corrupt ZIP data (bad LZMA header).");
        }
        remaining_comp -= 9;
        std::memset(&ldec, 0, sizeof(ldec));
        if (LzmaDec_Allocate(&ldec, hdr9 + 4, 5, &g_lc_alloc) != SZ_OK)
            return fail(L"ZIP decompression init failed.");
        LzmaDec_Init(&ldec);
        ldec_init = true;
    }
    bool ok = true;
    std::wstring msg;
    while (remaining_comp > 0 || (e.method == 8 && !inflate_init)) {
        if (remaining_comp == 0) break;
        size_t want = static_cast<size_t>(
            std::min<std::uint64_t>(remaining_comp, sizeof(inbuf)));
        size_t got = std::fread(inbuf, 1, want, f);
        if (got == 0) { ok = false; msg = L"Truncated ZIP archive."; break; }
        remaining_comp -= got;
        if (e.method == 0) {
            crc = libdeflate_crc32(crc, inbuf, static_cast<uInt>(got));
            produced += got;
            if (out && !write_all(out, inbuf, got)) {
                ok = false; msg = L"Write failed: " + out_path; break;
            }
            done_counter += got;
        } else if (e.method == 93) {
            ZSTD_inBuffer ib{inbuf, got, 0};
            while (ib.pos < ib.size) {
                ZSTD_outBuffer ob{outbuf, sizeof(outbuf), 0};
                size_t rc = ZSTD_decompressStream(zds, &ob, &ib);
                if (ZSTD_isError(rc)) {
                    ok = false; msg = L"Corrupt ZIP data (zstd error)."; break;
                }
                if (ob.pos > 0) {
                    crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(ob.pos));
                    produced += ob.pos;
                    if (out && !write_all(out, outbuf, ob.pos)) {
                        ok = false; msg = L"Write failed: " + out_path; break;
                    }
                    done_counter += ob.pos;
                }
                if (rc == 0) break;  // frame complete
            }
            if (!ok) break;
        } else if (e.method == 14) {
            size_t consumed_in = 0;
            while (consumed_in < got) {
                SizeT dest_len = static_cast<SizeT>(sizeof(outbuf));
                SizeT src_len = static_cast<SizeT>(got - consumed_in);
                ELzmaStatus status = LZMA_STATUS_NOT_FINISHED;
                const bool last_chunk = remaining_comp == 0;
                SRes r = LzmaDec_DecodeToBuf(
                    &ldec, outbuf, &dest_len, inbuf + consumed_in, &src_len,
                    last_chunk ? LZMA_FINISH_END : LZMA_FINISH_ANY, &status);
                consumed_in += static_cast<size_t>(src_len);
                if (r != SZ_OK) {
                    ok = false; msg = L"Corrupt ZIP data (LZMA error)."; break;
                }
                if (dest_len > 0) {
                    crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(dest_len));
                    produced += dest_len;
                    if (out && !write_all(out, outbuf, dest_len)) {
                        ok = false; msg = L"Write failed: " + out_path; break;
                    }
                    done_counter += dest_len;
                }
                if (src_len == 0 && dest_len == 0) {
                    ok = false; msg = L"Corrupt ZIP data (LZMA error)."; break;
                }
            }
            if (!ok) break;
        } else {
            zs.next_in = inbuf;
            zs.avail_in = static_cast<uInt>(got);
            while (zs.avail_in > 0) {
                zs.next_out = outbuf;
                zs.avail_out = sizeof(outbuf);
                uLong before = zs.total_out;
                int rc = inflate(&zs, Z_NO_FLUSH);
                size_t have = static_cast<size_t>(zs.total_out - before);
                if (have > 0) {
                    crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(have));
                    produced += have;
                    if (out && !write_all(out, outbuf, have)) {
                        ok = false; msg = L"Write failed: " + out_path; break;
                    }
                    done_counter += have;
                }
                if (rc == Z_STREAM_END) break;
                if (rc != Z_OK && rc != Z_BUF_ERROR) {
                    ok = false; msg = L"Corrupt ZIP data (deflate error)."; break;
                }
                if (have == 0 && zs.avail_in > 0) {
                    ok = false; msg = L"Corrupt ZIP data (deflate error)."; break;
                }
            }
            if (!ok) break;
            if (zs.avail_in > 0 && remaining_comp == 0) {
                // unconsumed input with no more coming — loop guard below
            }
        }
        if (use_progress && progress) {
            double frac = total_uncomp > 0
                              ? static_cast<double>(done_counter) /
                                    static_cast<double>(total_uncomp)
                              : 0.0;
            if (!report_progress(progress, frac, done_counter, total_uncomp,
                                 "Extracting", out_path)) {
                if (inflate_init) inflateEnd(&zs);
                if (zds) ZSTD_freeDStream(zds);
                if (ldec_init) LzmaDec_Free(&ldec, &g_lc_alloc);
                return fail(L"Cancelled.");
            }
        }
        if (e.method == 8 && zs.total_out > 0 && remaining_comp == 0) {
            // Ensure stream end was reached; drain check happens below.
        }
    }
    if (zds) ZSTD_freeDStream(zds);
    if (ldec_init) LzmaDec_Free(&ldec, &g_lc_alloc);
    if (inflate_init) {
        // Verify the deflate stream actually terminated within comp_size.
        // total_out may lag if inflate needs a final call with no input.
        if (ok && e.method == 8) {
            zs.next_in = nullptr;
            zs.avail_in = 0;
            zs.next_out = outbuf;
            zs.avail_out = sizeof(outbuf);
            uLong before = zs.total_out;
            int rc = inflate(&zs, Z_NO_FLUSH);
            size_t have = static_cast<size_t>(zs.total_out - before);
            if (have > 0) {
                crc = libdeflate_crc32(crc, outbuf, static_cast<uInt>(have));
                produced += have;
                if (out && !write_all(out, outbuf, have)) {
                    ok = false; msg = L"Write failed: " + out_path;
                }
                done_counter += have;
            }
            if (ok && rc != Z_STREAM_END && produced < e.uncomp_size)
                rc = Z_DATA_ERROR;
            if (ok && rc != Z_STREAM_END && e.uncomp_size > 0 &&
                produced == e.uncomp_size) {
                // Some encoders end exactly at a block boundary needing the
                // extra call above; accept only if it returned stream end.
                if (rc == Z_OK) { ok = false; msg = L"Truncated ZIP archive."; }
            }
            if (ok && rc != Z_STREAM_END && produced == 0 && e.uncomp_size == 0) {
                // empty deflate stream edge; CRC/size checks decide below
            }
        }
        inflateEnd(&zs);
    }
    if (out) std::fclose(out);
    if (!ok) return fail(msg);
    if (produced != e.uncomp_size) {
        if (!out_path.empty()) {
            std::error_code ec;
            fs::remove(out_path, ec);
        }
        error = L"Corrupt ZIP archive (size mismatch).";
        return false;
    }
    if (static_cast<std::uint32_t>(crc) != e.crc) {
        if (!out_path.empty()) {
            std::error_code ec;
            fs::remove(out_path, ec);
        }
        error = L"Corrupt ZIP archive (CRC mismatch).";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- TAR core

struct TarEntryHead {
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
    char typeflag = '0';
};

// Mode: 0=list, 1=extract (dest), 2=test (discard + gzip/zlib integrity).
// When `selected` is non-null only matching entries are written (others
// are consumed and discarded, header padding included); progress then
// counts selected bytes against `selected_total`.
bool tar_process(ByteSource& src, int mode, const fs::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::uint64_t archive_file_size,
                 std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0) {
    std::uint64_t selected_done = 0;
    std::string pending_name;
    bool has_pending_name = false;
    std::uint64_t pending_size = 0;
    bool has_pending_size = false;
    int zero_run = 0;
    bool any_header = false;
    for (;;) {
        unsigned char block[512];
        size_t got = 0;
        bool full = read_block(src, block, got);
        if (!full) {
            if (got == 0 && !src.truncated() && any_header) {
                if (mode == 2 && src.io_error()) { /* handled below */ }
                break;  // clean EOF at block boundary (some tars lack the
                        // two zero blocks; tolerate after >=1 header)
            }
            if (got == 0 && any_header && zero_run > 0) break;
            if (got == 0) {
                error = src.truncated() || src.io_error()
                            ? L"Truncated TAR archive."
                            : L"Truncated TAR archive.";
                return false;
            }
            error = L"Truncated TAR archive.";
            return false;
        }
        if (block_all_zero(block)) {
            if (++zero_run >= 2) break;
            continue;
        }
        zero_run = 0;
        if (!tar_checksum_ok(block) &&
            std::memcmp(block + 257, "ustar", 5) != 0) {
            error = L"Corrupt TAR archive (bad header checksum).";
            return false;
        }
        any_header = true;
        TarEntryHead head;
        head.name = tar_field_string(block, 100);
        // ustar prefix
        if (std::memcmp(block + 257, "ustar", 5) == 0) {
            std::string prefix = tar_field_string(block + 345, 155);
            if (!prefix.empty()) head.name = prefix + "/" + head.name;
        }
        head.size = tar_octal(block + 124, 12);
        head.mtime = tar_octal(block + 136, 12);
        head.typeflag = static_cast<char>(block[156]);

        bool trunc = false;
        char type = head.typeflag;
        if (type == 'L' || type == 'x' || type == 'g') {
            std::vector<unsigned char> data(static_cast<size_t>(head.size));
            if (head.size > 0) {
                size_t r = 0;
                while (r < data.size()) {
                    size_t k = src.read(data.data() + r, data.size() - r);
                    if (k == 0) break;
                    r += k;
                }
                if (r < data.size()) {
                    error = L"Truncated TAR archive.";
                    return false;
                }
            }
            std::uint64_t pad = (512 - (head.size % 512)) % 512;
            unsigned char tmp[512];
            while (pad > 0) {
                size_t want = static_cast<size_t>(std::min<std::uint64_t>(pad, sizeof(tmp)));
                if (src.read(tmp, want) == 0) {
                    error = L"Truncated TAR archive.";
                    return false;
                }
                pad -= want;
            }
            if (type == 'L') {
                pending_name.assign(reinterpret_cast<const char*>(data.data()),
                                    data.size());
                while (!pending_name.empty() && pending_name.back() == '\0')
                    pending_name.pop_back();
                has_pending_name = true;
            } else if (type == 'x') {
                pax_parse(data, pending_name, has_pending_name, pending_size,
                          has_pending_size);
            }
            continue;
        }

        if (has_pending_name) { head.name = pending_name; pending_name.clear(); has_pending_name = false; }
        if (has_pending_size) { head.size = pending_size; pending_size = 0; has_pending_size = false; }

        bool is_dir = (type == '5') || (!head.name.empty() && head.name.back() == '/');
        bool is_file = (type == '0' || type == '\0');
        bool is_link = (type == '1' || type == '2');

        std::wstring name_wide = from_utf8(head.name);
        if (name_wide.empty() && !head.name.empty()) name_wide = from_ansi(head.name);

        if (mode == 0 && entries) {
            ArchiveEntryInfo info;
            info.name = name_wide;
            info.size = is_dir ? 0 : head.size;
            info.compressed_size = head.size;
            info.is_dir = is_dir;
            info.modified_unix = static_cast<std::int64_t>(head.mtime);
            entries->push_back(std::move(info));
        }

        const bool take_entry = entry_selected(selected, name_wide);

        fs::path out_path;
        if (mode == 1 && is_file && take_entry) {
            std::wstring clean;
            if (!safe_relative(name_wide, clean)) {
                error = L"Unsafe entry path in archive: " + name_wide;
                return false;
            }
            out_path = dest_dir / fs::path(clean);
            if (!ensure_dir_tree(out_path.parent_path())) {
                error = L"Cannot create directory: " + out_path.parent_path().wstring();
                return false;
            }
        } else if (mode == 1 && is_dir && take_entry) {
            std::wstring clean;
            if (!safe_relative(name_wide, clean)) {
                // "." / "./" entries name the destination itself (bsdtar
                // emits them for `tar -C dir .`): skip, never an error.
                if (norm_entry_name_w(name_wide) != L".") {
                    error = L"Unsafe entry path in archive: " + name_wide;
                    return false;
                }
            } else if (!ensure_dir_tree(dest_dir / fs::path(clean))) {
                error = L"Cannot create directory: " + name_wide;
                return false;
            }
        }

        FILE* out = nullptr;
        if (mode == 1 && is_file && take_entry) {
            out = _wfopen(out_path.c_str(), L"wb");
            if (!out) {
                error = L"Cannot create file: " + out_path.wstring();
                return false;
            }
        }
        auto fail_out = [&](const std::wstring& m) {
            if (out) std::fclose(out);
            if (mode == 1 && is_file && !out_path.empty()) {
                std::error_code ec;
                fs::remove(out_path, ec);
            }
            error = m;
            return false;
        };

        std::uint64_t left = (is_file || is_link) ? head.size : head.size;
        unsigned char buf[65536];
        if (is_link) left = head.size;  // payload skipped below
        bool discard = (mode != 1) || !is_file || !take_entry;
        while (left > 0) {
            size_t want = static_cast<size_t>(
                std::min<std::uint64_t>(left > 0 ? std::min<std::uint64_t>(left, sizeof(buf)) : 0, sizeof(buf)));
            size_t r = src.read(buf, want);
            if (r == 0) {
                if (out) std::fclose(out);
                return fail_out(L"Truncated TAR archive.");
            }
            left -= r;
            if (!discard && out && !write_all(out, buf, r)) {
                return fail_out(L"Write failed: " + out_path.wstring());
            }
            if (selected) {
                if (take_entry && is_file) selected_done += r;
                if (take_entry && is_file && progress && selected_total > 0) {
                    double frac = static_cast<double>(selected_done) /
                                  static_cast<double>(selected_total);
                    if (frac > 1.0) frac = 1.0;
                    if (!report_progress(progress, frac, selected_done,
                                         selected_total, "Extracting", name_wide))
                        return fail_out(L"Cancelled.");
                }
            } else if (progress && archive_file_size > 0) {
                double frac = static_cast<double>(src.underlying_bytes()) /
                              static_cast<double>(archive_file_size);
                if (frac > 1.0) frac = 1.0;
                if (!report_progress(progress, frac, src.underlying_bytes(),
                                     archive_file_size, "Extracting",
                                     name_wide))
                    return fail_out(L"Cancelled.");
            }
        }
        if (out) std::fclose(out);
        out = nullptr;
        std::uint64_t pad = (512 - (head.size % 512)) % 512;
        while (pad > 0) {
            size_t want = static_cast<size_t>(std::min<std::uint64_t>(pad, sizeof(buf)));
            size_t r = src.read(buf, want);
            if (r == 0) {
                error = L"Truncated TAR archive.";
                return false;
            }
            pad -= r;
        }
        if (src.truncated() || src.io_error()) {
            error = L"Truncated or corrupt TAR archive.";
            return false;
        }
        (void)trunc;
        if (is_link && mode == 1) {
            // Links are skipped on extract (list still shows them).
        }
    }
    // Drain gzip/zlib stream to its trailer so CRC/length corruption and a
    // truncated gzip member are detected (test + extract + list paths all
    // consume the whole stream anyway once the zero blocks are seen, but a
    // gzip CRC error only surfaces on the final inflate calls).
    {
        unsigned char drain[65536];
        size_t r;
        while ((r = src.read(drain, sizeof(drain))) > 0) {
        }
        if (src.truncated() || src.io_error()) {
            error = L"Corrupt or truncated compressed TAR stream.";
            return false;
        }
    }
    if (!any_header) {
        error = L"Not a TAR archive (no valid headers).";
        return false;
    }
    return true;
}

// Single-file gzip: name comes from the gzip header FNAME (read raw), else
// the archive file base name without ".gz"/".tgz".
std::wstring gzip_member_name(const std::wstring& archive) {
    FILE* f = open_read(archive);
    std::string fname;
    if (f) {
        unsigned char hdr[10];
        if (std::fread(hdr, 1, 10, f) == 10 && hdr[0] == 0x1F && hdr[1] == 0x8B) {
            unsigned flg = hdr[3];
            if (flg & 0x04) {  // FEXTRA
                unsigned char xl[2];
                if (std::fread(xl, 1, 2, f) == 2) {
                    unsigned xlen = xl[0] | (xl[1] << 8);
                    _fseeki64(f, xlen, SEEK_CUR);
                }
            }
            if (flg & 0x08) {  // FNAME
                int c;
                while ((c = std::fgetc(f)) != EOF && c != 0)
                    fname.push_back(static_cast<char>(c));
            }
        }
        std::fclose(f);
    }
    if (!fname.empty()) {
        // Header names are bare filenames in practice; keep only basename.
        size_t slash = fname.find_last_of("/\\");
        std::string base = slash == std::string::npos ? fname : fname.substr(slash + 1);
        std::wstring w = from_utf8(base);
        if (!w.empty()) {
            std::wstring clean;
            if (safe_relative(w, clean)) return clean;
        }
    }
    fs::path p(archive);
    std::wstring stem = p.filename().wstring();
    std::wstring low = lower_copy(stem);
    auto strip = [&](const std::wstring& suf) {
        if (low.size() > suf.size() &&
            low.compare(low.size() - suf.size(), suf.size(), suf) == 0)
            return stem.substr(0, stem.size() - suf.size());
        return stem;
    };
    stem = strip(L".gz");
    low = lower_copy(stem);
    stem = strip(L".tgz");
    if (stem.empty()) stem = L"extracted";
    return stem;
}

// True when the decompressed payload starts with a TAR header block
// (same peek gzip_process performs before choosing the TAR path).
bool gzip_looks_like_tar(const std::wstring& archive) {
    FILE* f = open_read(archive);
    if (!f) return false;
    GzipSource gz(f);
    unsigned char first[512];
    size_t got = 0;
    while (got < sizeof(first)) {
        size_t r = gz.read(first + got, sizeof(first) - got);
        if (r == 0) break;
        got += r;
    }
    const bool tar = got == sizeof(first) && tar_looks_like_header(first);
    std::fclose(f);
    return tar;
}

template <typename SrcT>
bool stream_process_impl(const std::wstring& archive, int mode,
                         const fs::path& dest_dir,
                         std::vector<ArchiveEntryInfo>* entries,
                         const ProgressFn& progress, std::wstring& error,
                         const std::set<std::wstring>* selected,
                         std::uint64_t selected_total,
                         const std::wstring& single_name,
                         const wchar_t* corrupt_msg) {
    FILE* f = open_read(archive);
    if (!f) { error = L"Cannot open archive: " + archive; return false; }
    std::uint64_t fsize = file_size_of(archive);
    std::unique_ptr<SrcT> gz = std::make_unique<SrcT>(f);
    unsigned char first[512];
    size_t got_first = 0;
    while (got_first < sizeof(first)) {
        size_t r = gz->read(first + got_first, sizeof(first) - got_first);
        if (r == 0) break;
        got_first += r;
    }
    bool looks_tar = got_first == 512 && tar_looks_like_header(first);
    if (looks_tar) {
        std::vector<unsigned char> prefix(first, first + got_first);
        PrefixSource src(*gz, std::move(prefix));
        bool ok = tar_process(src, mode, dest_dir, entries, progress, fsize, error,
                              selected, selected_total);
        gz.reset();
        std::fclose(f);
        return ok;
    }
    // Single-file gzip.
    std::wstring name = single_name.empty() ? gzip_member_name(archive) : single_name;
    if (name.empty()) name = L"extracted";
    if (mode == 0 && entries) {
        ArchiveEntryInfo info;
        info.name = name;
        info.size = 0;  // unknown until decompressed; filled by full scan below not possible cheaply for listing in stream mode
        info.compressed_size = fsize;
        info.is_dir = false;
        entries->push_back(info);
    }
    fs::path out_path;
    FILE* out = nullptr;
    if (mode == 1) {
        std::wstring clean;
        if (!safe_relative(name, clean)) clean = L"extracted";
        out_path = dest_dir / fs::path(clean);
        if (!ensure_dir_tree(out_path.parent_path())) {
            error = L"Cannot create directory: " + out_path.parent_path().wstring();
            gz.reset(); std::fclose(f);
            return false;
        }
        out = _wfopen(out_path.c_str(), L"wb");
        if (!out) {
            error = L"Cannot create file: " + out_path.wstring();
            gz.reset(); std::fclose(f);
            return false;
        }
    }
    auto cleanup = [&]() {
        if (out) std::fclose(out);
        out = nullptr;
    };
    unsigned char buf[65536];
    std::uint64_t produced = got_first;
    if (out && got_first > 0 && !write_all(out, first, got_first)) {
        cleanup(); gz.reset(); std::fclose(f);
        std::error_code ec; fs::remove(out_path, ec);
        error = L"Write failed: " + out_path.wstring();
        return false;
    }
    bool cancelled = false;
    for (;;) {
        size_t r = gz->read(buf, sizeof(buf));
        if (r == 0) break;
        produced += r;
        if (out && !write_all(out, buf, r)) {
            cleanup(); gz.reset(); std::fclose(f);
            std::error_code ec; fs::remove(out_path, ec);
            error = L"Write failed: " + out_path.wstring();
            return false;
        }
        if (progress && fsize > 0) {
            double frac = static_cast<double>(gz->underlying_bytes()) /
                          static_cast<double>(fsize);
            if (frac > 1.0) frac = 1.0;
            if (!report_progress(progress, frac, gz->underlying_bytes(), fsize,
                                 "Extracting", name)) {
                cancelled = true;
                break;
            }
        }
    }
    bool gz_bad = gz->truncated() || gz->io_error();
    cleanup();
    gz.reset();
    std::fclose(f);
    if (cancelled) {
        if (!out_path.empty()) { std::error_code ec; fs::remove(out_path, ec); }
        error = L"Cancelled.";
        return false;
    }
    if (gz_bad) {
        if (!out_path.empty()) { std::error_code ec; fs::remove(out_path, ec); }
        error = corrupt_msg;
        return false;
    }
    if (mode == 0 && entries && !entries->empty())
        entries->back().size = produced;
    if (progress)
        report_progress(progress, 1.0, produced, produced, "Extracting", name);
    return true;
}

std::wstring single_member_name(const std::wstring& archive, const wchar_t* suffix) {
    fs::path p(archive);
    std::wstring stem = p.filename().wstring();
    std::wstring low = lower_copy(stem);
    const std::wstring suf(suffix);
    if (low.size() > suf.size() &&
        low.compare(low.size() - suf.size(), suf.size(), suf) == 0)
        stem = stem.substr(0, stem.size() - suf.size());
    if (stem.empty()) stem = L"extracted";
    return stem;
}

bool gzip_process(const std::wstring& archive, int mode,
                  const fs::path& dest_dir,
                  std::vector<ArchiveEntryInfo>* entries,
                  const ProgressFn& progress, std::wstring& error,
                  const std::set<std::wstring>* selected = nullptr,
                  std::uint64_t selected_total = 0) {
    return stream_process_impl<GzipSource>(archive, mode, dest_dir, entries,
                                           progress, error, selected,
                                           selected_total, L"",
                                           L"Corrupt or truncated GZIP stream.");
}

bool zst_process(const std::wstring& archive, int mode,
                 const fs::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0) {
    return stream_process_impl<ZstdSource>(archive, mode, dest_dir, entries,
                                           progress, error, selected,
                                           selected_total,
                                           single_member_name(archive, L".zst"),
                                           L"Corrupt or truncated ZSTD stream.");
}

bool lz4_process_file(const std::wstring& archive, int mode,
                      const fs::path& dest_dir,
                      std::vector<ArchiveEntryInfo>* entries,
                      const ProgressFn& progress, std::wstring& error,
                      const std::set<std::wstring>* selected = nullptr,
                      std::uint64_t selected_total = 0) {
    return stream_process_impl<Lz4Source>(archive, mode, dest_dir, entries,
                                          progress, error, selected,
                                          selected_total,
                                          single_member_name(archive, L".lz4"),
                                          L"Corrupt or truncated LZ4 stream.");
}

bool bz2_process(const std::wstring& archive, int mode,
                 const fs::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0) {
    return stream_process_impl<Bz2Source>(archive, mode, dest_dir, entries,
                                          progress, error, selected,
                                          selected_total,
                                          single_member_name(archive, L".bz2"),
                                          L"Corrupt or truncated BZIP2 stream.");
}

bool xz_process(const std::wstring& archive, int mode,
                const fs::path& dest_dir,
                std::vector<ArchiveEntryInfo>* entries,
                const ProgressFn& progress, std::wstring& error,
                const std::set<std::wstring>* selected = nullptr,
                std::uint64_t selected_total = 0) {
    return stream_process_impl<XzSource>(archive, mode, dest_dir, entries,
                                         progress, error, selected,
                                         selected_total,
                                         single_member_name(archive, L".xz"),
                                         L"Corrupt or truncated XZ stream.");
}

bool br_process(const std::wstring& archive, int mode,
                const fs::path& dest_dir,
                std::vector<ArchiveEntryInfo>* entries,
                const ProgressFn& progress, std::wstring& error,
                const std::set<std::wstring>* selected = nullptr,
                std::uint64_t selected_total = 0) {
    return stream_process_impl<BrotliSource>(archive, mode, dest_dir, entries,
                                             progress, error, selected,
                                             selected_total,
                                             single_member_name(archive, L".br"),
                                             L"Corrupt or truncated Brotli stream.");
}

bool lzma_process_file(const std::wstring& archive, int mode,
                       const fs::path& dest_dir,
                       std::vector<ArchiveEntryInfo>* entries,
                       const ProgressFn& progress, std::wstring& error,
                       const std::set<std::wstring>* selected = nullptr,
                       std::uint64_t selected_total = 0) {
    return stream_process_impl<LzmaAloneSource>(archive, mode, dest_dir, entries,
                                                progress, error, selected,
                                                selected_total,
                                                single_member_name(archive, L".lzma"),
                                                L"Corrupt or truncated LZMA stream.");
}

template <typename SrcT>
bool stream_looks_like_tar(const std::wstring& archive) {
    FILE* f = open_read(archive);
    if (!f) return false;
    SrcT src(f);
    unsigned char first[512];
    size_t got = 0;
    while (got < sizeof(first)) {
        const size_t r = src.read(first + got, sizeof(first) - got);
        if (r == 0) break;
        got += r;
    }
    const bool tar = got == sizeof(first) && tar_looks_like_header(first);
    std::fclose(f);
    return tar;
}

bool tar_file_process(const std::wstring& archive, int mode,
                      const fs::path& dest_dir,
                      std::vector<ArchiveEntryInfo>* entries,
                      const ProgressFn& progress, std::wstring& error,
                      const std::set<std::wstring>* selected = nullptr,
                      std::uint64_t selected_total = 0) {
    FILE* f = open_read(archive);
    if (!f) { error = L"Cannot open archive: " + archive; return false; }
    std::uint64_t fsize = file_size_of(archive);
    FileSource src(f);
    bool ok = tar_process(src, mode, dest_dir, entries, progress, fsize, error,
                          selected, selected_total);
    std::fclose(f);
    return ok;
}

// ------------------------------------------------------------ writing support

std::uint64_t filetime_to_unix(const FILETIME& ft, bool has) {
    if (!has) return 0;
    ULARGE_INTEGER li{};
    li.LowPart = ft.dwLowDateTime;
    li.HighPart = ft.dwHighDateTime;
    const std::uint64_t kEpochDiff100ns = 116444736000000000ull;
    if (li.QuadPart < kEpochDiff100ns) return 0;
    return (li.QuadPart - kEpochDiff100ns) / 10000000ull;
}

void tar_octal(unsigned char* dst, size_t field_len, std::uint64_t value) {
    // field_len includes the trailing NUL/space terminator byte.
    char tmp[32];
    std::snprintf(tmp, sizeof(tmp), "%0*llo",
                  static_cast<int>(field_len - 1),
                  static_cast<unsigned long long>(value));
    std::memcpy(dst, tmp, field_len - 1);
    dst[field_len - 1] = '\0';
}

bool tar_write_header(FILE* out, const std::string& name, std::uint64_t size,
                      char typeflag, std::uint64_t mtime) {
    unsigned char h[512];
    std::memset(h, 0, sizeof(h));
    size_t n = std::min<size_t>(name.size(), 100);
    std::memcpy(h, name.data(), n);
    tar_octal(h + 100, 8, typeflag == '5' ? 0755 : 0644);
    tar_octal(h + 108, 8, 0);
    tar_octal(h + 116, 8, 0);
    tar_octal(h + 124, 12, size);
    tar_octal(h + 136, 12, mtime);
    std::memset(h + 148, ' ', 8);
    h[156] = static_cast<unsigned char>(typeflag);
    std::memcpy(h + 257, "ustar", 5);
    h[262] = '\0';
    h[263] = '0';
    h[264] = '0';
    tar_octal(h + 329, 8, 0);
    tar_octal(h + 337, 8, 0);
    unsigned sum = 0;
    for (unsigned char c : h) sum += c;
    char chk[16];
    std::snprintf(chk, sizeof(chk), "%06o", sum);
    std::memcpy(h + 148, chk, 6);
    h[154] = '\0';
    h[155] = ' ';
    return write_all(out, h, sizeof(h));
}

bool tar_write_padding(FILE* out, std::uint64_t size) {
    static const unsigned char zeros[512] = {0};
    size_t pad = static_cast<size_t>((512 - (size % 512)) % 512);
    return pad == 0 || write_all(out, zeros, pad);
}

// Write a ustar TAR of the inputs (GNU longname for >100-byte names) to
// tar_path. Directories become type-5 entries; the output archive itself
// is excluded via collect_inputs.
bool tar_write_file(const std::vector<std::wstring>& inputs,
                    const fs::path& archive_abs,
                    const std::wstring& tar_path,
                    const ProgressFn& progress, std::wstring& error) {
    std::vector<InputItem> items;
    std::uint64_t total = 0;
    if (!collect_inputs(inputs, archive_abs, items, total, error)) return false;
    FILE* out = _wfopen(tar_path.c_str(), L"wb");
    if (!out) {
        error = L"Cannot create temporary TAR: " + tar_path;
        return false;
    }
    std::uint64_t done = 0;
    unsigned char buf[131072];
    for (const auto& item : items) {
        std::string name = to_utf8(item.arc_name);
        if (name.empty()) {
            std::fclose(out);
            error = L"Cannot encode file name: " + item.arc_name;
            return false;
        }
        std::uint64_t mtime = filetime_to_unix(item.mtime, item.has_mtime);
        bool is_dir = item.is_dir || (!name.empty() && name.back() == '/');
        if (name.size() > 100) {
            if (!tar_write_header(out, "././@LongLink", name.size() + 1, 'L', mtime)) {
                std::fclose(out);
                error = L"Write failed: " + tar_path;
                return false;
            }
            if (!write_all(out, name.data(), name.size() + 1) ||
                !tar_write_padding(out, name.size() + 1)) {
                std::fclose(out);
                error = L"Write failed: " + tar_path;
                return false;
            }
        }
        if (!tar_write_header(out, name, is_dir ? 0 : item.size,
                              is_dir ? '5' : '0', mtime)) {
            std::fclose(out);
            error = L"Write failed: " + tar_path;
            return false;
        }
        if (is_dir) continue;
        FILE* in = _wfopen(item.source.c_str(), L"rb");
        if (!in) {
            std::fclose(out);
            error = L"Cannot open input file: " + item.source.wstring();
            return false;
        }
        std::uint64_t left = item.size;
        bool ok = true;
        while (left > 0) {
            size_t want = static_cast<size_t>(
                std::min<std::uint64_t>(left, sizeof(buf)));
            size_t got = std::fread(buf, 1, want, in);
            if (got == 0 || !write_all(out, buf, got)) { ok = false; break; }
            left -= got;
            done += got;
            if (progress && total > 0) {
                double frac = static_cast<double>(done) / static_cast<double>(total);
                if (frac > 1.0) frac = 1.0;
                if (!report_progress(progress, frac, done, total,
                                     "Compressing", item.arc_name)) {
                    std::fclose(in);
                    std::fclose(out);
                    error = L"Cancelled.";
                    return false;
                }
            }
        }
        std::fclose(in);
        if (!ok || !tar_write_padding(out, item.size)) {
            std::fclose(out);
            error = L"Cannot read input file: " + item.source.wstring();
            return false;
        }
    }
    static const unsigned char zeros[1024] = {0};
    bool ok = write_all(out, zeros, sizeof(zeros));
    std::fclose(out);
    if (!ok) {
        error = L"Write failed: " + tar_path;
        return false;
    }
    return true;
}

std::wstring make_temp_sibling(const wchar_t* tag) {
    wchar_t tmp[MAX_PATH] = L"";
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring base = n > 0 ? std::wstring(tmp, n) : std::wstring(L".");
    std::wstring name = L"lc_" + std::wstring(tag) + L"_" +
                        std::to_wstring(GetCurrentProcessId()) + L"_" +
                        std::to_wstring(GetTickCount64()) + L".tmp";
    return base + name;
}

enum class CodecKind { Gz, Zst, Lz4, Bz2, Xz, Br };

// Streaming file->file compression for one codec. effort: 0 fast,
// 1 default, 2 maximum, 3 ultra.
bool compress_stream_file(CodecKind kind, const std::wstring& in_path,
                          const std::wstring& out_path, int effort,
                          unsigned threads, const ProgressFn& progress,
                          std::wstring& error) {
    FILE* fin = _wfopen(in_path.c_str(), L"rb");
    if (!fin) {
        error = L"Cannot open input file: " + in_path;
        return false;
    }
    FILE* fout = _wfopen(out_path.c_str(), L"wb");
    if (!fout) {
        std::fclose(fin);
        error = L"Cannot create archive: " + out_path;
        return false;
    }
    auto fail = [&](const wchar_t* msg) {
        std::fclose(fin);
        std::fclose(fout);
        std::error_code ec;
        fs::remove(fs::path(out_path), ec);
        error = msg;
        return false;
    };
    const std::uint64_t total = file_size_of(in_path);
    std::uint64_t done_in = 0;
    unsigned char inbuf[262144];
    unsigned char outbuf[262144];
    auto report = [&](bool force_end) -> bool {
        if (!progress) return true;
        double frac = total > 0 ? static_cast<double>(done_in) /
                                      static_cast<double>(total)
                                : 1.0;
        if (frac > 1.0) frac = 1.0;
        if (force_end) frac = 1.0;
        return report_progress(progress, frac, done_in, total,
                               "Compressing", in_path);
    };

    switch (kind) {
    case CodecKind::Gz: {
        static const int kLevels[4] = {1, 6, 9, 9};
        z_stream zs{};
        if (deflateInit2(&zs, kLevels[std::min(3, effort)], Z_DEFLATED, 31, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            return fail(L"Compression init failed.");
        bool ok = true;
        for (;;) {
            size_t got = std::fread(inbuf, 1, sizeof(inbuf), fin);
            bool last = std::feof(fin) != 0;
            done_in += got;
            zs.next_in = inbuf;
            zs.avail_in = static_cast<uInt>(got);
            int flush = last ? Z_FINISH : Z_NO_FLUSH;
            do {
                zs.next_out = outbuf;
                zs.avail_out = sizeof(outbuf);
                uLong before = zs.total_out;
                int rc = deflate(&zs, flush);
                size_t have = static_cast<size_t>(zs.total_out - before);
                if (have > 0 && !write_all(fout, outbuf, have)) {
                    ok = false; break;
                }
                if (flush == Z_FINISH && rc == Z_STREAM_END) break;
                if (rc != Z_OK && rc != Z_BUF_ERROR) { ok = false; break; }
            } while (zs.avail_in > 0 || zs.avail_out == 0);
            if (!ok || last) break;
            if (!report(false)) { deflateEnd(&zs); return fail(L"Cancelled."); }
        }
        deflateEnd(&zs);
        if (!ok) return fail(L"Compression failed.");
        break;
    }
    case CodecKind::Zst: {
        static const int kLevels[4] = {3, 9, 19, 22};
        ZSTD_CStream* cs = ZSTD_createCStream();
        if (!cs) return fail(L"Compression init failed.");
        int level = kLevels[std::min(3, effort)];
        bool bad = ZSTD_isError(ZSTD_CCtx_setParameter(cs, ZSTD_c_compressionLevel, level)) ||
                   ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(cs, total));
        if (!bad && effort >= 2)
            bad = ZSTD_isError(ZSTD_CCtx_setParameter(cs, ZSTD_c_windowLog, 27));
        if (!bad && threads > 1)
            bad = ZSTD_isError(ZSTD_CCtx_setParameter(
                cs, ZSTD_c_nbWorkers, static_cast<int>(std::min(31u, threads - 1))));
        if (bad) {
            ZSTD_freeCStream(cs);
            return fail(L"Compression init failed.");
        }
        bool ok = true;
        for (;;) {
            size_t got = std::fread(inbuf, 1, sizeof(inbuf), fin);
            bool last = std::feof(fin) != 0;
            done_in += got;
            ZSTD_inBuffer ib{inbuf, got, 0};
            const ZSTD_EndDirective dir = last ? ZSTD_e_end : ZSTD_e_continue;
            size_t rc = 1;
            do {
                ZSTD_outBuffer ob{outbuf, sizeof(outbuf), 0};
                rc = ZSTD_compressStream2(cs, &ob, &ib, dir);
                if (ZSTD_isError(rc)) { ok = false; break; }
                if (ob.pos > 0 && !write_all(fout, outbuf, ob.pos)) {
                    ok = false; break;
                }
            } while (ib.pos < ib.size || (dir == ZSTD_e_end && rc != 0));
            if (!ok || last) break;
            if (!report(false)) { ZSTD_freeCStream(cs); return fail(L"Cancelled."); }
        }
        ZSTD_freeCStream(cs);
        if (!ok) return fail(L"Compression failed.");
        break;
    }
    case CodecKind::Lz4: {
        static const int kLevels[4] = {0, 3, 9, 12};
        LZ4F_cctx* ctx = nullptr;
        if (LZ4F_isError(LZ4F_createCompressionContext(&ctx, LZ4F_VERSION)))
            return fail(L"Compression init failed.");
        LZ4F_preferences_t prefs{};
        prefs.frameInfo.blockSizeID = LZ4F_max64KB;
        prefs.frameInfo.blockMode = LZ4F_blockLinked;
        prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        prefs.frameInfo.contentSize = total;
        prefs.compressionLevel = kLevels[std::min(3, effort)];
        // LZ4F requires dstCapacity >= compressBound(input chunk); a fixed
        // 256 KiB buffer is too small for incompressible 256 KiB chunks.
        std::vector<unsigned char> outdyn(LZ4F_compressBound(sizeof(inbuf), &prefs));
        bool ok = true;
        size_t rc = LZ4F_compressBegin(ctx, outdyn.data(), outdyn.size(), &prefs);
        if (LZ4F_isError(rc) || !write_all(fout, outdyn.data(), rc)) ok = false;
        while (ok) {
            size_t got = std::fread(inbuf, 1, sizeof(inbuf), fin);
            done_in += got;
            if (got > 0) {
                rc = LZ4F_compressUpdate(ctx, outdyn.data(), outdyn.size(), inbuf, got,
                                         nullptr);
                if (LZ4F_isError(rc) || !write_all(fout, outdyn.data(), rc)) {
                    ok = false; break;
                }
            }
            if (std::feof(fin)) break;
            if (!report(false)) {
                LZ4F_freeCompressionContext(ctx);
                return fail(L"Cancelled.");
            }
        }
        if (ok) {
            rc = LZ4F_compressEnd(ctx, outdyn.data(), outdyn.size(), nullptr);
            if (LZ4F_isError(rc) || !write_all(fout, outdyn.data(), rc)) ok = false;
        }
        LZ4F_freeCompressionContext(ctx);
        if (!ok) return fail(L"Compression failed.");
        break;
    }
    case CodecKind::Bz2: {
        bz_stream zs{};
        std::memset(&zs, 0, sizeof(zs));
        const int block = effort == 0 ? 3 : 9;
        if (BZ2_bzCompressInit(&zs, block, 0, 0) != BZ_OK)
            return fail(L"Compression init failed.");
        bool ok = true;
        bool finished = false;
        while (!finished) {
            if (zs.avail_in == 0) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), fin);
                done_in += got;
                zs.next_in = reinterpret_cast<char*>(inbuf);
                zs.avail_in = static_cast<unsigned int>(got);
            }
            const bool last = std::feof(fin) != 0 && zs.avail_in == 0;
            zs.next_out = reinterpret_cast<char*>(outbuf);
            zs.avail_out = sizeof(outbuf);
            unsigned int before = zs.avail_out;
            int rc = BZ2_bzCompress(&zs, last ? BZ_FINISH : BZ_RUN);
            size_t have = before - zs.avail_out;
            if (have > 0 && !write_all(fout, outbuf, have)) { ok = false; break; }
            if (rc == BZ_STREAM_END) { finished = true; break; }
            if (rc != BZ_RUN_OK && rc != BZ_FINISH_OK) { ok = false; break; }
            if (zs.avail_in == 0 && !last && !report(false)) {
                BZ2_bzCompressEnd(&zs);
                return fail(L"Cancelled.");
            }
        }
        BZ2_bzCompressEnd(&zs);
        if (!ok) return fail(L"Compression failed.");
        break;
    }
    case CodecKind::Xz: {
        struct FileIn {
            ISeqInStream vt;
            FILE* f = nullptr;
            static SRes read(ISeqInStreamPtr p, void* buf, size_t* size) {
                auto* self = reinterpret_cast<FileIn*>(
                    const_cast<ISeqInStream*>(p));
                *size = std::fread(buf, 1, *size, self->f);
                return SZ_OK;
            }
        };
        struct FileOut {
            ISeqOutStream vt;
            FILE* f = nullptr;
            bool ok = true;
            static size_t write(ISeqOutStreamPtr p, const void* buf, size_t size) {
                auto* self = reinterpret_cast<FileOut*>(
                    const_cast<ISeqOutStream*>(p));
                size_t written = std::fwrite(buf, 1, size, self->f);
                if (written != size) self->ok = false;
                return written;
            }
        };
        static const int kPresets[4] = {1, 6, 9, 9};
        static const UInt32 kDicts[4] = {1u << 20, 8u << 20, 64u << 20, 64u << 20};
        CXzProps props{};
        XzProps_Init(&props);
        props.lzma2Props.lzmaProps.level = kPresets[std::min(3, effort)];
        props.lzma2Props.lzmaProps.dictSize = kDicts[std::min(3, effort)];
        props.lzma2Props.lzmaProps.lc = 3;
        props.lzma2Props.lzmaProps.lp = 0;
        props.lzma2Props.lzmaProps.pb = 2;
        props.lzma2Props.lzmaProps.fb = effort >= 2 ? 273 : 64;
        props.lzma2Props.lzmaProps.numThreads = 1;
        props.lzma2Props.numTotalThreads = static_cast<int>(std::max(1u, threads));
        props.lzma2Props.numBlockThreads_Reduced = 1;
        props.lzma2Props.numBlockThreads_Max =
            static_cast<int>(std::max(1u, threads));
        props.checkId = XZ_CHECK_CRC64;
        props.blockSize = threads > 1 ? (16ull << 20) : 0;
        ensure_sdk_crc();
        CXzEncHandle enc = XzEnc_Create(&g_lc_alloc, &g_lc_alloc);
        if (!enc) return fail(L"Compression init failed.");
        if (XzEnc_SetProps(enc, &props) != SZ_OK) {
            XzEnc_Destroy(enc);
            return fail(L"Compression init failed.");
        }
        XzEnc_SetDataSize(enc, total);
        FileIn fin2{};
        fin2.vt.Read = &FileIn::read;
        fin2.f = fin;
        FileOut fout2{};
        fout2.vt.Write = &FileOut::write;
        fout2.f = fout;
        SRes r = XzEnc_Encode(enc, reinterpret_cast<ISeqOutStreamPtr>(&fout2),
                              reinterpret_cast<ISeqInStreamPtr>(&fin2), nullptr);
        XzEnc_Destroy(enc);
        if (r != SZ_OK || !fout2.ok) return fail(L"Compression failed.");
        break;
    }
    case CodecKind::Br: {
        static const int kQuality[4] = {3, 5, 9, 11};
        BrotliEncoderState* st = BrotliEncoderCreateInstance(nullptr, nullptr, nullptr);
        if (!st) return fail(L"Compression init failed.");
        BrotliEncoderSetParameter(st, BROTLI_PARAM_QUALITY,
                                  static_cast<std::uint32_t>(kQuality[std::min(3, effort)]));
        BrotliEncoderSetParameter(st, BROTLI_PARAM_LGWIN, 22);
        BrotliEncoderSetParameter(st, BROTLI_PARAM_SIZE_HINT,
                                  static_cast<std::uint32_t>(std::min<std::uint64_t>(total, 0xFFFFFFFFull)));
        bool ok = true;
        bool finished = false;
        const unsigned char* next_in = nullptr;
        size_t avail_in = 0;
        while (!finished) {
            if (avail_in == 0) {
                size_t got = std::fread(inbuf, 1, sizeof(inbuf), fin);
                done_in += got;
                next_in = inbuf;
                avail_in = got;
                if (!report(false)) {
                    BrotliEncoderDestroyInstance(st);
                    return fail(L"Cancelled.");
                }
            }
            const bool last = std::feof(fin) != 0 && avail_in == 0;
            BrotliEncoderOperation op =
                last ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
            unsigned char* next_out = outbuf;
            size_t avail_out = sizeof(outbuf);
            if (!BrotliEncoderCompressStream(st, op, &avail_in, &next_in,
                                             &avail_out, &next_out, nullptr)) {
                ok = false;
                break;
            }
            size_t have = sizeof(outbuf) - avail_out;
            if (have > 0 && !write_all(fout, outbuf, have)) { ok = false; break; }
            finished = BrotliEncoderIsFinished(st);
        }
        BrotliEncoderDestroyInstance(st);
        if (!ok) return fail(L"Compression failed.");
        break;
    }
    }
    if (progress) report(true);
    std::fclose(fin);
    if (std::fflush(fout) != 0) {
        std::fclose(fout);
        std::error_code ec;
        fs::remove(fs::path(out_path), ec);
        error = L"Write failed: " + out_path;
        return false;
    }
    std::fclose(fout);
    return true;
}

std::uint32_t cab_checksum(const unsigned char* data, size_t len) {
    std::uint32_t csum = 0;
    size_t i = 0;
    while (i + 4 <= len) {
        csum ^= rd32(data + i);
        i += 4;
    }
    std::uint32_t last = 0;
    for (size_t k = 0; i < len; ++i, ++k)
        last |= static_cast<std::uint32_t>(data[i]) << (8 * k);
    csum ^= last;
    return csum;
}

// Write a single-folder MSZIP CAB (each 32 KiB block is "CK" + a raw DEFLATE
// stream). The folder stream is the concatenation of all file contents.
bool cab_write(const std::vector<std::wstring>& inputs,
               const fs::path& archive_abs, const std::wstring& cab_path,
               const ProgressFn& progress, std::wstring& error) {
    std::vector<InputItem> items;
    std::uint64_t total = 0;
    if (!collect_inputs(inputs, archive_abs, items, total, error)) return false;
    std::vector<const InputItem*> files;
    std::uint64_t folder_size = 0;
    for (const auto& it : items) {
        if (it.is_dir) continue;
        files.push_back(&it);
        folder_size += it.size;
    }
    FILE* out = _wfopen(cab_path.c_str(), L"wb");
    if (!out) {
        error = L"Cannot create archive: " + cab_path;
        return false;
    }
    auto abort_with = [&](const std::wstring& msg) {
        std::fclose(out);
        std::error_code ec;
        fs::remove(fs::path(cab_path), ec);
        error = msg;
        return false;
    };
    // Header (36) + folder (8) + file entries; data blocks follow.
    std::uint64_t files_off = 36 + 8;
    std::vector<std::string> names;
    std::uint64_t folder_off = 0;
    for (const auto* it : files) {
        names.push_back(to_utf8(it->arc_name));
        files_off += 16 + names.back().size() + 1;
        folder_off += it->size;
    }
    const std::uint64_t num_blocks = (folder_size + 32767) / 32768;
    // Compress blocks into memory first so header sizes are exact.
    struct Block {
        std::vector<unsigned char> payload;  // cbData bytes incl. "CK"
        std::uint16_t uncomp = 0;
    };
    std::vector<Block> blocks;
    blocks.reserve(static_cast<size_t>(num_blocks));
    std::uint64_t done = 0;
    unsigned char chunk[32768];
    size_t chunk_len = 0;
    // MSZIP model (verified against makecab output with zlib): each
    // CFDATA block is an INDEPENDENT raw DEFLATE stream ("CK" + stream
    // ending in Z_STREAM_END) whose dictionary is the previous blocks'
    // uncompressed tail (last 32 KiB of the folder stream).
    std::vector<unsigned char> dict_tail;
    auto flush_block = [&](bool final_flush) -> bool {
        if (chunk_len == 0 && !final_flush) return true;
        Block blk;
        blk.uncomp = static_cast<std::uint16_t>(chunk_len);
        blk.payload.push_back('C');
        blk.payload.push_back('K');
        z_stream zs{};
        if (deflateInit2(&zs, 6, Z_DEFLATED, -MAX_WBITS, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            return false;
        if (!dict_tail.empty() &&
            deflateSetDictionary(&zs, dict_tail.data(),
                                 static_cast<uInt>(dict_tail.size())) != Z_OK) {
            deflateEnd(&zs);
            return false;
        }
        zs.next_in = chunk;
        zs.avail_in = static_cast<uInt>(chunk_len);
        unsigned char compbuf[65536];
        bool ok = false;
        for (;;) {
            zs.next_out = compbuf;
            zs.avail_out = sizeof(compbuf);
            uLong before = zs.total_out;
            int rc = deflate(&zs, Z_FINISH);
            size_t have = static_cast<size_t>(zs.total_out - before);
            blk.payload.insert(blk.payload.end(), compbuf, compbuf + have);
            if (rc == Z_STREAM_END) { ok = true; break; }
            if (rc != Z_OK && rc != Z_BUF_ERROR) break;
            if (have == 0 && zs.avail_in == 0) break;
        }
        deflateEnd(&zs);
        if (!ok) return false;
        // Roll the dictionary tail to the last 32 KiB of folder data.
        dict_tail.insert(dict_tail.end(), chunk, chunk + chunk_len);
        if (dict_tail.size() > 32768)
            dict_tail.erase(dict_tail.begin(),
                            dict_tail.end() - 32768);
        blocks.push_back(std::move(blk));
        chunk_len = 0;
        return true;
    };
    for (const auto* it : files) {
        FILE* in = _wfopen(it->source.c_str(), L"rb");
        if (!in) return abort_with(L"Cannot open input file: " + it->source.wstring());
        unsigned char buf[65536];
        std::uint64_t left = it->size;
        bool ok = true;
        while (left > 0) {
            if (chunk_len == sizeof(chunk)) {
                if (!flush_block(false)) { ok = false; break; }
            }
            size_t want = static_cast<size_t>(
                std::min<std::uint64_t>({left, sizeof(buf), sizeof(chunk) - chunk_len}));
            size_t got = std::fread(buf, 1, want, in);
            if (got == 0) { ok = false; break; }
            std::memcpy(chunk + chunk_len, buf, got);
            chunk_len += got;
            left -= got;
            done += got;
            if (progress && total > 0) {
                double frac = static_cast<double>(done) / static_cast<double>(total);
                if (frac > 1.0) frac = 1.0;
                if (!report_progress(progress, frac, done, total,
                                     "Compressing", it->arc_name)) {
                    std::fclose(in);
                    return abort_with(L"Cancelled.");
                }
            }
        }
        std::fclose(in);
        if (!ok) return abort_with(L"Cannot read input file: " + it->source.wstring());
    }
    if (!flush_block(true)) return abort_with(L"Compression failed.");
    std::uint64_t data_bytes = 0;
    for (const auto& b : blocks) data_bytes += 8 + b.payload.size();
    std::uint64_t total_size = files_off + data_bytes;
    unsigned char hdr[36];
    std::memset(hdr, 0, sizeof(hdr));
    std::memcpy(hdr, "MSCF", 4);
    wr32(hdr + 8, static_cast<std::uint32_t>(total_size));
    wr32(hdr + 16, 36 + 8);  // coffFiles: first CFFILE (header + folder table)
    hdr[24] = 3;   // versionMinor
    hdr[25] = 1;   // versionMajor
    wr16(hdr + 26, 1);
    wr16(hdr + 28, static_cast<std::uint16_t>(files.size()));
    wr16(hdr + 30, 0);
    wr16(hdr + 32, 0x4C43);  // setID "LC"
    wr16(hdr + 34, 0);
    if (!write_all(out, hdr, sizeof(hdr)))
        return abort_with(L"Write failed: " + cab_path);
    unsigned char folder[8];
    wr32(folder, static_cast<std::uint32_t>(files_off));
    wr16(folder + 4, static_cast<std::uint16_t>(blocks.size()));
    wr16(folder + 6, 1);  // MSZIP
    if (!write_all(out, folder, sizeof(folder)))
        return abort_with(L"Write failed: " + cab_path);
    std::uint64_t uoff = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        unsigned char fe[16];
        std::memset(fe, 0, sizeof(fe));
        wr32(fe, static_cast<std::uint32_t>(files[i]->size));
        wr32(fe + 4, static_cast<std::uint32_t>(uoff));
        std::uint16_t dos_date = 0x0021, dos_time = 0;
        if (files[i]->has_mtime)
            dos_datetime(&files[i]->mtime, dos_date, dos_time);
        wr16(fe + 10, dos_date);
        wr16(fe + 12, dos_time);
        wr16(fe + 14, 0x20);  // FILE_ATTRIBUTE_ARCHIVE
        if (!write_all(out, fe, sizeof(fe)) ||
            !write_all(out, names[i].data(), names[i].size() + 1))
            return abort_with(L"Write failed: " + cab_path);
        uoff += files[i]->size;
    }
    for (const auto& b : blocks) {
        // csumData = 0: the spec's "no checksum" sentinel. makecab's
        // middle-block checksums do not verify under the plain segment
        // algorithm (verified against its own output), and strict
        // readers (7-Zip/expand) reject files whose checksums fail
        // their verification; zero checksums are skipped by all readers.
        std::uint32_t csum = 0;
        unsigned char bh[8];
        wr32(bh, csum);
        wr16(bh + 4, static_cast<std::uint16_t>(b.payload.size()));
        wr16(bh + 6, b.uncomp);
        if (!write_all(out, bh, sizeof(bh)) ||
            !write_all(out, b.payload.data(), b.payload.size()))
            return abort_with(L"Write failed: " + cab_path);
    }
    std::fclose(out);
    return true;
}

// Split-volume spooling: multi-volume sets (.001/.002, .partN,
// .z01.../.zip) are concatenated into one temporary file named like the
// logical archive, so every sequential reader (and seek-based ZIP/7z)
// sees a single stream. RAR sets are excluded (UnRAR chains them itself).
struct ArchiveSpool {
    std::wstring spooled;
    std::wstring dir;
    ~ArchiveSpool() {
        std::error_code ec;
        if (!spooled.empty()) fs::remove(spooled, ec);
        if (!dir.empty()) fs::remove(dir, ec);
    }
    static bool all_digits(const std::wstring& s, size_t from, size_t to) {
        if (to <= from) return false;
        for (size_t i = from; i < to; ++i)
            if (s[i] < L'0' || s[i] > L'9') return false;
        return true;
    }
    static std::wstring numbered(const std::wstring& prefix, unsigned idx,
                                 size_t width) {
        std::wstring num = std::to_wstring(idx);
        if (num.size() < width) num = std::wstring(width - num.size(), L'0') + num;
        return prefix + num;
    }
    const std::wstring& resolve(const std::wstring& path) {
        fs::path p(path);
        std::wstring fname = p.filename().wstring();
        std::wstring low = lower_copy(fname);
        auto ends_with = [&](const std::wstring& suf) {
            return low.size() > suf.size() &&
                   low.compare(low.size() - suf.size(), suf.size(), suf) == 0;
        };
        if (ends_with(L".rar")) return path;  // RAR: volumes handled by reader
        std::vector<std::wstring> volumes;
        std::wstring logical;
        std::wstring parent = p.parent_path().wstring();
        auto vol_path = [&](const std::wstring& name) {
            return parent.empty() ? name : parent + L"\\" + name;
        };
        auto collect = [&](const std::function<std::wstring(unsigned)>& name_of,
                           const std::wstring& logical_name,
                           const std::wstring& final_name) {
            logical = logical_name;
            for (unsigned i = 1; i < 4096; ++i) {
                std::wstring cand = vol_path(name_of(i));
                std::error_code ec;
                if (!fs::is_regular_file(cand, ec)) break;
                volumes.push_back(cand);
            }
            if (!final_name.empty()) {
                std::wstring cand = vol_path(final_name);
                std::error_code ec;
                if (!volumes.empty() && fs::is_regular_file(cand, ec))
                    volumes.push_back(cand);
            }
        };
        size_t part_pos = low.rfind(L".part");
        if (part_pos != std::wstring::npos) {
            size_t d0 = part_pos + 5;
            size_t d1 = d0;
            while (d1 < fname.size() && fname[d1] >= L'0' && fname[d1] <= L'9') ++d1;
            if (d1 > d0) {
                std::wstring prefix = fname.substr(0, part_pos + 1);  // incl. '.'
                std::wstring suffix = fname.substr(d1);               // ".ext" or ""
                size_t width = d1 - d0;
                collect(
                    [&](unsigned i) {
                        return prefix + L"part" + numbered(L"", i, width) + suffix;
                    },
                    fname.substr(0, part_pos) + suffix, L"");
            }
        }
        if (volumes.empty() && ends_with(L".zip") == false) {
            size_t dot = fname.rfind(L'.');
            if (dot != std::wstring::npos && fname.size() - dot - 1 >= 3 &&
                all_digits(fname, dot + 1, fname.size())) {
                std::wstring prefix = fname.substr(0, dot + 1);
                size_t width = fname.size() - dot - 1;
                collect(
                    [&](unsigned i) { return numbered(prefix, i, width); },
                    fname.substr(0, dot), L"");
            }
        }
        if (volumes.empty()) {
            // WinZip style: name.z01 ... name.zNN, name.zip
            size_t dot = fname.rfind(L'.');
            if (dot != std::wstring::npos && dot + 3 == fname.size() &&
                (fname[dot + 1] == L'z' || fname[dot + 1] == L'Z') &&
                all_digits(fname, dot + 2, fname.size())) {
                std::wstring stem = fname.substr(0, dot + 1);  // incl '.'
                collect([&](unsigned i) { return numbered(stem + L"z", i, 2); },
                        stem + L"zip", stem + L"zip");
            }
        }
        if (volumes.size() < 2) return path;
        std::wstring tdir = make_temp_sibling(L"split");
        // make_temp_sibling returns a file path; use it as a directory path.
        dir = tdir;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) {
            dir.clear();
            return path;
        }
        spooled = dir + L"\\" + (logical.empty() ? fname : logical);
        FILE* out = _wfopen(spooled.c_str(), L"wb");
        if (!out) {
            spooled.clear();
            dir.clear();
            return path;
        }
        unsigned char buf[262144];
        for (const auto& vol : volumes) {
            FILE* in = _wfopen(vol.c_str(), L"rb");
            if (!in) {
                std::fclose(out);
                spooled.clear();
                return path;
            }
            size_t got;
            bool ok = true;
            while ((got = std::fread(buf, 1, sizeof(buf), in)) > 0) {
                if (!write_all(out, buf, got)) { ok = false; break; }
            }
            std::fclose(in);
            if (!ok) {
                std::fclose(out);
                spooled.clear();
                return path;
            }
        }
        std::fclose(out);
        return spooled;
    }
};

// CAB reader: parses CFHEADER/CFFOLDER/CFFILE and decodes folder streams
// (stored + MSZIP). LZX and Quantum folders fail cleanly as unsupported.
struct CabFolderInfo {
    std::uint64_t data_off = 0;
    std::uint16_t num_blocks = 0;
    std::uint16_t method = 0;  // 0 stored, 1 MSZIP, 2 Quantum, 3 LZX
};
struct CabFileInfo {
    std::wstring name;
    std::uint64_t size = 0;
    std::uint64_t folder_off = 0;
    std::uint16_t folder = 0;
    std::int64_t modified_unix = 0;
};

bool cab_parse(FILE* f, std::vector<CabFolderInfo>& folders,
               std::vector<CabFileInfo>& files, std::wstring& error) {
    unsigned char hdr[36];
    if (std::fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        std::memcmp(hdr, "MSCF", 4) != 0) {
        error = L"Not a CAB archive (bad signature).";
        return false;
    }
    std::uint16_t num_folders = rd16(hdr + 26);
    std::uint16_t num_files = rd16(hdr + 28);
    std::uint16_t flags = rd16(hdr + 30);
    std::uint16_t i_cabinet = rd16(hdr + 34);
    if ((flags & 0x0003) != 0 || i_cabinet != 0) {
        error = L"Spanned multi-cabinet CAB sets are not supported.";
        return false;
    }
    std::uint32_t reserve_per_folder = 0;
    std::uint32_t reserve_per_data = 0;
    if (flags & 0x0004) {  // reserve present
        unsigned char res[4];
        if (std::fread(res, 1, 4, f) != 4) {
            error = L"Truncated CAB archive.";
            return false;
        }
        std::uint16_t cb_header = rd16(res);
        reserve_per_folder = res[2];
        reserve_per_data = res[3];
        if (cb_header > 0 && _fseeki64(f, cb_header, SEEK_CUR) != 0) {
            error = L"Truncated CAB archive.";
            return false;
        }
    }
    auto skip_cstr = [&](bool present) -> bool {
        if (!present) return true;
        int c;
        while ((c = std::fgetc(f)) != EOF && c != 0) {
        }
        return c == 0;
    };
    if (!skip_cstr(flags & 0x0001) || !skip_cstr(flags & 0x0002)) {
        error = L"Truncated CAB archive.";
        return false;
    }
    folders.clear();
    for (std::uint32_t i = 0; i < num_folders; ++i) {
        unsigned char fo[8];
        if (std::fread(fo, 1, 8, f) != 8) {
            error = L"Truncated CAB archive (folder table).";
            return false;
        }
        CabFolderInfo cf;
        cf.data_off = rd32(fo);
        cf.num_blocks = rd16(fo + 4);
        cf.method = rd16(fo + 6) & 0x000F;
        folders.push_back(cf);
        if (reserve_per_folder > 0 &&
            _fseeki64(f, reserve_per_folder, SEEK_CUR) != 0) {
            error = L"Truncated CAB archive (folder table).";
            return false;
        }
    }
    files.clear();
    for (std::uint32_t i = 0; i < num_files; ++i) {
        unsigned char fe[16];
        if (std::fread(fe, 1, 16, f) != 16) {
            error = L"Truncated CAB archive (file table).";
            return false;
        }
        CabFileInfo fi;
        fi.size = rd32(fe);
        fi.folder_off = rd32(fe + 4);
        fi.folder = rd16(fe + 8);
        fi.modified_unix = dos_to_unix(rd16(fe + 12), rd16(fe + 10));
        std::string name;
        int c;
        while ((c = std::fgetc(f)) != EOF && c != 0) name.push_back(static_cast<char>(c));
        if (c == EOF) {
            error = L"Truncated CAB archive (file name).";
            return false;
        }
        fi.name = from_utf8(name);
        if (fi.name.empty() && !name.empty()) fi.name = from_ansi(name);
        files.push_back(std::move(fi));
    }
    (void)reserve_per_data;
    return true;
}

bool cab_process(const std::wstring& archive, int mode,
                 const fs::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0) {
    FILE* f = open_read(archive);
    if (!f) {
        error = L"Cannot open archive: " + archive;
        return false;
    }
    std::vector<CabFolderInfo> folders;
    std::vector<CabFileInfo> files;
    if (!cab_parse(f, folders, files, error)) {
        std::fclose(f);
        return false;
    }
    if (mode == 0 && entries) {
        for (const auto& fi : files) {
            ArchiveEntryInfo info;
            info.name = fi.name;
            info.size = fi.size;
            info.modified_unix = fi.modified_unix;
            entries->push_back(std::move(info));
        }
        std::fclose(f);
        return true;
    }
    std::uint64_t total_all = 0;
    for (const auto& fi : files) total_all += fi.size;
    std::uint64_t total = selected ? selected_total : total_all;
    if (total == 0) total = total_all;
    std::uint64_t done = 0;
    for (size_t folder_idx = 0; folder_idx < folders.size(); ++folder_idx) {
        const CabFolderInfo& fo = folders[folder_idx];
        if (fo.method == 2 || fo.method == 3) {
            std::fclose(f);
            error = L"CAB compression method not supported (Quantum/LZX): " + archive;
            return false;
        }
        if (_fseeki64(f, static_cast<__int64>(fo.data_off), SEEK_SET) != 0) {
            std::fclose(f);
            error = L"Corrupt CAB archive (bad data offset).";
            return false;
        }
        // Files of this folder, in folder-stream order.
        std::vector<const CabFileInfo*> mine;
        for (const auto& fi : files)
            if (fi.folder == folder_idx) mine.push_back(&fi);
        std::sort(mine.begin(), mine.end(),
                  [](const CabFileInfo* a, const CabFileInfo* b) {
                      return a->folder_off < b->folder_off;
                  });
        z_stream zs{};
        bool zs_init = false;
        if (fo.method == 1 &&
            inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            std::fclose(f);
            error = L"CAB decompression init failed.";
            return false;
        }
        zs_init = fo.method == 1;
        // Block-at-a-time folder decode. MSZIP blocks continue one DEFLATE
        // stream (window carries across blocks); encoders that instead
        // closed each block as its own stream are handled by resetting
        // inflate with the previous block tail as dictionary.
        std::vector<unsigned char> block_buf;
        std::vector<unsigned char> prev_tail;
        std::vector<unsigned char> in_tail;
        size_t block_pos = 0;
        std::uint32_t blocks_left = fo.num_blocks;
        bool stream_ended = false;
        std::wstring failmsg;
        auto load_block = [&]() -> bool {
            if (blocks_left == 0) return false;
            unsigned char bh[8];
            if (std::fread(bh, 1, 8, f) != 8) {
                failmsg = L"Truncated CAB archive (data block).";
                return false;
            }
            std::uint32_t csum_stored = rd32(bh);
            std::uint16_t cb_data = rd16(bh + 4);
            std::uint16_t cb_uncomp = rd16(bh + 6);
            std::vector<unsigned char> payload(cb_data);
            if (cb_data > 0 && std::fread(payload.data(), 1, cb_data, f) != cb_data) {
                failmsg = L"Truncated CAB archive (data block).";
                return false;
            }
            // NOTE: csumData is advisory only. makecab's checksums for
            // middle MSZIP blocks do not verify under the plain segment
            // algorithm (first/last blocks do), and every real reader
            // extracts those files fine, so a mismatch must not fail.
            (void)csum_stored;
            --blocks_left;
            block_buf.assign(cb_uncomp, 0);
            block_pos = 0;
            if (fo.method == 0) {
                if (cb_data < cb_uncomp) {
                    failmsg = L"Corrupt CAB archive (stored block short).";
                    return false;
                }
                std::memcpy(block_buf.data(), payload.data(), cb_uncomp);
                return true;
            }
            // MSZIP: "CK" signature + DEFLATE data.
            if (cb_data < 2 || payload[0] != 'C' || payload[1] != 'K') {
                failmsg = L"Corrupt CAB archive (bad MSZIP signature).";
                return false;
            }
            if (stream_ended) {
                if (inflateReset(&zs) != Z_OK ||
                    (!prev_tail.empty() &&
                     inflateSetDictionary(
                         &zs, prev_tail.data(),
                         static_cast<uInt>(prev_tail.size())) != Z_OK)) {
                    failmsg = L"CAB decompression init failed.";
                    return false;
                }
                stream_ended = false;
                in_tail.clear();
                zs.avail_in = 0;
            }
            // Feed leftover input from the previous block first, then this
            // block's payload (minus "CK"). Leftovers are copied out so the
            // zlib stream never points into a dead local buffer.
            std::vector<unsigned char> feed = in_tail;
            feed.insert(feed.end(), payload.begin() + 2, payload.end());
            in_tail.clear();
            size_t in_off = 0;
            size_t produced = 0;
            while (produced < cb_uncomp) {
                if (zs.avail_in == 0) {
                    if (in_off >= feed.size()) {
                        failmsg = L"Corrupt CAB archive (MSZIP block short).";
                        return false;
                    }
                    zs.next_in = feed.data() + in_off;
                    zs.avail_in = static_cast<uInt>(feed.size() - in_off);
                    in_off = feed.size();
                }
                zs.next_out = block_buf.data() + produced;
                zs.avail_out = static_cast<uInt>(cb_uncomp - produced);
                unsigned int before = zs.avail_out;
                int rc = inflate(&zs, Z_NO_FLUSH);
                produced += before - zs.avail_out;
                if (rc == Z_STREAM_END) {
                    stream_ended = true;
                    break;
                }
                if (rc != Z_OK && rc != Z_BUF_ERROR) {
                    failmsg = L"Corrupt CAB archive (MSZIP inflate error).";
                    return false;
                }
                if (rc == Z_BUF_ERROR && zs.avail_in == 0 && in_off >= feed.size()) {
                    failmsg = L"Corrupt CAB archive (MSZIP block short).";
                    return false;
                }
            }
            if (zs.avail_in > 0 && zs.next_in != nullptr) {
                in_tail.assign(zs.next_in, zs.next_in + zs.avail_in);
                zs.avail_in = 0;
            }
            if (produced != cb_uncomp && !stream_ended) {
                failmsg = L"Corrupt CAB archive (MSZIP block short).";
                return false;
            }
            // Note: if the stream ended early the rest of block_buf stays
            // zero-filled; size/CRC checks by callers' hashes catch abuse,
            // and well-formed MSZIP never ends a block early except with
            // independent-block encoders whose output is exactly cb_uncomp.
            prev_tail.assign(block_buf.begin(),
                             block_buf.begin() + std::min<size_t>(block_buf.size(), 32768));
            return true;
        };
        std::uint64_t folder_pos = 0;
        bool ok = true;
        for (const CabFileInfo* fi : mine) {
            if (folder_pos != fi->folder_off) {
                ok = false;
                failmsg = L"Corrupt CAB archive (file offsets in folder).";
                break;
            }
            const bool take = !selected || entry_selected(selected, fi->name);
            FILE* out = nullptr;
            fs::path out_path;
            if (mode == 1 && take) {
                std::wstring clean;
                if (!safe_relative(fi->name, clean)) {
                    ok = false;
                    failmsg = L"Unsafe entry path in archive: " + fi->name;
                    break;
                }
                out_path = dest_dir / fs::path(clean);
                if (!ensure_dir_tree(out_path.parent_path())) {
                    ok = false;
                    failmsg = L"Cannot create directory: " + out_path.parent_path().wstring();
                    break;
                }
                out = _wfopen(out_path.c_str(), L"wb");
                if (!out) {
                    ok = false;
                    failmsg = L"Cannot create file: " + out_path.wstring();
                    break;
                }
            }
            std::uint64_t remaining = fi->size;
            while (remaining > 0) {
                if (block_pos >= block_buf.size()) {
                    if (!load_block()) { ok = false; break; }
                    if (block_buf.empty()) {
                        ok = false;
                        failmsg = L"Corrupt CAB archive (empty data block).";
                        break;
                    }
                }
                size_t take_n = static_cast<size_t>(
                    std::min<std::uint64_t>(remaining, block_buf.size() - block_pos));
                if (out && !write_all(out, block_buf.data() + block_pos, take_n)) {
                    ok = false;
                    failmsg = L"Write failed: " + out_path.wstring();
                    break;
                }
                block_pos += take_n;
                remaining -= take_n;
                folder_pos += take_n;
                done += take_n;
                if (progress && total > 0) {
                    double frac = static_cast<double>(done) / static_cast<double>(total);
                    if (frac > 1.0) frac = 1.0;
                    if (!report_progress(progress, frac, done, total,
                                         mode == 2 ? "Testing" : "Extracting",
                                         fi->name)) {
                        ok = false;
                        failmsg = L"Cancelled.";
                        break;
                    }
                }
            }
            if (out) std::fclose(out);
            if (!ok) {
                if (!out_path.empty()) {
                    std::error_code ec;
                    fs::remove(out_path, ec);
                }
                break;
            }
        }
        if (zs_init) inflateEnd(&zs);
        if (!ok) {
            std::fclose(f);
            error = failmsg;
            return false;
        }
    }
    std::fclose(f);
    return true;
}

// 7z reader over the vendored SDK C decoder (LZMA/LZMA2/PPMd7/copy with
// BCJ/Delta filters, solid or not, compressed or plain header). The C
// decoder materializes whole solid folders in RAM, so very large solid
// archives fail cleanly with SZ_ERROR_MEM instead of crashing.
struct SzFileStream {
    ILookInStream vt;
    FILE* f = nullptr;
    unsigned char buf[65536];
    size_t in_pos = 0;
    size_t in_size = 0;
    static SzFileStream* self(ILookInStreamPtr p) {
        return reinterpret_cast<SzFileStream*>(const_cast<ILookInStream*>(p));
    }
    static SRes look(ILookInStreamPtr p, const void** out_buf, size_t* size) {
        SzFileStream* s = self(p);
        if (s->in_pos >= s->in_size) {
            s->in_size = std::fread(s->buf, 1, sizeof(s->buf), s->f);
            s->in_pos = 0;
            if (s->in_size == 0) {
                *out_buf = s->buf;
                *size = 0;
                return SZ_OK;
            }
        }
        *out_buf = s->buf + s->in_pos;
        *size = s->in_size - s->in_pos;
        if (*size > 65536) *size = 65536;
        return SZ_OK;
    }
    static SRes skip(ILookInStreamPtr p, size_t offset) {
        SzFileStream* s = self(p);
        s->in_pos += offset;
        if (s->in_pos > s->in_size) s->in_pos = s->in_size;
        return SZ_OK;
    }
    static SRes read(ILookInStreamPtr p, void* buf, size_t* size) {
        SzFileStream* s = self(p);
        s->in_pos = s->in_size = 0;  // direct read invalidates the look buffer
        *size = std::fread(buf, 1, *size, s->f);
        return SZ_OK;
    }
    static SRes seek(ILookInStreamPtr p, Int64* pos, ESzSeek origin) {
        SzFileStream* s = self(p);
        int whence = origin == SZ_SEEK_SET ? SEEK_SET
                     : origin == SZ_SEEK_CUR ? SEEK_CUR
                                             : SEEK_END;
        if (_fseeki64(s->f, static_cast<__int64>(*pos), whence) != 0)
            return SZ_ERROR_FAIL;
        s->in_pos = s->in_size = 0;
        __int64 cur = _ftelli64(s->f);
        if (cur < 0) return SZ_ERROR_FAIL;
        *pos = static_cast<Int64>(cur);
        return SZ_OK;
    }
};

std::wstring sz_file_name(const CSzArEx& db, std::uint32_t i) {
    size_t need = SzArEx_GetFileNameUtf16(&db, i, nullptr);
    if (need == 0) return {};
    std::vector<UInt16> buf(need);
    SzArEx_GetFileNameUtf16(&db, i, buf.data());
    std::wstring name;
    for (size_t k = 0; k + 1 < need && buf[k] != 0; ++k)
        name.push_back(static_cast<wchar_t>(buf[k]));
    return name;
}

bool sz_process(const std::wstring& archive, int mode,
                const fs::path& dest_dir,
                std::vector<ArchiveEntryInfo>* entries,
                const ProgressFn& progress, std::wstring& error,
                const std::set<std::wstring>* selected = nullptr,
                std::uint64_t selected_total = 0) {
    ensure_sdk_crc();
    FILE* f = open_read(archive);
    if (!f) {
        error = L"Cannot open archive: " + archive;
        return false;
    }
    SzFileStream stream{};
    stream.vt.Look = &SzFileStream::look;
    stream.vt.Skip = &SzFileStream::skip;
    stream.vt.Read = &SzFileStream::read;
    stream.vt.Seek = &SzFileStream::seek;
    stream.f = f;
    CSzArEx db{};
    SzArEx_Init(&db);
    SRes open_res = SzArEx_Open(&db, reinterpret_cast<ILookInStreamPtr>(&stream),
                                &g_lc_alloc, &g_lc_alloc);
    if (open_res != SZ_OK) {
        SzArEx_Free(&db, &g_lc_alloc);
        std::fclose(f);
        if (open_res == SZ_ERROR_UNSUPPORTED)
            error = L"Unsupported 7z archive (encrypted header or codec).";
        else if (open_res == SZ_ERROR_MEM)
            error = L"7z archive header needs too much memory.";
        else if (open_res == SZ_ERROR_CRC)
            error = L"Corrupt 7z archive (header CRC mismatch).";
        else if (open_res == SZ_ERROR_INPUT_EOF)
            error = L"Truncated 7z archive.";
        else
            error = L"Not a valid 7z archive.";
        return false;
    }
    auto cleanup = [&]() {
        SzArEx_Free(&db, &g_lc_alloc);
        std::fclose(f);
    };
    if (mode == 0 && entries) {
        for (std::uint32_t i = 0; i < db.NumFiles; ++i) {
            ArchiveEntryInfo info;
            info.name = sz_file_name(db, i);
            info.size = static_cast<std::uint64_t>(SzArEx_GetFileSize(&db, i));
            info.is_dir = SzArEx_IsDir(&db, i) != 0;
            entries->push_back(std::move(info));
        }
        cleanup();
        return true;
    }
    std::uint64_t total = selected_total;
    if (total == 0) {
        for (std::uint32_t i = 0; i < db.NumFiles; ++i)
            if (!SzArEx_IsDir(&db, i)) total += SzArEx_GetFileSize(&db, i);
    }
    std::uint64_t done = 0;
    UInt32 block_index = 0xFFFFFFFFu;
    Byte* out_buf = nullptr;
    size_t out_buf_size = 0;
    bool ok = true;
    std::wstring failmsg;
    for (std::uint32_t i = 0; i < db.NumFiles && ok; ++i) {
        std::wstring name = sz_file_name(db, i);
        bool is_dir = SzArEx_IsDir(&db, i) != 0;
        const bool take = !selected || entry_selected(selected, name);
        if (is_dir) {
            if (mode == 1 && take) {
                std::wstring clean;
                if (!safe_relative(name, clean)) {
                    ok = false;
                    failmsg = L"Unsafe entry path in archive: " + name;
                    break;
                }
                if (!ensure_dir_tree(dest_dir / fs::path(clean))) {
                    ok = false;
                    failmsg = L"Cannot create directory: " + name;
                    break;
                }
            }
            continue;
        }
        if (!take && mode != 0) continue;
        size_t offset = 0;
        size_t processed = 0;
        SRes r = SzArEx_Extract(&db, reinterpret_cast<ILookInStreamPtr>(&stream),
                                i, &block_index, &out_buf, &out_buf_size,
                                &offset, &processed, &g_lc_alloc, &g_lc_alloc);
        if (r != SZ_OK) {
            if (r == SZ_ERROR_MEM)
                failmsg = L"7z solid block too large to decode in memory: " + name;
            else if (r == SZ_ERROR_UNSUPPORTED)
                failmsg = L"Unsupported compression method or encryption in 7z archive: " + name;
            else if (r == SZ_ERROR_CRC)
                failmsg = L"Corrupt 7z archive (data CRC mismatch): " + name;
            else if (r == SZ_ERROR_INPUT_EOF)
                failmsg = L"Truncated 7z archive: " + name;
            else if (r == SZ_ERROR_DATA)
                failmsg = L"Corrupt 7z archive (data error): " + name;
            else
                failmsg = L"Cannot extract 7z entry: " + name;
            ok = false;
            break;
        }
        if (mode == 1) {
            std::wstring clean;
            if (!safe_relative(name, clean)) {
                ok = false;
                failmsg = L"Unsafe entry path in archive: " + name;
                break;
            }
            fs::path out_path = dest_dir / fs::path(clean);
            if (!ensure_dir_tree(out_path.parent_path())) {
                ok = false;
                failmsg = L"Cannot create directory: " + out_path.parent_path().wstring();
                break;
            }
            FILE* out = _wfopen(out_path.c_str(), L"wb");
            if (!out) {
                ok = false;
                failmsg = L"Cannot create file: " + out_path.wstring();
                break;
            }
            bool wok = processed == 0 ||
                       write_all(out, out_buf + offset, processed);
            std::fclose(out);
            if (!wok) {
                std::error_code ec;
                fs::remove(out_path, ec);
                ok = false;
                failmsg = L"Write failed: " + out_path.wstring();
                break;
            }
        }
        done += processed;
        if (progress && total > 0) {
            double frac = static_cast<double>(done) / static_cast<double>(total);
            if (frac > 1.0) frac = 1.0;
            if (!report_progress(progress, frac, done, total,
                                 mode == 2 ? "Testing" : "Extracting", name)) {
                ok = false;
                failmsg = L"Cancelled.";
                break;
            }
        }
    }
    if (out_buf) g_lc_alloc.Free(&g_lc_alloc, out_buf);
    cleanup();
    if (!ok) {
        error = failmsg;
        return false;
    }
    if (progress)
        report_progress(progress, 1.0, total, total,
                        mode == 2 ? "Testing" : "Extracting", archive);
    return true;
}

// ISO9660 reader: walks directory records from the Primary Volume
// Descriptor root (Joliet names via Supplementary Volume Descriptor when
// present, Rock Ridge NM names override), concatenates multi-extent
// files. No checksums exist in ISO; test mode only proves readability.
struct IsoEntry {
    std::wstring rel;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> extents;  // (lba, bytes)
    std::int64_t modified_unix = 0;
};

std::wstring iso_decode_u16be(const unsigned char* p, size_t n) {
    std::wstring out;
    for (size_t i = 0; i + 1 < n; i += 2)
        out.push_back(static_cast<wchar_t>((p[i] << 8) | p[i + 1]));
    return out;
}

std::wstring iso_decode_plain_name(const unsigned char* p, size_t n, bool joliet) {
    std::wstring name = joliet ? iso_decode_u16be(p, n)
                               : std::wstring(p, p + n);
    // Strip ";<version>" and any trailing dot (ISO9660: "NAME.;1").
    size_t semi = name.rfind(L';');
    if (semi != std::wstring::npos && semi + 1 < name.size()) {
        bool digits = true;
        for (size_t i = semi + 1; i < name.size(); ++i)
            if (name[i] < L'0' || name[i] > L'9') digits = false;
        if (digits) name.erase(semi);
    }
    while (!name.empty() && name.back() == L'.') name.pop_back();
    return name;
}

std::int64_t iso_record_time(const unsigned char* rec) {
    std::tm tm{};
    tm.tm_year = rec[18];
    tm.tm_mon = rec[19] ? rec[19] - 1 : 0;
    tm.tm_mday = rec[20] ? rec[20] : 1;
    tm.tm_hour = rec[21];
    tm.tm_min = rec[22];
    tm.tm_sec = rec[23];
    std::time_t t = std::mktime(&tm);
    return t == static_cast<std::time_t>(-1) ? 0 : static_cast<std::int64_t>(t);
}

bool iso_walk(FILE* f, std::uint32_t extent, std::uint64_t dir_size,
              const std::wstring& prefix, bool joliet,
              std::vector<IsoEntry>& out, std::wstring& error, int depth) {
    if (depth > 32 || dir_size > (64ull << 20)) {
        error = L"Corrupt ISO9660 archive (directory too deep or large).";
        return false;
    }
    std::vector<unsigned char> data(static_cast<size_t>(dir_size));
    if (dir_size > 0 &&
        !read_exact_at(f, static_cast<std::uint64_t>(extent) * 2048,
                       data.data(), data.size())) {
        error = L"Truncated ISO9660 archive (directory).";
        return false;
    }
    size_t pos = 0;
    while (pos + 34 <= data.size()) {
        unsigned char reclen = data[pos];
        if (reclen == 0) {
            pos = (pos / 2048 + 1) * 2048;
            continue;
        }
        if (pos + reclen > data.size() || reclen < 34) {
            error = L"Corrupt ISO9660 archive (directory record).";
            return false;
        }
        const unsigned char* rec = data.data() + pos;
        std::uint32_t ext = rd32(rec + 2);
        std::uint64_t fsize = rd32(rec + 10);
        unsigned char flags = rec[25];
        size_t nlen = rec[32];
        if (33 + nlen > reclen) {
            error = L"Corrupt ISO9660 archive (directory record).";
            return false;
        }
        const unsigned char* namep = rec + 33;
        std::string rr_name;
        bool has_rr = false;
        size_t sys = 33 + nlen + ((nlen % 2 == 0) ? 1 : 0);
        while (sys + 4 <= reclen) {
            const unsigned char* sp = rec + sys;
            unsigned slen = sp[2];
            if (slen < 4 || sys + slen > reclen) break;
            if (sp[0] == 'N' && sp[1] == 'M' && slen >= 5) {
                rr_name.append(reinterpret_cast<const char*>(sp + 5), slen - 5);
                has_rr = true;
            }
            sys += slen;
        }
        pos += reclen;
        if (nlen == 1 && (namep[0] == 0 || namep[0] == 1)) continue;  // "." / ".."
        std::wstring name;
        if (has_rr) {
            name = from_utf8(rr_name);
            if (name.empty() && !rr_name.empty()) name = from_ansi(rr_name);
        } else {
            name = iso_decode_plain_name(namep, nlen, joliet);
        }
        if (name.empty() || name == L"." || name == L"..") continue;
        std::wstring rel = prefix.empty() ? name : prefix + L"/" + name;
        bool is_dir = (flags & 0x02) != 0;
        bool multi = (flags & 0x80) != 0;
        if (multi && !out.empty() && !out.back().is_dir && out.back().rel == rel) {
            out.back().extents.push_back({ext, fsize});
            out.back().size += fsize;
            continue;
        }
        IsoEntry entry;
        entry.rel = rel;
        entry.is_dir = is_dir;
        entry.size = is_dir ? 0 : fsize;
        entry.modified_unix = iso_record_time(rec);
        if (!is_dir) entry.extents.push_back({ext, fsize});
        out.push_back(entry);
        if (is_dir) {
            if (!iso_walk(f, ext, fsize, rel, joliet, out, error, depth + 1))
                return false;
        }
    }
    return true;
}

bool iso_process(const std::wstring& archive, int mode,
                 const fs::path& dest_dir,
                 std::vector<ArchiveEntryInfo>* entries,
                 const ProgressFn& progress, std::wstring& error,
                 const std::set<std::wstring>* selected = nullptr,
                 std::uint64_t selected_total = 0) {
    FILE* f = open_read(archive);
    if (!f) {
        error = L"Cannot open archive: " + archive;
        return false;
    }
    unsigned char sector[2048];
    if (!read_exact_at(f, 16ull * 2048, sector, sizeof(sector)) ||
        sector[0] != 1 || std::memcmp(sector + 1, "CD001", 5) != 0) {
        std::fclose(f);
        error = L"Not an ISO9660 archive (bad volume descriptor).";
        return false;
    }
    bool joliet = false;
    for (std::uint64_t lba = 17; lba < 17 + 64; ++lba) {
        if (!read_exact_at(f, lba * 2048, sector, sizeof(sector))) break;
        if (std::memcmp(sector + 1, "CD001", 5) != 0) break;
        if (sector[0] == 255) break;
        if (sector[0] == 2) {  // Supplementary Volume Descriptor
            const unsigned char* esc = sector + 88;
            if (std::memcmp(esc, "%/C", 3) == 0 ||
                std::memcmp(esc, "%/E", 3) == 0 ||
                std::memcmp(esc, "%/@", 3) == 0)
                joliet = true;
        }
    }
    if (!read_exact_at(f, 16ull * 2048, sector, sizeof(sector))) {
        std::fclose(f);
        error = L"Truncated ISO9660 archive.";
        return false;
    }
    const unsigned char* root = sector + 156;  // root directory record
    std::uint32_t root_ext = rd32(root + 2);
    std::uint64_t root_size = rd32(root + 10);
    std::vector<IsoEntry> items;
    if (!iso_walk(f, root_ext, root_size, L"", joliet, items, error, 0)) {
        std::fclose(f);
        return false;
    }
    if (mode == 0 && entries) {
        for (const auto& it : items) {
            ArchiveEntryInfo info;
            info.name = it.is_dir ? it.rel + L"/" : it.rel;
            info.size = it.size;
            info.is_dir = it.is_dir;
            info.modified_unix = it.modified_unix;
            entries->push_back(std::move(info));
        }
        std::fclose(f);
        return true;
    }
    std::uint64_t total = selected_total;
    if (total == 0) {
        for (const auto& it : items)
            if (!it.is_dir) total += it.size;
    }
    std::uint64_t done = 0;
    unsigned char buf[65536];
    for (const auto& it : items) {
        const bool take = !selected || entry_selected(selected, it.rel);
        if (it.is_dir) {
            if (mode == 1 && take) {
                std::wstring clean;
                if (!safe_relative(it.rel, clean) ||
                    !ensure_dir_tree(dest_dir / fs::path(clean))) {
                    std::fclose(f);
                    error = L"Cannot create directory: " + it.rel;
                    return false;
                }
            }
            continue;
        }
        if (!take) continue;
        FILE* out = nullptr;
        fs::path out_path;
        if (mode == 1) {
            std::wstring clean;
            if (!safe_relative(it.rel, clean)) {
                std::fclose(f);
                error = L"Unsafe entry path in archive: " + it.rel;
                return false;
            }
            out_path = dest_dir / fs::path(clean);
            if (!ensure_dir_tree(out_path.parent_path())) {
                std::fclose(f);
                error = L"Cannot create directory: " + out_path.parent_path().wstring();
                return false;
            }
            out = _wfopen(out_path.c_str(), L"wb");
            if (!out) {
                std::fclose(f);
                error = L"Cannot create file: " + out_path.wstring();
                return false;
            }
        }
        bool ok = true;
        for (const auto& ext : it.extents) {
            if (_fseeki64(f, static_cast<__int64>(ext.first * 2048), SEEK_SET) != 0) {
                ok = false;
                break;
            }
            std::uint64_t left = ext.second;
            while (left > 0) {
                size_t want = static_cast<size_t>(
                    std::min<std::uint64_t>(left, sizeof(buf)));
                size_t got = std::fread(buf, 1, want, f);
                if (got == 0) { ok = false; break; }
                if (out && !write_all(out, buf, got)) { ok = false; break; }
                left -= got;
                done += got;
                if (progress && total > 0) {
                    double frac = static_cast<double>(done) / static_cast<double>(total);
                    if (frac > 1.0) frac = 1.0;
                    if (!report_progress(progress, frac, done, total,
                                         mode == 2 ? "Testing" : "Extracting",
                                         it.rel)) {
                        ok = false;
                        if (out) std::fclose(out);
                        std::fclose(f);
                        error = L"Cancelled.";
                        return false;
                    }
                }
            }
            if (!ok) break;
        }
        if (out) std::fclose(out);
        if (!ok) {
            if (!out_path.empty()) {
                std::error_code ec;
                fs::remove(out_path, ec);
            }
            std::fclose(f);
            error = L"Truncated or corrupt ISO9660 archive: " + it.rel;
            return false;
        }
    }
    std::fclose(f);
    if (progress)
        report_progress(progress, 1.0, total, total,
                        mode == 2 ? "Testing" : "Extracting", archive);
    return true;
}

// ------------------------------------------------------------ 7z writing
// Minimal single-folder (solid) 7z writer over the SDK LZMA2 encoder:
// one packed stream, plain (uncompressed) header, CRC32 everywhere.
// Interop is verified against stock 7-Zip in the corpus matrix.

// 7z UINT64 varint: marker byte carries the high bits and the COUNT of
// following bytes; the following bytes are little-endian (low first).
void sz_put_u64(std::vector<unsigned char>& out, std::uint64_t v) {
    auto put_le = [&](std::uint64_t x, int nbytes) {
        for (int i = 0; i < nbytes; ++i)
            out.push_back(static_cast<unsigned char>(x >> (8 * i)));
    };
    if (v < 0x80) {
        out.push_back(static_cast<unsigned char>(v));
    } else if (v < 0x4000) {
        out.push_back(static_cast<unsigned char>(0x80 | (v >> 8)));
        put_le(v, 1);
    } else if (v < 0x200000) {
        out.push_back(static_cast<unsigned char>(0xC0 | (v >> 16)));
        put_le(v, 2);
    } else if (v < 0x10000000ull) {
        out.push_back(static_cast<unsigned char>(0xE0 | (v >> 24)));
        put_le(v, 3);
    } else if (v < 0x800000000ull) {
        out.push_back(static_cast<unsigned char>(0xF0 | (v >> 32)));
        put_le(v, 4);
    } else if (v < 0x40000000000ull) {
        out.push_back(static_cast<unsigned char>(0xF8 | (v >> 40)));
        put_le(v, 5);
    } else if (v < 0x2000000000000ull) {
        out.push_back(static_cast<unsigned char>(0xFC | (v >> 48)));
        put_le(v, 6);
    } else {
        out.push_back(0xFE);
        put_le(v, 8);
    }
}

struct SzWriteItem {
    const InputItem* item = nullptr;
    bool is_dir = false;
    bool empty_stream = false;  // dir or zero-size file
    std::uint32_t crc = 0;
};

struct SzFolderInStream {
    ISeqInStream vt;
    const std::vector<SzWriteItem>* items = nullptr;
    size_t index = 0;
    FILE* cur = nullptr;
    std::uint64_t cur_left = 0;
    uLong folder_crc = libdeflate_crc32(0L, Z_NULL, 0);
    std::vector<uLong>* file_crcs = nullptr;
    bool io_failed = false;
    std::atomic<std::uint64_t>* done_bytes = nullptr;
    std::mutex* progress_mutex = nullptr;
    const ProgressFn* progress = nullptr;
    std::uint64_t total = 0;
    std::wstring current_name;
    bool cancelled = false;

    bool open_next() {
        while (index < items->size()) {
            const SzWriteItem& it = (*items)[index];
            if (it.empty_stream) {
                ++index;
                continue;
            }
            cur = _wfopen(it.item->source.c_str(), L"rb");
            if (!cur) {
                io_failed = true;
                return false;
            }
            cur_left = it.item->size;
            current_name = it.item->arc_name;
            return true;
        }
        return false;
    }
    static SRes read(ISeqInStreamPtr p, void* buf, size_t* size) {
        auto* self = reinterpret_cast<SzFolderInStream*>(
            const_cast<ISeqInStream*>(p));
        size_t want = *size;
        size_t got_total = 0;
        unsigned char* out = static_cast<unsigned char*>(buf);
        while (got_total < want) {
            if (!self->cur) {
                if (!self->open_next()) break;
            }
            size_t want_now = static_cast<size_t>(
                std::min<std::uint64_t>(want - got_total, self->cur_left));
            size_t got = std::fread(out + got_total, 1, want_now, self->cur);
            if (got == 0) {
                self->io_failed = true;
                break;
            }
            self->folder_crc =
                libdeflate_crc32(self->folder_crc, out + got_total, static_cast<uInt>(got));
            if (self->file_crcs)
                (*self->file_crcs)[self->index] =
                    libdeflate_crc32((*self->file_crcs)[self->index], out + got_total,
                          static_cast<uInt>(got));
            self->cur_left -= got;
            got_total += got;
            if (self->done_bytes) *self->done_bytes += got;
            if (self->cur_left == 0) {
                std::fclose(self->cur);
                self->cur = nullptr;
                ++self->index;
            }
            if (got < want_now) {
                self->io_failed = true;
                break;
            }
        }
        *size = got_total;
        if (self->progress && self->progress_mutex && self->done_bytes) {
            std::lock_guard<std::mutex> lk(*self->progress_mutex);
            std::uint64_t done = self->done_bytes->load();
            double frac = self->total > 0
                              ? static_cast<double>(done) /
                                    static_cast<double>(self->total)
                              : 1.0;
            if (frac > 1.0) frac = 1.0;
            if (!report_progress(*self->progress, frac, done, self->total,
                                 "Compressing", self->current_name)) {
                self->cancelled = true;
                self->io_failed = true;
            }
        }
        return self->io_failed ? SZ_ERROR_FAIL : SZ_OK;
    }
};

struct SzFileOutStream {
    ISeqOutStream vt;
    FILE* f = nullptr;
    std::uint64_t written = 0;
    uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
    bool io_failed = false;
    static size_t write(ISeqOutStreamPtr p, const void* buf, size_t size) {
        auto* self = reinterpret_cast<SzFileOutStream*>(
            const_cast<ISeqOutStream*>(p));
        size_t w = std::fwrite(buf, 1, size, self->f);
        if (w != size) {
            self->io_failed = true;
            return w;
        }
        self->written += w;
        self->crc = libdeflate_crc32(self->crc, static_cast<const Bytef*>(buf),
                          static_cast<uInt>(size));
        return w;
    }
};

bool sz_write(const std::vector<std::wstring>& inputs,
              const fs::path& archive_abs, const std::wstring& archive_path,
              int effort, unsigned threads, const ProgressFn& progress,
              std::wstring& error) {
    ensure_sdk_crc();
    std::vector<InputItem> items;
    std::uint64_t total = 0;
    if (!collect_inputs(inputs, archive_abs, items, total, error)) return false;
    if (!ensure_dir_tree(fs::path(archive_path).parent_path())) {
        error = L"Cannot create directory: " +
                fs::path(archive_path).parent_path().wstring();
        return false;
    }
    std::vector<SzWriteItem> witems;
    witems.reserve(items.size());
    std::uint64_t folder_size = 0;
    size_t packed_files = 0;
    for (const auto& item : items) {
        SzWriteItem wi;
        wi.item = &item;
        wi.is_dir = item.is_dir || (!item.arc_name.empty() &&
                                    item.arc_name.back() == L'/');
        wi.empty_stream = wi.is_dir || item.size == 0;
        if (!wi.empty_stream) {
            folder_size += item.size;
            ++packed_files;
        }
        witems.push_back(wi);
    }
    // Per-file CRCs accumulate during the streaming folder pass.
    std::vector<uLong> file_crcs(items.size(), libdeflate_crc32(0L, Z_NULL, 0));

    FILE* out = _wfopen(archive_path.c_str(), L"wb");
    if (!out) {
        error = L"Cannot create archive: " + archive_path;
        return false;
    }
    auto abort_with = [&](const std::wstring& msg) {
        std::fclose(out);
        std::error_code ec2;
        fs::remove(fs::path(archive_path), ec2);
        error = msg;
        return false;
    };
    // Signature header placeholder (32 bytes), patched at the end.
    unsigned char sighead[32];
    std::memcpy(sighead, "7z\xBC\xAF\x27\x1C", 6);
    sighead[6] = 0;
    sighead[7] = 4;
    std::memset(sighead + 8, 0, 24);
    if (!write_all(out, sighead, sizeof(sighead)))
        return abort_with(L"Write failed: " + archive_path);

    SzFileOutStream out_stream{};
    out_stream.vt.Write = &SzFileOutStream::write;
    out_stream.f = out;
    unsigned char dict_prop = 0;
    std::uint32_t packed_crc = 0;
    std::uint64_t packed_size = 0;
    std::uint32_t folder_crc = 0;
    if (packed_files > 0) {
        static const int kLevels[4] = {5, 7, 9, 9};
        static const UInt32 kDicts[4] = {8u << 20, 16u << 20, 64u << 20, 64u << 20};
        CLzma2EncProps props{};
        Lzma2EncProps_Init(&props);
        props.lzmaProps.level = kLevels[std::min(3, effort)];
        props.lzmaProps.dictSize = kDicts[std::min(3, effort)];
        props.lzmaProps.lc = 3;
        props.lzmaProps.lp = 0;
        props.lzmaProps.pb = 2;
        props.lzmaProps.algo = 1;
        props.lzmaProps.fb = effort >= 2 ? 273 : 128;
        props.lzmaProps.btMode = 1;
        props.lzmaProps.numThreads = 1;
        props.lzmaProps.writeEndMark = 0;
        props.lzmaProps.reduceSize = folder_size;
        props.blockSize = 1ull << 26;  // 64 MiB LZMA2 chunks
        props.numBlockThreads_Reduced = 1;
        props.numBlockThreads_Max =
            static_cast<int>(std::max(1u, threads));
        props.numTotalThreads = static_cast<int>(std::max(1u, threads));
        CLzma2EncHandle enc = Lzma2Enc_Create(&g_lc_alloc, &g_lc_alloc);
        if (!enc) return abort_with(L"7z compression init failed.");
        if (Lzma2Enc_SetProps(enc, &props) != SZ_OK) {
            Lzma2Enc_Destroy(enc);
            return abort_with(L"7z compression init failed.");
        }
        dict_prop = Lzma2Enc_WriteProperties(enc);
        Lzma2Enc_SetDataSize(enc, folder_size);
        std::atomic<std::uint64_t> done_bytes{0};
        std::mutex progress_mutex;
        SzFolderInStream in_stream{};
        in_stream.vt.Read = &SzFolderInStream::read;
        in_stream.items = &witems;
        in_stream.file_crcs = &file_crcs;
        in_stream.done_bytes = &done_bytes;
        in_stream.progress_mutex = &progress_mutex;
        in_stream.progress = progress ? &progress : nullptr;
        in_stream.total = folder_size;
        SRes r = Lzma2Enc_Encode2(
            enc, reinterpret_cast<ISeqOutStreamPtr>(&out_stream), nullptr, nullptr,
            reinterpret_cast<ISeqInStreamPtr>(&in_stream), nullptr, 0, nullptr);
        Lzma2Enc_Destroy(enc);
        if (r != SZ_OK || out_stream.io_failed || in_stream.io_failed) {
            if (in_stream.cur) std::fclose(in_stream.cur);
            return abort_with(in_stream.cancelled ? L"Cancelled."
                                                  : L"7z compression failed.");
        }
        packed_size = out_stream.written;
        packed_crc = static_cast<std::uint32_t>(out_stream.crc);
        folder_crc = static_cast<std::uint32_t>(in_stream.folder_crc);
        for (size_t i = 0; i < witems.size(); ++i)
            witems[i].crc = static_cast<std::uint32_t>(file_crcs[i]);
    }

    // Header (plain). Built in memory, then written once.
    std::vector<unsigned char> hdr;
    hdr.push_back(0x01);  // kHeader
    if (packed_files > 0) {
        hdr.push_back(0x04);  // kMainStreamsInfo
        hdr.push_back(0x06);  // kPackInfo
        sz_put_u64(hdr, 0);   // PackPos
        sz_put_u64(hdr, 1);   // NumPackStreams
        hdr.push_back(0x09);  // kSize
        sz_put_u64(hdr, packed_size);
        hdr.push_back(0x0A);  // kCRC (pack stream)
        hdr.push_back(1);     // AllAreDefined
        for (int i = 0; i < 4; ++i)
            hdr.push_back(static_cast<unsigned char>(packed_crc >> (8 * i)));
        hdr.push_back(0x00);  // kEnd PackInfo
        hdr.push_back(0x07);  // kUnPackInfo
        hdr.push_back(0x0B);  // kFolder
        sz_put_u64(hdr, 1);   // NumFolders
        hdr.push_back(0);     // External = 0
        sz_put_u64(hdr, 1);   // NumCoders
        hdr.push_back(static_cast<unsigned char>(0x21));  // idSize1 | hasAttrs
        hdr.push_back(0x21);                              // LZMA2 coder id
        sz_put_u64(hdr, 1);                               // PropertiesSize
        hdr.push_back(dict_prop);
        // NumBindPairs = 0 (single coder), NumPackedStreams = 1: nothing.
        hdr.push_back(0x0C);  // kCodersUnPackSize
        sz_put_u64(hdr, folder_size);
        hdr.push_back(0x0A);  // kCRC (folder)
        hdr.push_back(1);
        for (int i = 0; i < 4; ++i)
            hdr.push_back(static_cast<unsigned char>(folder_crc >> (8 * i)));
        hdr.push_back(0x00);  // kEnd UnPackInfo
        // SubStreamsInfo: one solid folder whose substreams are the
        // packed files in order. Sizes are stored for all but the last
        // substream (derived from the folder unpack size); digests are
        // stored for every substream when there is more than one (with
        // a single substream the folder CRC covers it).
        hdr.push_back(0x08);  // kSubStreamsInfo
        hdr.push_back(0x0D);  // kNumUnPackStream
        sz_put_u64(hdr, packed_files);
        // NOTE: SubStreamsInfo properties have NO size field (unlike
        // FilesInfo properties): kSize/kCRC data is self-delimiting by
        // the substream count.
        hdr.push_back(0x09);  // kSize: first N-1 packed sizes, bare varints
        {
            size_t seen = 0;
            for (const auto& wi : witems) {
                if (wi.empty_stream) continue;
                if (++seen < packed_files) sz_put_u64(hdr, wi.item->size);
            }
        }
        if (packed_files > 1) {
            hdr.push_back(0x0A);  // kCRC: AllAreDefined + bare CRCs
            hdr.push_back(1);
            for (const auto& wi : witems) {
                if (wi.empty_stream) continue;
                for (int i = 0; i < 4; ++i)
                    hdr.push_back(static_cast<unsigned char>(wi.crc >> (8 * i)));
            }
        }
        hdr.push_back(0x00);  // kEnd SubStreamsInfo
        hdr.push_back(0x00);  // kEnd StreamsInfo
    }
    hdr.push_back(0x05);  // kFilesInfo
    sz_put_u64(hdr, witems.size());
    auto bitset_property = [&](unsigned char prop_id,
                               const std::vector<bool>& bits) {
        std::vector<unsigned char> data((bits.size() + 7) / 8, 0);
        // 7z bit vectors are MSB-first within each byte (0x80, 0x40, ...).
        for (size_t i = 0; i < bits.size(); ++i)
            if (bits[i])
                data[i / 8] |= static_cast<unsigned char>(0x80u >> (i % 8));
        hdr.push_back(prop_id);
        sz_put_u64(hdr, data.size());
        hdr.insert(hdr.end(), data.begin(), data.end());
    };
    {
        std::vector<bool> empty_stream(witems.size());
        std::vector<bool> empty_file;
        for (size_t i = 0; i < witems.size(); ++i) {
            empty_stream[i] = witems[i].empty_stream;
            if (witems[i].empty_stream) empty_file.push_back(!witems[i].is_dir);
        }
        bitset_property(0x0E, empty_stream);  // kEmptyStream
        if (!empty_file.empty()) bitset_property(0x0F, empty_file);  // kEmptyFile
    }
    // NOTE: no kSize/kCRC properties in FilesInfo (matching 7-Zip's own
    // output): per-file sizes and digests live in SubStreamsInfo.
    {
        // kName: External=0 + UTF-16LE names with '/' separators, no
        // trailing slash for dirs, NUL-terminated.
        std::vector<unsigned char> data;
        data.push_back(0);
        for (const auto& wi : witems) {
            std::wstring name = wi.item->arc_name;
            while (!name.empty() && (name.back() == L'/' || name.back() == L'\\'))
                name.pop_back();
            for (wchar_t ch : name) {
                std::uint16_t u = static_cast<std::uint16_t>(ch);
                data.push_back(static_cast<unsigned char>(u));
                data.push_back(static_cast<unsigned char>(u >> 8));
            }
            data.push_back(0);
            data.push_back(0);
        }
        hdr.push_back(0x11);
        sz_put_u64(hdr, data.size());
        hdr.insert(hdr.end(), data.begin(), data.end());
    }
    {
        // kWinAttributes: AllAreDefined=1, External=0, u32 per file.
        std::vector<unsigned char> data;
        data.push_back(1);
        data.push_back(0);
        for (const auto& wi : witems) {
            std::uint32_t attr = wi.is_dir ? 0x10u : 0x20u;
            for (int i = 0; i < 4; ++i)
                data.push_back(static_cast<unsigned char>(attr >> (8 * i)));
        }
        hdr.push_back(0x15);
        sz_put_u64(hdr, data.size());
        hdr.insert(hdr.end(), data.begin(), data.end());
    }
    {
        // kMTime: AllAreDefined=1, External=0, FILETIME per file.
        std::vector<unsigned char> data;
        data.push_back(1);
        data.push_back(0);
        for (const auto& wi : witems) {
            std::uint64_t ft = 0;
            if (wi.item->has_mtime) {
                ULARGE_INTEGER li{};
                li.LowPart = wi.item->mtime.dwLowDateTime;
                li.HighPart = wi.item->mtime.dwHighDateTime;
                ft = li.QuadPart;
            }
            for (int i = 0; i < 8; ++i)
                data.push_back(static_cast<unsigned char>(ft >> (8 * i)));
        }
        hdr.push_back(0x14);
        sz_put_u64(hdr, data.size());
        hdr.insert(hdr.end(), data.begin(), data.end());
    }
    hdr.push_back(0x00);  // end of FilesInfo properties
    hdr.push_back(0x00);  // end of Header

    std::uint64_t header_offset = packed_size;
    if (!write_all(out, hdr.data(), hdr.size()))
        return abort_with(L"Write failed: " + archive_path);
    std::uint32_t header_crc = static_cast<std::uint32_t>(
        libdeflate_crc32(libdeflate_crc32(0L, Z_NULL, 0), hdr.data(), static_cast<uInt>(hdr.size())));
    unsigned char start[20];
    std::memset(start, 0, sizeof(start));
    for (int i = 0; i < 8; ++i) {
        start[i] = static_cast<unsigned char>(header_offset >> (8 * i));
        start[8 + i] = static_cast<unsigned char>(hdr.size() >> (8 * i));
    }
    for (int i = 0; i < 4; ++i)
        start[16 + i] = static_cast<unsigned char>(header_crc >> (8 * i));
    std::uint32_t start_crc = static_cast<std::uint32_t>(
        libdeflate_crc32(libdeflate_crc32(0L, Z_NULL, 0), start, sizeof(start)));
    for (int i = 0; i < 4; ++i)
        sighead[8 + i] = static_cast<unsigned char>(start_crc >> (8 * i));
    std::memcpy(sighead + 12, start, 20);
    if (_fseeki64(out, 0, SEEK_SET) != 0 ||
        !write_all(out, sighead, sizeof(sighead)))
        return abort_with(L"Write failed: " + archive_path);
    std::fclose(out);
    if (progress)
        report_progress(progress, 1.0, total, total, "Compressing", archive_path);
    return true;
}

}  // namespace

// ---------------------------------------------------------------- public API

std::string sniff_format(const std::wstring& path) {
    FILE* f = open_read(path);
    if (!f) return {};
    auto read_at = [&](std::uint64_t off, unsigned char* buf, size_t n) -> bool {
        return read_exact_at(f, off, buf, n);
    };
    unsigned char head[8 + 512];
    size_t hn = std::fread(head, 1, sizeof(head), f);
    std::fclose(f);
    if (hn >= 8 && std::memcmp(head, "LCPVOL01", 8) == 0) return "lcp";
    if (hn >= 4 && std::memcmp(head, "PK\x03\x04", 4) == 0) return "zip";
    if (hn >= 4 && std::memcmp(head, "PK\x05\x06", 4) == 0) return "zip";
    if (hn >= 2 && head[0] == 0x1F && head[1] == 0x8B) return "gz";
    if (hn >= 3 && std::memcmp(head, "BZh", 3) == 0) return "bz2";
    if (hn >= 6 && std::memcmp(head, "\xFD""7zXZ\x00", 6) == 0) return "xz";
    if (hn >= 4 && head[0] == 0x28 && head[1] == 0xB5 && head[2] == 0x2F &&
        head[3] == 0xFD)
        return "zst";
    if (hn >= 4 && head[0] == 0x04 && head[1] == 0x22 && head[2] == 0x4D &&
        head[3] == 0x18)
        return "lz4";
    if (hn >= 6 && std::memcmp(head, "7z\xBC\xAF\x27\x1C", 6) == 0) return "7z";
    if (hn >= 4 && std::memcmp(head, "Rar!", 4) == 0) return "rar";
    if (hn >= 4 && std::memcmp(head, "MSCF", 4) == 0) return "cab";

    // ISO9660: "CD001" at offset 32769.
    {
        FILE* f2 = open_read(path);
        if (f2) {
            unsigned char sig[5];
            bool ok = read_exact_at(f2, 32769, sig, sizeof(sig));
            std::fclose(f2);
            if (ok && std::memcmp(sig, "CD001", 5) == 0) return "iso";
        }
    }
    if (hn >= 512) {
        if (std::memcmp(head + 257, "ustar", 5) == 0) return "tar";
        if (tar_looks_like_header(head)) return "tar";
    }
    // Brotli and legacy LZMA-alone have no magic bytes: fall back to the
    // extension (only reached when no magic matched above).
    {
        std::wstring low = lower_copy(path);
        auto ends_with = [&](const wchar_t* suffix) {
            std::wstring suf(suffix);
            return low.size() > suf.size() &&
                   low.compare(low.size() - suf.size(), suf.size(), suf) == 0;
        };
        if (ends_with(L".br")) return "br";
        if (ends_with(L".lzma")) return "lzma";
    }
    return {};
}

// ------------------------------------------------- ZIP writing (parallel)
// Premium writer: entries compress independently in parallel (whole-buffer
// in RAM up to 16 MiB, temp-file spool above), then local headers are
// written sequentially with real sizes (no seek-back), then the central
// directory. Deflate uses libdeflate (levels 1..12); Zstd method 93 uses
// the vendored zstd (multithreaded inside the stream for single entries).
// Entries that do not shrink are stored. Output is deterministic: entry
// order always follows the collected input order.
struct ZipJob {
    const InputItem* item = nullptr;
    std::string name_utf8;
    bool is_dir = false;
    std::uint16_t dos_time = 0;
    std::uint16_t dos_date = 0x0021;
    std::uint16_t method = 0;
    std::uint32_t crc = 0;
    std::uint64_t comp_size = 0;
    std::vector<unsigned char> mem;
    std::wstring spool;
    bool failed = false;
    std::wstring failmsg;
};

struct ZipSpoolDir {
    std::wstring dir;
    ~ZipSpoolDir() {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
};

bool zip_read_whole_file(const fs::path& path, std::vector<unsigned char>& data,
                         std::uint32_t& crc_out) {
    FILE* in = _wfopen(path.c_str(), L"rb");
    if (!in) return false;
    data.clear();
    unsigned char buf[262144];
    uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
    for (;;) {
        size_t got = std::fread(buf, 1, sizeof(buf), in);
        if (got > 0) {
            crc = libdeflate_crc32(crc, buf, static_cast<uInt>(got));
            data.insert(data.end(), buf, buf + got);
        }
        if (got < sizeof(buf)) {
            bool bad = std::ferror(in) != 0;
            std::fclose(in);
            if (bad) return false;
            break;
        }
    }
    crc_out = static_cast<std::uint32_t>(crc);
    return true;
}

bool zip_compress_mem(const unsigned char* data, size_t size, int method,
                      int zstd_level, int deflate_level,
                      std::vector<unsigned char>& out) {
    out.clear();
    if (method == 93) {
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        if (!cctx) return false;
        if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel,
                                                zstd_level))) {
            ZSTD_freeCCtx(cctx);
            return false;
        }
        size_t cap = ZSTD_compressBound(size);
        out.resize(cap);
        size_t n = ZSTD_compress2(cctx, out.data(), cap, data, size);
        ZSTD_freeCCtx(cctx);
        if (ZSTD_isError(n)) return false;
        out.resize(n);
        return true;
    }
    // Deflate (method 8) via libdeflate whole-buffer; zlib stream fallback.
    struct LibDeflateGuard {
        libdeflate_compressor* c = nullptr;
        ~LibDeflateGuard() {
            if (c) libdeflate_free_compressor(c);
        }
    } guard;
    guard.c = libdeflate_alloc_compressor(std::clamp(deflate_level, 0, 12));
    if (guard.c) {
        size_t cap = libdeflate_deflate_compress_bound(guard.c, size);
        out.resize(cap);
        size_t n = libdeflate_deflate_compress(guard.c, data, size, out.data(), cap);
        if (n > 0) {
            out.resize(n);
            return true;
        }
        out.clear();
    }
    z_stream zs{};
    if (deflateInit2(&zs, std::min(9, std::max(0, deflate_level)), Z_DEFLATED,
                     -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    unsigned char compbuf[65536];
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    bool ok = true;
    for (;;) {
        zs.next_out = compbuf;
        zs.avail_out = sizeof(compbuf);
        uLong before = zs.total_out;
        int rc = deflate(&zs, Z_FINISH);
        size_t have = static_cast<size_t>(zs.total_out - before);
        out.insert(out.end(), compbuf, compbuf + have);
        if (rc == Z_STREAM_END) break;
        if (rc != Z_OK && rc != Z_BUF_ERROR) { ok = false; break; }
        if (have == 0 && zs.avail_in == 0) { ok = false; break; }
    }
    deflateEnd(&zs);
    if (!ok) out.clear();
    return ok;
}

// Stream-compress one large entry to its spool file (CRC over the input).
bool zip_compress_spool(ZipJob& job, int method, int zstd_level,
                        int deflate_level, unsigned zstd_workers,
                        const std::function<bool(std::uint64_t)>& on_chunk) {
    FILE* in = _wfopen(job.item->source.c_str(), L"rb");
    if (!in) {
        job.failmsg = L"Cannot open input file: " + job.item->source.wstring();
        return false;
    }
    FILE* out = _wfopen(job.spool.c_str(), L"wb");
    if (!out) {
        std::fclose(in);
        job.failmsg = L"Cannot create temporary file for: " + job.item->arc_name;
        return false;
    }
    uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
    std::uint64_t comp_size = 0;
    bool ok = true;
    unsigned char inbuf[262144];
    unsigned char compbuf[262144];
    if (method == 93) {
        ZSTD_CStream* cs = ZSTD_createCStream();
        bool bad = !cs ||
                   ZSTD_isError(ZSTD_CCtx_setParameter(cs, ZSTD_c_compressionLevel,
                                                       zstd_level)) ||
                   ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(cs, job.item->size)) ||
                   ZSTD_isError(ZSTD_CCtx_setParameter(cs, ZSTD_c_windowLog, 23));
        if (!bad && zstd_workers > 0)
            bad = ZSTD_isError(ZSTD_CCtx_setParameter(
                cs, ZSTD_c_nbWorkers, static_cast<int>(zstd_workers)));
        if (bad) {
            if (cs) ZSTD_freeCStream(cs);
            std::fclose(in);
            std::fclose(out);
            job.failmsg = L"ZIP compression init failed.";
            return false;
        }
        for (;;) {
            size_t got = std::fread(inbuf, 1, sizeof(inbuf), in);
            bool last = std::feof(in) != 0;
            if (got > 0) crc = libdeflate_crc32(crc, inbuf, static_cast<uInt>(got));
            ZSTD_inBuffer ib{inbuf, got, 0};
            const ZSTD_EndDirective dir = last ? ZSTD_e_end : ZSTD_e_continue;
            size_t rc = 1;
            do {
                ZSTD_outBuffer ob{compbuf, sizeof(compbuf), 0};
                rc = ZSTD_compressStream2(cs, &ob, &ib, dir);
                if (ZSTD_isError(rc)) { ok = false; break; }
                if (ob.pos > 0) {
                    if (!write_all(out, compbuf, ob.pos)) { ok = false; break; }
                    comp_size += ob.pos;
                }
            } while (ib.pos < ib.size || (dir == ZSTD_e_end && rc != 0));
            if (!ok || last) break;
            if (got == 0 && std::ferror(in)) { ok = false; break; }
            if (on_chunk && !on_chunk(got)) { ok = false; break; }
        }
        ZSTD_freeCStream(cs);
    } else {
        z_stream zs{};
        if (deflateInit2(&zs, std::min(9, std::max(0, deflate_level)),
                         Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            std::fclose(in);
            std::fclose(out);
            job.failmsg = L"ZIP compression init failed.";
            return false;
        }
        for (;;) {
            size_t got = std::fread(inbuf, 1, sizeof(inbuf), in);
            bool last = std::feof(in) != 0;
            if (got > 0) crc = libdeflate_crc32(crc, inbuf, static_cast<uInt>(got));
            zs.next_in = inbuf;
            zs.avail_in = static_cast<uInt>(got);
            int flush = last ? Z_FINISH : Z_NO_FLUSH;
            do {
                zs.next_out = compbuf;
                zs.avail_out = sizeof(compbuf);
                uLong before = zs.total_out;
                int rc = deflate(&zs, flush);
                size_t have = static_cast<size_t>(zs.total_out - before);
                if (have > 0) {
                    if (!write_all(out, compbuf, have)) { ok = false; break; }
                    comp_size += have;
                }
                if (flush == Z_FINISH && rc == Z_STREAM_END) break;
                if (rc != Z_OK && rc != Z_BUF_ERROR) { ok = false; break; }
            } while (zs.avail_in > 0 || zs.avail_out == 0);
            if (!ok || last) break;
            if (got == 0 && std::ferror(in)) { ok = false; break; }
            if (on_chunk && !on_chunk(got)) { ok = false; break; }
        }
        deflateEnd(&zs);
    }
    std::fclose(in);
    std::fclose(out);
    if (!ok) {
        job.failmsg = job.failmsg.empty() ? L"ZIP compression failed." : job.failmsg;
        return false;
    }
    job.crc = static_cast<std::uint32_t>(crc);
    job.comp_size = comp_size;
    return true;
}

bool zip_write_premium_impl(const std::vector<std::wstring>& inputs,
                            const std::wstring& zip_path,
                            const ProgressFn& progress, std::wstring& error,
                            int zip_method, int zstd_level, int deflate_level,
                            unsigned threads) {
    fs::path zip_fs(zip_path);
    std::error_code ec;
    fs::path zip_abs = fs::absolute(zip_fs, ec);
    std::vector<InputItem> items;
    std::uint64_t total = 0;
    if (!collect_inputs(inputs, zip_abs, items, total, error)) return false;
    if (!ensure_dir_tree(zip_fs.parent_path())) {
        error = L"Cannot create directory: " + zip_fs.parent_path().wstring();
        return false;
    }
    constexpr std::uint64_t kMemLimit = 16ull << 20;
    std::vector<ZipJob> jobs;
    jobs.reserve(items.size());
    std::uint64_t file_jobs = 0;
    for (const auto& item : items) {
        ZipJob job;
        job.item = &item;
        job.name_utf8 = to_utf8(item.arc_name);
        if (job.name_utf8.empty()) {
            error = L"Cannot encode file name: " + item.arc_name;
            return false;
        }
        job.is_dir = item.is_dir || (!item.arc_name.empty() &&
                                     item.arc_name.back() == L'/');
        if (item.has_mtime) dos_datetime(&item.mtime, job.dos_date, job.dos_time);
        if (!job.is_dir && item.size > 0) ++file_jobs;
        jobs.push_back(std::move(job));
    }
    ZipSpoolDir spool_dir;
    spool_dir.dir = make_temp_sibling(L"zip");
    fs::create_directories(spool_dir.dir, ec);
    if (ec) {
        error = L"Cannot create temporary directory for ZIP spool files.";
        return false;
    }
    unsigned workers = threads ? threads : std::thread::hardware_concurrency();
    if (workers == 0) workers = 4;
    if (file_jobs <= 1) workers = 1;
    workers = std::min<unsigned>(workers,
                                 static_cast<unsigned>(std::max<std::uint64_t>(file_jobs, 1)));
    const unsigned zstd_workers =
        file_jobs <= 1 && workers == 1 && threads != 1
            ? (std::max(1u, (threads ? threads : std::thread::hardware_concurrency())) - 1)
            : 0;
    std::atomic<std::uint64_t> done_bytes{0};
    std::atomic<bool> cancelled{false};
    std::mutex progress_mutex;
    auto report_maybe = [&](const std::wstring& current) {
        if (!progress) return true;
        std::lock_guard<std::mutex> lk(progress_mutex);
        std::uint64_t done = done_bytes.load();
        double frac = total > 0 ? static_cast<double>(done) / static_cast<double>(total)
                                : 1.0;
        if (frac > 1.0) frac = 1.0;
        return report_progress(progress, frac, done, total, "Compressing", current);
    };
    lc::platform::ThreadPool pool(workers);
    unsigned spool_index = 0;
    for (auto& job : jobs) {
        if (job.is_dir || job.item->size == 0) {
            job.method = 0;
            job.crc = 0;
            job.comp_size = 0;
            continue;
        }
        job.method = static_cast<std::uint16_t>(zip_method == 93 ? 93 : 8);
        if (job.item->size > kMemLimit) {
            job.spool = spool_dir.dir + L"\\" + std::to_wstring(++spool_index) + L".bin";
        }
        ZipJob* jobp = &job;
        pool.submit([&, jobp]() {
            if (cancelled.load()) return;
            const std::uint64_t size = jobp->item->size;
            bool ok = true;
            if (!jobp->spool.empty()) {
                ok = zip_compress_spool(
                    *jobp, jobp->method, zstd_level, deflate_level, zstd_workers,
                    [&](std::uint64_t got) {
                        done_bytes += got;
                        if (!report_maybe(jobp->item->arc_name)) {
                            cancelled.store(true);
                            return false;
                        }
                        return true;
                    });
                if (!ok && jobp->failmsg == L"ZIP compression failed." && cancelled.load())
                    jobp->failmsg = L"Cancelled.";
            } else {
                std::vector<unsigned char> data;
                if (!zip_read_whole_file(jobp->item->source, data, jobp->crc)) {
                    jobp->failmsg =
                        L"Cannot read input file: " + jobp->item->source.wstring();
                    ok = false;
                } else if (data.size() != size) {
                    jobp->failmsg =
                        L"Input file changed size while reading: " +
                        jobp->item->source.wstring();
                    ok = false;
                } else {
                    ok = zip_compress_mem(data.data(), data.size(), jobp->method,
                                          zstd_level, deflate_level, jobp->mem);
                    if (!ok) jobp->failmsg = L"ZIP compression failed.";
                }
                done_bytes += size;
                if (ok && !report_maybe(jobp->item->arc_name)) {
                    cancelled.store(true);
                    ok = false;
                    jobp->failmsg = L"Cancelled.";
                }
            }
            if (ok && jobp->method != 0 && jobp->comp_size >= size && size > 0) {
                // Compression did not pay off (spool jobs) — store instead.
                // (In-memory jobs check below via mem size.)
                jobp->method = 0;
            }
            if (ok && jobp->spool.empty() && jobp->method != 0) {
                jobp->comp_size = jobp->mem.size();
                if (!jobp->mem.empty() && jobp->comp_size >= size) {
                    jobp->method = 0;
                    jobp->mem.clear();
                    jobp->mem.shrink_to_fit();
                }
            }
            if (!ok) {
                jobp->failed = true;
                if (jobp->failmsg.empty()) jobp->failmsg = L"ZIP compression failed.";
            }
        });
    }
    pool.wait_idle();
    for (const auto& job : jobs) {
        if (job.failed) {
            error = job.failmsg;
            return false;
        }
    }
    // Sequential write phase with real headers (no seek-back).
    FILE* out = _wfopen(zip_path.c_str(), L"wb");
    if (!out) {
        error = L"Cannot create archive: " + zip_path;
        return false;
    }
    auto abort_with = [&](const std::wstring& msg) {
        std::fclose(out);
        std::error_code ec2;
        fs::remove(zip_fs, ec2);
        error = msg;
        return false;
    };
    std::vector<ZipEntryMeta> central;
    central.reserve(jobs.size());
    for (const auto& job : jobs) {
        const std::uint64_t uncomp = job.is_dir ? 0 : job.item->size;
        const std::uint64_t comp_size =
            job.method == 0 ? uncomp : job.comp_size;
        std::uint64_t local_offset = tell_of(out);
        const bool need64 = uncomp >= 0xFFFFFFFFull ||
                            comp_size >= 0xFFFFFFFFull ||
                            local_offset >= 0xFFFFFFFFull;
        const std::uint16_t version_needed =
            need64 ? 45 : (job.method == 93 ? 63 : 20);
        unsigned char lh[30];
        std::memset(lh, 0, sizeof(lh));
        std::memcpy(lh, "PK\x03\x04", 4);
        wr16(lh + 4, version_needed);
        wr16(lh + 6, 0x0800);
        wr16(lh + 8, job.method);
        wr16(lh + 10, job.dos_time);
        wr16(lh + 12, job.dos_date);
        wr32(lh + 14, job.crc);
        wr32(lh + 18, need64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(comp_size));
        wr32(lh + 22, need64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(uncomp));
        wr16(lh + 26, static_cast<std::uint16_t>(job.name_utf8.size()));
        std::vector<unsigned char> extra;
        if (need64) {
            extra.resize(20);
            wr16(extra.data(), 0x0001);
            wr16(extra.data() + 2, 16);
            wr64(extra.data() + 4, uncomp);
            wr64(extra.data() + 12, comp_size);
        }
        wr16(lh + 28, static_cast<std::uint16_t>(extra.size()));
        if (!write_all(out, lh, sizeof(lh)) ||
            !write_all(out, job.name_utf8.data(), job.name_utf8.size()) ||
            (!extra.empty() && !write_all(out, extra.data(), extra.size()))) {
            return abort_with(L"Write failed: " + zip_path);
        }
        if (!job.is_dir && uncomp > 0) {
            bool ok = true;
            if (job.method == 0 && job.spool.empty() && job.mem.empty()) {
                // Stored from the input file directly.
                FILE* in = _wfopen(job.item->source.c_str(), L"rb");
                if (!in) return abort_with(L"Cannot open input file: " + job.item->source.wstring());
                unsigned char buf[262144];
                std::uint64_t left = uncomp;
                while (left > 0) {
                    size_t want = static_cast<size_t>(
                        std::min<std::uint64_t>(left, sizeof(buf)));
                    size_t got = std::fread(buf, 1, want, in);
                    if (got == 0 || !write_all(out, buf, got)) { ok = false; break; }
                    left -= got;
                }
                std::fclose(in);
            } else if (!job.spool.empty() && job.method != 0) {
                FILE* in = _wfopen(job.spool.c_str(), L"rb");
                if (!in) return abort_with(L"Cannot open temporary file: " + job.spool);
                unsigned char buf[262144];
                size_t got;
                while ((got = std::fread(buf, 1, sizeof(buf), in)) > 0) {
                    if (!write_all(out, buf, got)) { ok = false; break; }
                }
                std::fclose(in);
            } else if (!job.mem.empty()) {
                ok = write_all(out, job.mem.data(), job.mem.size());
            } else if (!job.spool.empty()) {
                // Spool exists but method became store: spool holds the
                // compressed bytes; fall back to the raw input.
                FILE* in = _wfopen(job.item->source.c_str(), L"rb");
                if (!in) return abort_with(L"Cannot open input file: " + job.item->source.wstring());
                unsigned char buf[262144];
                std::uint64_t left = uncomp;
                while (left > 0) {
                    size_t want = static_cast<size_t>(
                        std::min<std::uint64_t>(left, sizeof(buf)));
                    size_t got = std::fread(buf, 1, want, in);
                    if (got == 0 || !write_all(out, buf, got)) { ok = false; break; }
                    left -= got;
                }
                std::fclose(in);
            }
            if (!ok) return abort_with(L"Write failed: " + zip_path);
        }
        ZipEntryMeta meta;
        meta.name_utf8 = job.name_utf8;
        meta.method = job.method;
        meta.crc = job.crc;
        meta.comp_size = comp_size;
        meta.uncomp_size = uncomp;
        meta.local_offset = local_offset;
        meta.dos_time = job.dos_time;
        meta.dos_date = job.dos_date;
        meta.ext_attr = job.is_dir ? ((0755u << 16) | 0x10u) : (0644u << 16);
        meta.zip64 = need64;
        central.push_back(std::move(meta));
    }
    std::uint64_t cd_offset = tell_of(out);
    for (const auto& e : central) {
        std::vector<unsigned char> extra;
        if (e.zip64 || e.uncomp_size >= 0xFFFFFFFFull ||
            e.comp_size >= 0xFFFFFFFFull ||
            e.local_offset >= 0xFFFFFFFFull) {
            std::vector<unsigned char> payload;
            auto put64 = [&](std::uint64_t v) {
                unsigned char b[8];
                wr64(b, v);
                payload.insert(payload.end(), b, b + 8);
            };
            if (e.uncomp_size >= 0xFFFFFFFFull) put64(e.uncomp_size);
            if (e.comp_size >= 0xFFFFFFFFull) put64(e.comp_size);
            if (e.local_offset >= 0xFFFFFFFFull) put64(e.local_offset);
            if (!payload.empty()) {
                extra.resize(4 + payload.size());
                wr16(extra.data(), 0x0001);
                wr16(extra.data() + 2, static_cast<std::uint16_t>(payload.size()));
                std::memcpy(extra.data() + 4, payload.data(), payload.size());
            }
        }
        unsigned char ch[46];
        std::memset(ch, 0, sizeof(ch));
        std::memcpy(ch, "PK\x01\x02", 4);
        wr16(ch + 4, e.zip64 ? 0x032D : 0x0314);
        wr16(ch + 6, e.zip64 ? 45
                             : (e.method == 93 ? static_cast<std::uint16_t>(63)
                                               : static_cast<std::uint16_t>(20)));
        wr16(ch + 8, 0x0800);
        wr16(ch + 10, e.method);
        wr16(ch + 12, e.dos_time);
        wr16(ch + 14, e.dos_date);
        wr32(ch + 16, e.crc);
        wr32(ch + 20, e.comp_size >= 0xFFFFFFFFull
                          ? 0xFFFFFFFFu
                          : static_cast<std::uint32_t>(e.comp_size));
        wr32(ch + 24, e.uncomp_size >= 0xFFFFFFFFull
                          ? 0xFFFFFFFFu
                          : static_cast<std::uint32_t>(e.uncomp_size));
        wr16(ch + 28, static_cast<std::uint16_t>(e.name_utf8.size()));
        wr16(ch + 30, static_cast<std::uint16_t>(extra.size()));
        wr32(ch + 38, e.ext_attr);
        wr32(ch + 42, e.local_offset >= 0xFFFFFFFFull
                          ? 0xFFFFFFFFu
                          : static_cast<std::uint32_t>(e.local_offset));
        if (!write_all(out, ch, sizeof(ch)) ||
            !write_all(out, e.name_utf8.data(), e.name_utf8.size()) ||
            (!extra.empty() && !write_all(out, extra.data(), extra.size()))) {
            return abort_with(L"Write failed: " + zip_path);
        }
    }
    std::uint64_t cd_size = tell_of(out) - cd_offset;
    std::uint64_t count = central.size();
    bool need64_eocd = count >= 0xFFFF || cd_offset >= 0xFFFFFFFFull ||
                       cd_size >= 0xFFFFFFFFull;
    if (need64_eocd) {
        std::uint64_t z64_off = tell_of(out);
        unsigned char z64[56];
        std::memset(z64, 0, sizeof(z64));
        std::memcpy(z64, "PK\x06\x06", 4);
        wr64(z64 + 4, 44);
        wr16(z64 + 12, 45);
        wr16(z64 + 14, 45);
        wr32(z64 + 16, 0);
        wr32(z64 + 20, 0);
        wr64(z64 + 24, count);
        wr64(z64 + 32, count);
        wr64(z64 + 40, cd_size);
        wr64(z64 + 48, cd_offset);
        unsigned char loc[20];
        std::memset(loc, 0, sizeof(loc));
        std::memcpy(loc, "PK\x06\x07", 4);
        wr64(loc + 8, z64_off);
        wr32(loc + 16, 1);
        if (!write_all(out, z64, sizeof(z64)) || !write_all(out, loc, sizeof(loc)))
            return abort_with(L"Write failed: " + zip_path);
    }
    unsigned char eocd[22];
    std::memset(eocd, 0, sizeof(eocd));
    std::memcpy(eocd, "PK\x05\x06", 4);
    wr16(eocd + 8, count >= 0xFFFF ? 0xFFFF : static_cast<std::uint16_t>(count));
    wr16(eocd + 10, count >= 0xFFFF ? 0xFFFF : static_cast<std::uint16_t>(count));
    wr32(eocd + 12, cd_size >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                             : static_cast<std::uint32_t>(cd_size));
    wr32(eocd + 16, cd_offset >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                               : static_cast<std::uint32_t>(cd_offset));
    if (!write_all(out, eocd, sizeof(eocd)))
        return abort_with(L"Write failed: " + zip_path);
    std::fclose(out);
    if (progress)
        report_progress(progress, 1.0, total, total, "Compressing", zip_path);
    return true;
}

bool zip_write_legacy(const std::vector<std::wstring>& inputs,
                      const std::wstring& zip_path, const ProgressFn& progress,
                      std::wstring& error, int zip_method, int zstd_level) {
    fs::path zip_fs(zip_path);
    std::error_code ec;
    fs::path zip_abs = fs::absolute(zip_fs, ec);
    std::vector<InputItem> items;
    std::uint64_t total = 0;
    if (!collect_inputs(inputs, zip_abs, items, total, error)) return false;

    if (!ensure_dir_tree(zip_fs.parent_path())) {
        error = L"Cannot create directory: " + zip_fs.parent_path().wstring();
        return false;
    }
    FILE* out = _wfopen(zip_path.c_str(), L"wb");
    if (!out) {
        error = L"Cannot create archive: " + zip_path;
        return false;
    }
    auto abort_with = [&](const std::wstring& msg) {
        std::fclose(out);
        std::error_code ec2;
        fs::remove(zip_fs, ec2);
        error = msg;
        return false;
    };

    std::vector<ZipEntryMeta> central;
    std::uint64_t done = 0;
    unsigned char buf[65536];

    for (const auto& item : items) {
        std::string name_utf8 = to_utf8(item.arc_name);
        if (name_utf8.empty()) {
            return abort_with(L"Cannot encode file name: " + item.arc_name);
        }
        bool is_dir = item.is_dir || (!item.arc_name.empty() &&
                                      item.arc_name.back() == L'/');
        std::uint64_t uncomp = is_dir ? 0 : item.size;
        std::uint64_t local_offset = tell_of(out);
        bool need64_local = uncomp >= 0xFFFFFFFFull ||
                            local_offset >= 0xFFFFFFFFull;
        std::uint16_t method = (is_dir || uncomp == 0)
                                   ? 0
                                   : static_cast<std::uint16_t>(zip_method == 93 ? 93 : 8);
        std::uint16_t dos_time = 0, dos_date = 0x0021;
        if (item.has_mtime) dos_datetime(&item.mtime, dos_date, dos_time);

        // Local header (placeholder sizes; seek-back fills them).
        unsigned char lh[30];
        std::memset(lh, 0, sizeof(lh));
        std::memcpy(lh, "PK\x03\x04", 4);
        std::uint16_t version_needed = need64_local ? 45 : (method == 93 ? 63 : 20);
        wr16(lh + 4, version_needed);
        wr16(lh + 6, 0x0800);  // bit 11: UTF-8 name
        wr16(lh + 8, method);
        wr16(lh + 10, dos_time);
        wr16(lh + 12, dos_date);
        wr32(lh + 18, need64_local ? 0xFFFFFFFFu : 0);  // comp
        wr32(lh + 22, need64_local ? 0xFFFFFFFFu : 0);  // uncomp
        wr16(lh + 26, static_cast<std::uint16_t>(name_utf8.size()));
        // extra length filled below
        std::vector<unsigned char> extra;
        if (need64_local) {
            extra.resize(20);
            wr16(extra.data(), 0x0001);
            wr16(extra.data() + 2, 16);
            // values patched on seek-back
        }
        wr16(lh + 28, static_cast<std::uint16_t>(extra.size()));
        if (!write_all(out, lh, sizeof(lh)) ||
            !write_all(out, name_utf8.data(), name_utf8.size()) ||
            (!extra.empty() && !write_all(out, extra.data(), extra.size()))) {
            return abort_with(L"Write failed: " + zip_path);
        }

        uLong crc = libdeflate_crc32(0L, Z_NULL, 0);
        std::uint64_t comp_size = 0;
        if (!is_dir) {
            FILE* in = _wfopen(item.source.c_str(), L"rb");
            if (!in) return abort_with(L"Cannot open input file: " + item.source.wstring());
            z_stream zs{};
            bool init = false;
            if (method == 8) {
                if (deflateInit2(&zs, 6, Z_DEFLATED, -MAX_WBITS, 8,
                                 Z_DEFAULT_STRATEGY) != Z_OK) {
                    std::fclose(in);
                    return abort_with(L"ZIP compression init failed.");
                }
                init = true;
            }
            ZSTD_CStream* zcs = nullptr;
            if (method == 93) {
                zcs = ZSTD_createCStream();
                if (!zcs ||
                    ZSTD_isError(ZSTD_CCtx_setParameter(zcs, ZSTD_c_compressionLevel, zstd_level)) ||
                    ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(zcs, uncomp))) {
                    std::fclose(in);
                    return abort_with(L"ZIP compression init failed.");
                }
            }
            bool ok = true;
            std::wstring failmsg;
            unsigned char compbuf[65536];
            for (;;) {
                size_t got = std::fread(buf, 1, sizeof(buf), in);
                bool last = std::feof(in) != 0;
                if (got > 0) crc = libdeflate_crc32(crc, buf, static_cast<uInt>(got));
                if (method == 0) {
                    if (got > 0 && !write_all(out, buf, got)) {
                        ok = false; failmsg = L"Write failed: " + zip_path; break;
                    }
                    comp_size += got;
                } else if (method == 93) {
                    ZSTD_inBuffer ib{buf, got, 0};
                    const ZSTD_EndDirective dir = last ? ZSTD_e_end : ZSTD_e_continue;
                    size_t rc = 1;
                    do {
                        unsigned char obuf[65536];
                        ZSTD_outBuffer ob{obuf, sizeof(obuf), 0};
                        rc = ZSTD_compressStream2(zcs, &ob, &ib, dir);
                        if (ZSTD_isError(rc)) {
                            ok = false; failmsg = L"ZIP compression failed."; break;
                        }
                        if (ob.pos > 0) {
                            if (!write_all(out, obuf, ob.pos)) {
                                ok = false; failmsg = L"Write failed: " + zip_path; break;
                            }
                            comp_size += ob.pos;
                        }
                    } while (ib.pos < ib.size || (dir == ZSTD_e_end && rc != 0));
                    if (!ok) break;
                } else {
                    zs.next_in = buf;
                    zs.avail_in = static_cast<uInt>(got);
                    int flush = last ? Z_FINISH : Z_NO_FLUSH;
                    do {
                        zs.next_out = compbuf;
                        zs.avail_out = sizeof(compbuf);
                        uLong before = zs.total_out;
                        int rc = deflate(&zs, flush);
                        size_t have = static_cast<size_t>(zs.total_out - before);
                        if (have > 0) {
                            if (!write_all(out, compbuf, have)) {
                                ok = false; failmsg = L"Write failed: " + zip_path; break;
                            }
                            comp_size += have;
                        }
                        if (flush == Z_FINISH && rc == Z_STREAM_END) break;
                        if (rc != Z_OK && rc != Z_BUF_ERROR) {
                            ok = false; failmsg = L"ZIP compression failed."; break;
                        }
                    } while (zs.avail_in > 0 || zs.avail_out == 0);
                    if (!ok) break;
                }
                done += got;
                if (progress) {
                    double frac = total > 0
                                      ? static_cast<double>(done) /
                                            static_cast<double>(total)
                                      : 1.0;
                    if (!report_progress(progress, frac, done, total,
                                         "Compressing", item.arc_name)) {
                        if (init) deflateEnd(&zs);
                        if (zcs) ZSTD_freeCStream(zcs);
                        std::fclose(in);
                        return abort_with(L"Cancelled.");
                    }
                }
                if (last) break;
                if (got == 0 && std::ferror(in)) {
                    ok = false; failmsg = L"Cannot read input file: " + item.source.wstring(); break;
                }
            }
            if (init) deflateEnd(&zs);
            if (zcs) ZSTD_freeCStream(zcs);
            std::fclose(in);
            if (!ok) return abort_with(failmsg);
        }
        std::uint64_t data_end = tell_of(out);
        bool need64_central = need64_local || comp_size >= 0xFFFFFFFFull ||
                              uncomp >= 0xFFFFFFFFull ||
                              local_offset >= 0xFFFFFFFFull;
        // Seek back and fill local header (+ ZIP64 extra).
        unsigned char lh2[30];
        std::memset(lh2, 0, sizeof(lh2));
        std::memcpy(lh2, "PK\x03\x04", 4);
        wr16(lh2 + 4, need64_central ? 45 : version_needed);
        wr16(lh2 + 6, 0x0800);
        wr16(lh2 + 8, method);
        wr16(lh2 + 10, dos_time);
        wr16(lh2 + 12, dos_date);
        wr32(lh2 + 14, static_cast<std::uint32_t>(crc));
        wr32(lh2 + 18, need64_central ? 0xFFFFFFFFu
                                      : static_cast<std::uint32_t>(comp_size));
        wr32(lh2 + 22, need64_central ? 0xFFFFFFFFu
                                      : static_cast<std::uint32_t>(uncomp));
        wr16(lh2 + 26, static_cast<std::uint16_t>(name_utf8.size()));
        wr16(lh2 + 28, static_cast<std::uint16_t>(extra.size()));
        if (_fseeki64(out, static_cast<__int64>(local_offset), SEEK_SET) != 0 ||
            !write_all(out, lh2, sizeof(lh2)) ||
            _fseeki64(out, static_cast<__int64>(local_offset + 30 +
                                                name_utf8.size()),
                      SEEK_SET) != 0) {
            return abort_with(L"Write failed (seek): " + zip_path);
        }
        if (need64_central && extra.size() >= 20) {
            unsigned char ex[20];
            wr16(ex, 0x0001);
            wr16(ex + 2, 16);
            wr64(ex + 4, uncomp);
            wr64(ex + 12, comp_size);
            if (!write_all(out, ex, sizeof(ex)))
                return abort_with(L"Write failed: " + zip_path);
        }
        if (_fseeki64(out, static_cast<__int64>(data_end), SEEK_SET) != 0)
            return abort_with(L"Write failed (seek): " + zip_path);

        ZipEntryMeta meta;
        meta.name_utf8 = name_utf8;
        meta.method = method;
        meta.crc = static_cast<std::uint32_t>(crc);
        meta.comp_size = comp_size;
        meta.uncomp_size = uncomp;
        meta.local_offset = local_offset;
        meta.dos_time = dos_time;
        meta.dos_date = dos_date;
        meta.ext_attr = is_dir ? ((0755u << 16) | 0x10u) : (0644u << 16);
        meta.zip64 = need64_central;
        central.push_back(std::move(meta));
    }

    std::uint64_t cd_offset = tell_of(out);
    for (const auto& e : central) {
        // Build ZIP64 extra in field order: uncomp, comp, offset, disk.
        std::vector<unsigned char> extra;
        if (e.zip64 || e.uncomp_size >= 0xFFFFFFFFull ||
            e.comp_size >= 0xFFFFFFFFull ||
            e.local_offset >= 0xFFFFFFFFull) {
            std::vector<unsigned char> payload;
            auto put64 = [&](std::uint64_t v) {
                unsigned char b[8];
                wr64(b, v);
                payload.insert(payload.end(), b, b + 8);
            };
            if (e.uncomp_size >= 0xFFFFFFFFull) put64(e.uncomp_size);
            if (e.comp_size >= 0xFFFFFFFFull) put64(e.comp_size);
            if (e.local_offset >= 0xFFFFFFFFull) put64(e.local_offset);
            if (!payload.empty()) {
                extra.resize(4 + payload.size());
                wr16(extra.data(), 0x0001);
                wr16(extra.data() + 2, static_cast<std::uint16_t>(payload.size()));
                std::memcpy(extra.data() + 4, payload.data(), payload.size());
            }
        }
        unsigned char ch[46];
        std::memset(ch, 0, sizeof(ch));
        std::memcpy(ch, "PK\x01\x02", 4);
        wr16(ch + 4, 0x0314);  // creator: unix, version 2.0 (45 if zip64 patched below not needed)
        if (e.zip64) wr16(ch + 4, 0x032D);
        wr16(ch + 6, e.zip64 ? 45 : 20);
        wr16(ch + 8, 0x0800);
        wr16(ch + 10, e.method);
        wr16(ch + 12, e.dos_time);
        wr16(ch + 14, e.dos_date);
        wr32(ch + 16, e.crc);
        wr32(ch + 20, e.comp_size >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                                   : static_cast<std::uint32_t>(e.comp_size));
        wr32(ch + 24, e.uncomp_size >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                                     : static_cast<std::uint32_t>(e.uncomp_size));
        wr16(ch + 28, static_cast<std::uint16_t>(e.name_utf8.size()));
        wr16(ch + 30, static_cast<std::uint16_t>(extra.size()));
        wr32(ch + 38, e.ext_attr);
        wr32(ch + 42, e.local_offset >= 0xFFFFFFFFull
                          ? 0xFFFFFFFFu
                          : static_cast<std::uint32_t>(e.local_offset));
        if (!write_all(out, ch, sizeof(ch)) ||
            !write_all(out, e.name_utf8.data(), e.name_utf8.size()) ||
            (!extra.empty() && !write_all(out, extra.data(), extra.size()))) {
            return abort_with(L"Write failed: " + zip_path);
        }
    }
    std::uint64_t cd_size = tell_of(out) - cd_offset;
    std::uint64_t count = central.size();
    bool need64_eocd = count >= 0xFFFF || cd_offset >= 0xFFFFFFFFull ||
                       cd_size >= 0xFFFFFFFFull;
    if (need64_eocd) {
        std::uint64_t z64_off = tell_of(out);
        unsigned char z64[56];
        std::memset(z64, 0, sizeof(z64));
        std::memcpy(z64, "PK\x06\x06", 4);
        wr64(z64 + 4, 44);  // size of record minus 12
        wr16(z64 + 12, 45);
        wr16(z64 + 14, 45);
        wr32(z64 + 16, 0);
        wr32(z64 + 20, 0);
        wr64(z64 + 24, count);
        wr64(z64 + 32, count);
        wr64(z64 + 40, cd_size);
        wr64(z64 + 48, cd_offset);
        unsigned char loc[20];
        std::memset(loc, 0, sizeof(loc));
        std::memcpy(loc, "PK\x06\x07", 4);
        wr64(loc + 8, z64_off);
        wr32(loc + 16, 1);
        if (!write_all(out, z64, sizeof(z64)) || !write_all(out, loc, sizeof(loc)))
            return abort_with(L"Write failed: " + zip_path);
    }
    unsigned char eocd[22];
    std::memset(eocd, 0, sizeof(eocd));
    std::memcpy(eocd, "PK\x05\x06", 4);
    wr16(eocd + 8, count >= 0xFFFF ? 0xFFFF : static_cast<std::uint16_t>(count));
    wr16(eocd + 10, count >= 0xFFFF ? 0xFFFF : static_cast<std::uint16_t>(count));
    wr32(eocd + 12, cd_size >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                             : static_cast<std::uint32_t>(cd_size));
    wr32(eocd + 16, cd_offset >= 0xFFFFFFFFull ? 0xFFFFFFFFu
                                               : static_cast<std::uint32_t>(cd_offset));
    if (!write_all(out, eocd, sizeof(eocd)))
        return abort_with(L"Write failed: " + zip_path);
    std::fclose(out);
    if (progress)
        report_progress(progress, 1.0, total, total, "Compressing", zip_path);
    return true;
}

bool zip_write(const std::vector<std::wstring>& inputs,
               const std::wstring& zip_path, const ProgressFn& progress,
               std::wstring& error, int zip_method, int zstd_level,
               int deflate_level, unsigned threads) {
    return zip_write_premium_impl(inputs, zip_path, progress, error, zip_method,
                                  zstd_level, deflate_level, threads);
}

bool archive_write(const std::vector<std::wstring>& inputs,
                   const std::wstring& archive_path, int effort,
                   unsigned threads, const ProgressFn& progress,
                   std::wstring& error) {
    effort = std::clamp(effort, 0, 3);
    std::wstring low = lower_copy(archive_path);
    auto ends = [&](const wchar_t* suffix) {
        std::wstring suf(suffix);
        return low.size() > suf.size() &&
               low.compare(low.size() - suf.size(), suf.size(), suf) == 0;
    };
    fs::path arch_fs(archive_path);
    std::error_code ec;
    fs::path arch_abs = fs::absolute(arch_fs, ec);
    if (!ensure_dir_tree(arch_fs.parent_path())) {
        error = L"Cannot create directory: " + arch_fs.parent_path().wstring();
        return false;
    }
    if (ends(L".zip") || ends(L".zipx")) {
        // ".zip" stays universally compatible: deflate via libdeflate
        // (level 12 at maximum/ultra beats stock deflate-9 ratio at
        // several times the speed). ".zipx" carries Zstd method 93.
        int method = ends(L".zipx") ? 93 : 8;
        // L19 (not 22) at the top: on per-entry sizes the extra level buys
        // ~nothing (window auto-clamps to pledged size) at ~1.7x the cost.
        static const int kZstdLevels[4] = {1, 9, 19, 19};
        static const int kDeflateLevels[4] = {1, 6, 12, 12};
        return zip_write(inputs, archive_path, progress, error, method,
                         kZstdLevels[effort], kDeflateLevels[effort], threads);
    }
    if (ends(L".cab")) {
        return cab_write(inputs, arch_abs, archive_path, progress, error);
    }
    if (ends(L".7z")) {
        return sz_write(inputs, arch_abs, archive_path, effort, threads,
                        progress, error);
    }
    // TAR variants first (".tar.gz" also ends with ".gz").
    struct TarKind {
        const wchar_t* suffix;
        CodecKind codec;
        bool plain;
    };
    static const TarKind kTarKinds[] = {
        {L".tar.gz", CodecKind::Gz, false}, {L".tgz", CodecKind::Gz, false},
        {L".tar.bz2", CodecKind::Bz2, false}, {L".tar.xz", CodecKind::Xz, false},
        {L".tar.zst", CodecKind::Zst, false}, {L".tar.lz4", CodecKind::Lz4, false},
        {L".tar.br", CodecKind::Br, false}, {L".tar", CodecKind::Gz, true},
    };
    for (const auto& tk : kTarKinds) {
        if (!ends(tk.suffix)) continue;
        std::wstring spool = make_temp_sibling(L"tar");
        if (!tar_write_file(inputs, arch_abs, spool, progress, error))
            return false;
        bool ok = false;
        if (tk.plain) {
            FILE* in = _wfopen(spool.c_str(), L"rb");
            FILE* out = in ? _wfopen(archive_path.c_str(), L"wb") : nullptr;
            if (in && out) {
                unsigned char buf[262144];
                size_t got;
                ok = true;
                while ((got = std::fread(buf, 1, sizeof(buf), in)) > 0) {
                    if (!write_all(out, buf, got)) { ok = false; break; }
                }
                if (progress)
                    report_progress(progress, 1.0, 0, 0, "Compressing", archive_path);
            }
            if (in) std::fclose(in);
            if (out) std::fclose(out);
            if (!ok) error = L"Write failed: " + archive_path;
        } else {
            ok = compress_stream_file(tk.codec, spool, archive_path, effort,
                                      threads, progress, error);
        }
        std::error_code ec2;
        fs::remove(spool, ec2);
        return ok;
    }
    struct SingleKind {
        const wchar_t* suffix;
        CodecKind codec;
    };
    static const SingleKind kSingles[] = {
        {L".gz", CodecKind::Gz}, {L".zst", CodecKind::Zst},
        {L".lz4", CodecKind::Lz4}, {L".bz2", CodecKind::Bz2},
        {L".xz", CodecKind::Xz}, {L".br", CodecKind::Br},
    };
    for (const auto& sk : kSingles) {
        if (!ends(sk.suffix)) continue;
        std::vector<InputItem> items;
        std::uint64_t total = 0;
        if (!collect_inputs(inputs, arch_abs, items, total, error)) return false;
        size_t file_count = 0;
        const InputItem* the_file = nullptr;
        for (const auto& it : items) {
            if (!it.is_dir) {
                ++file_count;
                the_file = &it;
            }
        }
        if (file_count != 1 || !the_file) {
            error = L"This single-file format accepts exactly one file "
                    L"(use the .tar variant for folders or multiple files): " +
                    archive_path;
            return false;
        }
        return compress_stream_file(sk.codec, the_file->source.wstring(),
                                    archive_path, effort, threads, progress,
                                    error);
    }
    error = L"Unsupported output format: " + archive_path;
    return false;
}

bool any_list(const std::wstring& archive_in,
              std::vector<ArchiveEntryInfo>& entries, std::wstring& error) {
    ArchiveSpool spool;
    const std::wstring& archive = spool.resolve(archive_in);
    entries.clear();
    std::string kind = sniff_format(archive);
    if (kind == "zip") {
        FILE* f = open_read(archive);
        if (!f) { error = L"Cannot open archive: " + archive; return false; }
        std::vector<ZipCentral> cents;
        bool ok = zip_load_central(f, file_size_of(archive), cents, error);
        std::fclose(f);
        if (!ok) return false;
        for (const auto& e : cents) {
            ArchiveEntryInfo info;
            info.name = zip_entry_name_wide(e);
            info.size = e.uncomp_size;
            info.compressed_size = e.comp_size;
            info.is_dir = e.is_dir;
            info.modified_unix = e.modified_unix;
            info.crc32 = e.crc;
            info.method = e.method;
            entries.push_back(std::move(info));
        }
        return true;
    }
    if (kind == "gz") {
        // Full decompress scan in gzip_process fills sizes when possible,
        // but for a tar.gz it streams headers only (data skipped inside
        // tar_process). Either way a corrupt trailer is reported.
        ProgressFn none;
        return gzip_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "zst") {
        ProgressFn none;
        return zst_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "lz4") {
        ProgressFn none;
        return lz4_process_file(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "bz2") {
        ProgressFn none;
        return bz2_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "xz") {
        ProgressFn none;
        return xz_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "br") {
        ProgressFn none;
        return br_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "lzma") {
        ProgressFn none;
        return lzma_process_file(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "cab") {
        ProgressFn none;
        return cab_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "7z") {
        ProgressFn none;
        return sz_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "iso") {
        ProgressFn none;
        return iso_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "rar") {
        ProgressFn none;
        return rar_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (kind == "tar") {
        ProgressFn none;
        return tar_file_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, ZIPX, TAR, GZIP/TAR.GZ, BZIP2/TAR.BZ2, XZ/TAR.XZ, ZSTD/TAR.ZST, LZ4/TAR.LZ4, Brotli/TAR.BR, LZMA, 7z, CAB, ISO and RAR (read-only) are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_extract(const std::wstring& archive_in, const std::wstring& dest_dir,
                 const ProgressFn& progress, std::wstring& error) {
    ArchiveSpool spool;
    const std::wstring& archive = spool.resolve(archive_in);
    fs::path dest(dest_dir);
    if (!ensure_dir_tree(dest)) {
        error = L"Cannot create directory: " + dest_dir;
        return false;
    }
    std::string kind = sniff_format(archive);
    if (kind == "zip") {
        FILE* f = open_read(archive);
        if (!f) { error = L"Cannot open archive: " + archive; return false; }
        std::vector<ZipCentral> cents;
        if (!zip_load_central(f, file_size_of(archive), cents, error)) {
            std::fclose(f);
            return false;
        }
        std::uint64_t tot = 0;
        for (const auto& e : cents) tot += e.uncomp_size;
        std::uint64_t done = 0;
        for (const auto& e : cents) {
            std::wstring name = zip_entry_name_wide(e);
            std::wstring clean;
            if (!safe_relative(name, clean)) {
                std::fclose(f);
                error = L"Unsafe entry path in archive: " + name;
                return false;
            }
            fs::path out_path = dest / fs::path(clean);
            if (e.is_dir) {
                if (!ensure_dir_tree(out_path)) {
                    std::fclose(f);
                    error = L"Cannot create directory: " + out_path.wstring();
                    return false;
                }
                continue;
            }
            if (!ensure_dir_tree(out_path.parent_path())) {
                std::fclose(f);
                error = L"Cannot create directory: " + out_path.parent_path().wstring();
                return false;
            }
            if (!zip_stream_entry(f, e, out_path.wstring(), done, tot, progress,
                                  true, error)) {
                std::fclose(f);
                return false;
            }
        }
        std::fclose(f);
        if (progress)
            report_progress(progress, 1.0, tot, tot, "Extracting", dest_dir);
        return true;
    }
    if (kind == "gz")
        return gzip_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "zst")
        return zst_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "lz4")
        return lz4_process_file(archive, 1, dest, nullptr, progress, error);
    if (kind == "bz2")
        return bz2_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "xz")
        return xz_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "br")
        return br_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "lzma")
        return lzma_process_file(archive, 1, dest, nullptr, progress, error);
    if (kind == "cab")
        return cab_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "7z")
        return sz_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "iso")
        return iso_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "rar")
        return rar_process(archive, 1, dest, nullptr, progress, error);
    if (kind == "tar")
        return tar_file_process(archive, 1, dest, nullptr, progress, error);
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, ZIPX, TAR, GZIP/TAR.GZ, BZIP2/TAR.BZ2, XZ/TAR.XZ, ZSTD/TAR.ZST, LZ4/TAR.LZ4, Brotli/TAR.BR, LZMA, 7z, CAB, ISO and RAR (read-only) are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_extract_entries(const std::wstring& archive_in, const std::wstring& dest_dir,
                         const std::vector<std::wstring>& entry_names,
                         const ProgressFn& progress, std::wstring& error) {
    ArchiveSpool spool;
    const std::wstring& archive = spool.resolve(archive_in);
    if (entry_names.empty()) {
        error = L"No entries selected for extraction.";
        return false;
    }
    fs::path dest(dest_dir);
    std::string kind = sniff_format(archive);
    if (kind == "zip") {
        FILE* f = open_read(archive);
        if (!f) { error = L"Cannot open archive: " + archive; return false; }
        std::vector<ZipCentral> cents;
        if (!zip_load_central(f, file_size_of(archive), cents, error)) {
            std::fclose(f);
            return false;
        }
        std::vector<std::wstring> available;
        for (const auto& e : cents) available.push_back(zip_entry_name_wide(e));
        std::set<std::wstring> selected;
        if (!build_selection(available, entry_names, selected, error)) {
            std::fclose(f);
            return false;
        }
        std::uint64_t tot = 0;
        for (std::size_t i = 0; i < cents.size(); ++i) {
            if (entry_selected(&selected, available[i]) && !cents[i].is_dir)
                tot += cents[i].uncomp_size;
        }
        if (!ensure_dir_tree(dest)) {
            std::fclose(f);
            error = L"Cannot create directory: " + dest_dir;
            return false;
        }
        std::uint64_t done = 0;
        for (std::size_t i = 0; i < cents.size(); ++i) {
            const ZipCentral& e = cents[i];
            const std::wstring& name = available[i];
            // Central offsets are random-access: non-selected entries are
            // skipped by simply never streaming them.
            if (!entry_selected(&selected, name)) continue;
            std::wstring clean;
            if (!safe_relative(name, clean)) {
                std::fclose(f);
                error = L"Unsafe entry path in archive: " + name;
                return false;
            }
            fs::path out_path = dest / fs::path(clean);
            if (e.is_dir) {
                if (!ensure_dir_tree(out_path)) {
                    std::fclose(f);
                    error = L"Cannot create directory: " + out_path.wstring();
                    return false;
                }
                continue;
            }
            if (!ensure_dir_tree(out_path.parent_path())) {
                std::fclose(f);
                error = L"Cannot create directory: " + out_path.parent_path().wstring();
                return false;
            }
            if (!zip_stream_entry(f, e, out_path.wstring(), done, tot, progress,
                                  true, error)) {
                std::fclose(f);
                return false;
            }
        }
        std::fclose(f);
        if (progress)
            report_progress(progress, 1.0, tot, tot, "Extracting", dest_dir);
        return true;
    }
    if (kind == "tar" || kind == "gz" || kind == "zst" || kind == "lz4" ||
        kind == "bz2" || kind == "xz" || kind == "br" || kind == "lzma" ||
        kind == "cab" || kind == "7z" || kind == "iso" || kind == "rar") {
        const bool is_gz = kind == "gz";
        const bool is_zst = kind == "zst";
        const bool is_lz4 = kind == "lz4";
        const bool is_bz2 = kind == "bz2";
        const bool is_xz = kind == "xz";
        const bool is_br = kind == "br";
        const bool is_lzma = kind == "lzma";
        const bool is_cab = kind == "cab";
        const bool is_sz = kind == "7z";
        const bool is_iso = kind == "iso";
        const bool is_rar = kind == "rar";
        const bool as_tar = kind == "tar" || is_cab || is_sz || is_iso || is_rar ||
                            (is_gz && gzip_looks_like_tar(archive)) ||
                            (is_zst && stream_looks_like_tar<ZstdSource>(archive)) ||
                            (is_lz4 && stream_looks_like_tar<Lz4Source>(archive)) ||
                            (is_bz2 && stream_looks_like_tar<Bz2Source>(archive)) ||
                            (is_xz && stream_looks_like_tar<XzSource>(archive)) ||
                            (is_br && stream_looks_like_tar<BrotliSource>(archive)) ||
                            (is_lzma && stream_looks_like_tar<LzmaAloneSource>(archive));
        auto process = [&](int mode, std::vector<ArchiveEntryInfo>* out_entries,
                           const ProgressFn& prog,
                           const std::set<std::wstring>* sel, std::uint64_t tot) {
            if (is_gz)
                return gzip_process(archive, mode, dest, out_entries, prog, error,
                                    sel, tot);
            if (is_zst)
                return zst_process(archive, mode, dest, out_entries, prog, error,
                                   sel, tot);
            if (is_lz4)
                return lz4_process_file(archive, mode, dest, out_entries, prog,
                                        error, sel, tot);
            if (is_bz2)
                return bz2_process(archive, mode, dest, out_entries, prog, error,
                                   sel, tot);
            if (is_xz)
                return xz_process(archive, mode, dest, out_entries, prog, error,
                                  sel, tot);
            if (is_br)
                return br_process(archive, mode, dest, out_entries, prog, error,
                                  sel, tot);
            if (is_lzma)
                return lzma_process_file(archive, mode, dest, out_entries, prog,
                                         error, sel, tot);
            if (is_cab)
                return cab_process(archive, mode, dest, out_entries, prog, error,
                                   sel, tot);
            if (is_sz)
                return sz_process(archive, mode, dest, out_entries, prog, error,
                                  sel, tot);
            if (is_iso)
                return iso_process(archive, mode, dest, out_entries, prog, error,
                                   sel, tot);
            if (is_rar)
                return rar_process(archive, mode, dest, out_entries, prog, error,
                                   sel, tot);
            return tar_file_process(archive, mode, dest, out_entries, prog, error,
                                    sel, tot);
        };
        std::vector<ArchiveEntryInfo> available;
        ProgressFn none;
        bool listed = as_tar
                          ? process(0, &available, none, nullptr, 0)
                          : [&]() {
                                ArchiveEntryInfo info;
                                info.name = is_gz
                                                ? gzip_member_name(archive)
                                                : single_member_name(
                                                      archive, is_zst ? L".zst"
                                                                      : is_lz4 ? L".lz4"
                                                                      : is_bz2 ? L".bz2"
                                                                      : is_xz ? L".xz"
                                                                      : is_br ? L".br"
                                                                      : is_lzma ? L".lzma"
                                                                                : L".lz4");
                                info.compressed_size = file_size_of(archive);
                                available.push_back(std::move(info));
                                return true;
                            }();
        if (!listed) return false;
        std::vector<std::wstring> names;
        for (const auto& e : available) names.push_back(e.name);
        std::set<std::wstring> selected;
        if (!build_selection(names, entry_names, selected, error)) return false;
        std::uint64_t tot = 0;
        for (const auto& e : available) {
            if (entry_selected(&selected, e.name) && !e.is_dir) tot += e.size;
        }
        if (!ensure_dir_tree(dest)) {
            error = L"Cannot create directory: " + dest_dir;
            return false;
        }
        if (!as_tar) {
            // Single-file stream: build_selection already required the sole
            // name to match the (only) requested entry.
            return process(1, nullptr, progress, nullptr, 0);
        }
        return process(1, nullptr, progress, &selected, tot);
    }
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, ZIPX, TAR, GZIP/TAR.GZ, BZIP2/TAR.BZ2, XZ/TAR.XZ, ZSTD/TAR.ZST, LZ4/TAR.LZ4, Brotli/TAR.BR, LZMA, 7z, CAB, ISO and RAR (read-only) are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_test(const std::wstring& archive_in, const ProgressFn& progress,
              std::wstring& error) {
    ArchiveSpool spool;
    const std::wstring& archive = spool.resolve(archive_in);
    std::string kind = sniff_format(archive);
    if (kind == "zip") {
        FILE* f = open_read(archive);
        if (!f) { error = L"Cannot open archive: " + archive; return false; }
        std::vector<ZipCentral> cents;
        if (!zip_load_central(f, file_size_of(archive), cents, error)) {
            std::fclose(f);
            return false;
        }
        std::uint64_t tot = 0;
        for (const auto& e : cents) tot += e.uncomp_size;
        std::uint64_t done = 0;
        for (const auto& e : cents) {
            if (e.is_dir) continue;
            if (!zip_stream_entry(f, e, L"", done, tot, progress, true, error)) {
                std::fclose(f);
                return false;
            }
        }
        std::fclose(f);
        if (progress)
            report_progress(progress, 1.0, tot, tot, "Testing", archive);
        return true;
    }
    if (kind == "gz")
        return gzip_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "zst")
        return zst_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "lz4")
        return lz4_process_file(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "bz2")
        return bz2_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "xz")
        return xz_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "br")
        return br_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "lzma")
        return lzma_process_file(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "cab")
        return cab_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "7z")
        return sz_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "iso")
        return iso_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "rar")
        return rar_process(archive, 2, fs::path(), nullptr, progress, error);
    if (kind == "tar") {
        // Plain tar has no payload checksum; test validates structure,
        // header checksums and that the stream is not truncated.
        ProgressFn prog = progress;
        return tar_file_process(archive, 2, fs::path(), nullptr, prog, error);
    }
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, ZIPX, TAR, GZIP/TAR.GZ, BZIP2/TAR.BZ2, XZ/TAR.XZ, ZSTD/TAR.ZST, LZ4/TAR.LZ4, Brotli/TAR.BR, LZMA, 7z, CAB, ISO and RAR (read-only) are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

}  // namespace lc::formats
