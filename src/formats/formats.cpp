// SPDX-License-Identifier: MIT
// Foreign-format interop: ZIP (store/deflate, ZIP64) read/write, TAR
// (ustar/GNU-longname/PAX), single-file GZIP and TAR.GZ, all streaming over
// the vendored zlib. 7z/RAR reading via libarchive was spiked and skipped
// (no headers/static library available; see README-formats.md) — those
// kinds return a clean unsupported-format error. Never shells out.
#include "formats.h"

#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../../third_party/zlib/zlib.h"
#include "../../third_party/zstd/lib/zstd.h"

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
    if (e.method != 0 && e.method != 8) {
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
    std::uint64_t remaining_comp = e.comp_size;
    std::uint64_t produced = 0;
    uLong crc = crc32(0L, Z_NULL, 0);
    unsigned char inbuf[65536];
    unsigned char outbuf[65536];
    z_stream zs{};
    bool inflate_init = false;
    if (e.method == 8) {
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
            return fail(L"ZIP decompression init failed.");
        inflate_init = true;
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
            crc = crc32(crc, inbuf, static_cast<uInt>(got));
            produced += got;
            if (out && !write_all(out, inbuf, got)) {
                ok = false; msg = L"Write failed: " + out_path; break;
            }
            done_counter += got;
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
                    crc = crc32(crc, outbuf, static_cast<uInt>(have));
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
                return fail(L"Cancelled.");
            }
        }
        if (e.method == 8 && zs.total_out > 0 && remaining_comp == 0) {
            // Ensure stream end was reached; drain check happens below.
        }
    }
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
                crc = crc32(crc, outbuf, static_cast<uInt>(have));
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

    // ISO9660: "CD001" at offset 32769.
    {
        FILE* f2 = open_read(path);
        if (f2) {
            unsigned char sig[5];
            bool ok = read_at(32769, sig, sizeof(sig));
            // read_at uses `f` which is closed; redo with f2.
            ok = read_exact_at(f2, 32769, sig, sizeof(sig));
            std::fclose(f2);
            if (ok && std::memcmp(sig, "CD001", 5) == 0) return "iso";
        }
    }
    if (hn >= 512) {
        if (std::memcmp(head + 257, "ustar", 5) == 0) return "tar";
        if (tar_looks_like_header(head)) return "tar";
    }
    return {};
}

bool zip_write(const std::vector<std::wstring>& inputs,
               const std::wstring& zip_path, const ProgressFn& progress,
               std::wstring& error) {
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
        std::uint16_t method = (is_dir || uncomp == 0) ? 0 : 8;
        std::uint16_t dos_time = 0, dos_date = 0x0021;
        if (item.has_mtime) dos_datetime(&item.mtime, dos_date, dos_time);

        // Local header (placeholder sizes; seek-back fills them).
        unsigned char lh[30];
        std::memset(lh, 0, sizeof(lh));
        std::memcpy(lh, "PK\x03\x04", 4);
        std::uint16_t version_needed = need64_local ? 45 : 20;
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

        uLong crc = crc32(0L, Z_NULL, 0);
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
            bool ok = true;
            std::wstring failmsg;
            unsigned char compbuf[65536];
            for (;;) {
                size_t got = std::fread(buf, 1, sizeof(buf), in);
                bool last = std::feof(in) != 0;
                if (got > 0) crc = crc32(crc, buf, static_cast<uInt>(got));
                if (method == 0) {
                    if (got > 0 && !write_all(out, buf, got)) {
                        ok = false; failmsg = L"Write failed: " + zip_path; break;
                    }
                    comp_size += got;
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

bool any_list(const std::wstring& archive,
              std::vector<ArchiveEntryInfo>& entries, std::wstring& error) {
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
    if (kind == "tar") {
        ProgressFn none;
        return tar_file_process(archive, 0, fs::path(), &entries, none, error);
    }
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, TAR, GZIP/TAR.GZ, ZSTD/TAR.ZST and LZ4/TAR.LZ4 are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_extract(const std::wstring& archive, const std::wstring& dest_dir,
                 const ProgressFn& progress, std::wstring& error) {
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
    if (kind == "tar")
        return tar_file_process(archive, 1, dest, nullptr, progress, error);
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, TAR, GZIP/TAR.GZ, ZSTD/TAR.ZST and LZ4/TAR.LZ4 are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_extract_entries(const std::wstring& archive, const std::wstring& dest_dir,
                         const std::vector<std::wstring>& entry_names,
                         const ProgressFn& progress, std::wstring& error) {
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
    if (kind == "tar" || kind == "gz" || kind == "zst" || kind == "lz4") {
        const bool is_gz = kind == "gz";
        const bool is_zst = kind == "zst";
        const bool is_lz4 = kind == "lz4";
        const bool as_tar = kind == "tar" ||
                            (is_gz && gzip_looks_like_tar(archive)) ||
                            (is_zst && stream_looks_like_tar<ZstdSource>(archive)) ||
                            (is_lz4 && stream_looks_like_tar<Lz4Source>(archive));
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
                L" (only ZIP, TAR, GZIP/TAR.GZ, ZSTD/TAR.ZST and LZ4/TAR.LZ4 are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

bool any_test(const std::wstring& archive, const ProgressFn& progress,
              std::wstring& error) {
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
    if (kind == "tar") {
        // Plain tar has no payload checksum; test validates structure,
        // header checksums and that the stream is not truncated.
        ProgressFn prog = progress;
        return tar_file_process(archive, 2, fs::path(), nullptr, prog, error);
    }
    if (!kind.empty()) {
        error = unsupported_error(kind) +
                L" (only ZIP, TAR, GZIP/TAR.GZ, ZSTD/TAR.ZST and LZ4/TAR.LZ4 are supported).";
        return false;
    }
    error = L"Unknown or unsupported archive format.";
    return false;
}

}  // namespace lc::formats
