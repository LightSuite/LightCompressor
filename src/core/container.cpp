// SPDX-License-Identifier: MIT
// .lcp native container v1 (docs/formats-and-virtual-drive.md section 1).
//
// Layout (all integers little-endian, all sizes u64 unless noted):
//   Header  : "LCPVOL01" u32 version=3, u32 header_size=40, u32 profile_id,
//             u32 flags, u64 reserved, u64 reserved
//   Chunks  : independent payloads; each is [delta?] -> codec, sizes and
//             checksums live in the index. No per-chunk on-disk header.
//   Index   : u32 file_count; per file {u32 name_len, name(UTF-8, '/'
//             separators), u64 size, u8 is_dir, u8 content_class,
//             u64 xxh64}; u32 chunk_count; per chunk {u64 offset,
//             u64 packed_size, u64 unpacked_size, u8 codec, u8 filter,
//             u16 reserved, u64 xxh64(unpacked), u32 slice_count;
//             per slice {u32 file_index, u64 file_offset, u64 length}}
//   Footer  : "LCPEND01" u64 index_offset, u64 index_size,
//             u64 total_unpacked, u64 xxh64(index), u32 version,
//             u32 file_count, u64 chunk_count   (56 bytes total)
//
// Codecs per chunk: 0=Store, 1=Zstd, 2=Lzma2 (first packed byte is the
// LZMA2 properties byte). Filter: 0=none, 1=byte-delta (distance from
// the chunk record's u16 field, 1 in v2 archives), 2=BCJ-x86. Delta and
// BCJ are applied before the codec when the profile/class allows.
// Format v3 = delta distance plumbed through the formerly-reserved u16;
// v2 archives remain readable (distance 1).
//
// Integrity: per-chunk XXH64 over the original (pre-filter) payload is
// the gate for extract/test; per-file XXH64 is computed during the
// sequential producer pass and stored in the index. Corrupt or
// truncated archives fail cleanly with an error string, never crash.
#include "container.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "../../third_party/lzma-sdk/C/Alloc.h"
#include "../../third_party/lzma-sdk/C/Lzma2Dec.h"
#include "../../third_party/lzma-sdk/C/Lzma2Enc.h"
#include "../../third_party/fast-lzma2/fast-lzma2.h"
#include "../../third_party/xxhash/xxhash.h"
#include "../../third_party/zstd/lib/zstd.h"
#include "../formats/formats.h"
#include "../platform/fileio.h"
#include "../platform/thread_pool.h"
#include "block_choose.h"
#include "chunk_plan.h"

namespace lc::core {
namespace {

namespace plat = lc::platform;

constexpr char kVolumeMagic[8] = {'L', 'C', 'P', 'V', 'O', 'L', '0', '1'};
constexpr char kFooterMagic[8] = {'L', 'C', 'P', 'E', 'N', 'D', '0', '1'};
// v2: per-file modified_unix in the index file table (v1 archives are
// rejected cleanly as unsupported version).
constexpr std::uint32_t kFormatVersion = 3;
constexpr std::size_t kHeaderSize = 40;
constexpr std::size_t kFooterSize = 56;

constexpr std::uint8_t kCodecStore = 0;
constexpr std::uint8_t kCodecZstd = 1;
constexpr std::uint8_t kCodecLzma2 = 2;
constexpr std::uint8_t kFilterNone = 0;
constexpr std::uint8_t kFilterDelta1 = 1;
constexpr std::uint8_t kFilterBcjX86 = 2;

// ---- little-endian writers/readers --------------------------------------

struct ByteWriter {
    std::vector<std::uint8_t> buf;
    void u8(std::uint8_t v) { buf.push_back(v); }
    void u16(std::uint16_t v) {
        buf.push_back(static_cast<std::uint8_t>(v));
        buf.push_back(static_cast<std::uint8_t>(v >> 8));
    }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) buf.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    }
    void magic(const char* m) { bytes(m, 8); }
};

struct Cursor {
    const std::uint8_t* p = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;
    bool ok = true;
    std::uint8_t u8() {
        if (pos + 1 > size) { ok = false; return 0; }
        return p[pos++];
    }
    std::uint16_t u16() {
        std::uint16_t v = 0;
        for (int i = 0; i < 2; ++i) v |= static_cast<std::uint16_t>(u8()) << (8 * i);
        return v;
    }
    std::uint32_t u32() {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(u8()) << (8 * i);
        return v;
    }
    std::uint64_t u64() {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(u8()) << (8 * i);
        return v;
    }
    std::string str(std::size_t n) {
        if (pos + n > size) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + pos), n);
        pos += n;
        return s;
    }
};

// ---- index model ----------------------------------------------------------

struct StoredFile {
    std::wstring name;  // wide, '/' separators
    std::uint64_t size = 0;
    bool is_dir = false;
    std::uint8_t content_class = 0;
    std::uint64_t xxh64 = 0;
    std::int64_t modified_unix = 0;
};

struct StoredChunk {
    std::uint64_t offset = 0;
    std::uint64_t packed_size = 0;
    std::uint64_t unpacked_size = 0;
    std::uint8_t codec = kCodecStore;
    std::uint8_t filter = kFilterNone;
    std::uint16_t delta_dist = 1;  // distance when filter == kFilterDelta1
    std::uint64_t xxh64 = 0;  // over original payload
    std::vector<ChunkSlice> slices;
};

struct ArchiveIndex {
    std::vector<StoredFile> files;
    std::vector<StoredChunk> chunks;
    std::uint64_t total_unpacked = 0;
};

bool valid_stored_name(const std::wstring& rel) {
    if (rel.empty()) return false;
    if (rel[0] == L'/' || rel[0] == L'\\') return false;
    if (rel.size() >= 2 && rel[1] == L':') return false;  // drive-absolute
    std::size_t start = 0;
    while (start <= rel.size()) {
        std::size_t slash = rel.find_first_of(L"/\\", start);
        std::wstring comp = rel.substr(start, slash == std::wstring::npos
                                                  ? std::wstring::npos
                                                  : slash - start);
        if (comp == L"..") return false;
        if (comp.find(L':') != std::wstring::npos) return false;
        if (comp.find(L'\0') != std::wstring::npos) return false;
        if (slash == std::wstring::npos) break;
        start = slash + 1;
    }
    return true;
}

// Parse header+footer+index of a .lcp file. Clean error on any inconsistency.
bool parse_index(const std::wstring& path, ArchiveIndex& idx, std::wstring& error) {
    auto corrupt = [&error](const wchar_t* what) {
        error = std::wstring(L"corrupt archive: ") + what;
        return false;
    };
    if (!plat::path_is_file(path)) {
        error = L"archive not found: " + path;
        return false;
    }
    const std::uint64_t fsize = plat::file_size_of(path);
    if (fsize < kHeaderSize + kFooterSize) return corrupt(L"file too small");

    std::vector<std::uint8_t> head(kHeaderSize);
    if (!plat::read_at(path, 0, head.data(), head.size())) return corrupt(L"cannot read header");
    if (std::memcmp(head.data(), kVolumeMagic, 8) != 0) return corrupt(L"bad volume magic");
    Cursor hc{head.data(), head.size(), 8};
    const std::uint32_t version = hc.u32();
    const std::uint32_t hsize = hc.u32();
    if (!hc.ok || (version != 2 && version != kFormatVersion) || hsize != kHeaderSize)
        return corrupt(L"unsupported header version");

    std::vector<std::uint8_t> foot(kFooterSize);
    if (!plat::read_at(path, fsize - kFooterSize, foot.data(), foot.size()))
        return corrupt(L"cannot read footer");
    if (std::memcmp(foot.data(), kFooterMagic, 8) != 0) return corrupt(L"bad footer magic");
    Cursor fc{foot.data(), foot.size(), 8};
    const std::uint64_t index_off = fc.u64();
    const std::uint64_t index_len = fc.u64();
    const std::uint64_t total_unpacked = fc.u64();
    const std::uint64_t index_xxh = fc.u64();
    const std::uint32_t fversion = fc.u32();
    const std::uint32_t footer_files = fc.u32();
    const std::uint64_t footer_chunks = fc.u64();
    if (!fc.ok || (fversion != 2 && fversion != kFormatVersion))
        return corrupt(L"unsupported footer version");
    if (index_off < kHeaderSize || index_len == 0 ||
        index_off + index_len != fsize - kFooterSize)
        return corrupt(L"index bounds out of range (truncated archive?)");
    if (index_len > (64ull << 20) * 4) return corrupt(L"index implausibly large");

    std::vector<std::uint8_t> index_buf(static_cast<std::size_t>(index_len));
    if (!plat::read_at(path, index_off, index_buf.data(), index_buf.size()))
        return corrupt(L"cannot read index");
    if (XXH64(index_buf.data(), index_buf.size(), 0) != index_xxh)
        return corrupt(L"index checksum mismatch");

    Cursor c{index_buf.data(), index_buf.size(), 0};
    const std::uint32_t file_count = c.u32();
    if (!c.ok || file_count != footer_files) return corrupt(L"file count mismatch");
    if (file_count > 4000000u) return corrupt(L"implausible file count");
    idx.files.reserve(file_count);
    for (std::uint32_t i = 0; i < file_count; ++i) {
        const std::uint32_t nlen = c.u32();
        std::string name = c.str(nlen);
        StoredFile f;
        f.size = c.u64();
        f.is_dir = c.u8() != 0;
        f.content_class = c.u8();
        f.xxh64 = c.u64();
        f.modified_unix = static_cast<std::int64_t>(c.u64());
        if (!c.ok) return corrupt(L"truncated file table");
        f.name = plat::utf8_to_wide(name);
        if (!valid_stored_name(f.name)) return corrupt(L"unsafe entry name");
        if (f.is_dir && f.size != 0) return corrupt(L"directory with nonzero size");
        idx.files.push_back(std::move(f));
    }
    const std::uint32_t chunk_count = c.u32();
    if (!c.ok || chunk_count != footer_chunks) return corrupt(L"chunk count mismatch");
    if (chunk_count > 16000000u) return corrupt(L"implausible chunk count");
    idx.chunks.reserve(chunk_count);
    std::vector<std::uint64_t> file_slice_total(idx.files.size(), 0);
    std::uint64_t unpacked_sum = 0;
    for (std::uint32_t i = 0; i < chunk_count; ++i) {
        StoredChunk ch;
        ch.offset = c.u64();
        ch.packed_size = c.u64();
        ch.unpacked_size = c.u64();
        ch.codec = c.u8();
        ch.filter = c.u8();
        ch.delta_dist = c.u16();
        ch.xxh64 = c.u64();
        const std::uint32_t slice_count = c.u32();
        if (!c.ok) return corrupt(L"truncated chunk table");
        if (ch.codec > kCodecLzma2 || ch.filter > kFilterBcjX86)
            return corrupt(L"unknown chunk codec/filter");
        if (version == 2) {
            ch.delta_dist = 1;  // v2: reserved held no distance (dist-1 only)
        } else if (ch.filter == kFilterDelta1) {
            if (ch.delta_dist != 1 && ch.delta_dist != 2 && ch.delta_dist != 3 &&
                ch.delta_dist != 4 && ch.delta_dist != 8)
                return corrupt(L"invalid delta distance in chunk record");
        } else {
            ch.delta_dist = 1;
        }
        if (ch.offset < kHeaderSize || ch.packed_size > fsize ||
            ch.offset + ch.packed_size > index_off)
            return corrupt(L"chunk bounds out of range (truncated archive?)");
        if (slice_count > 1000000u) return corrupt(L"implausible slice count");
        std::uint64_t slice_sum = 0;
        for (std::uint32_t s = 0; s < slice_count; ++s) {
            ChunkSlice sl;
            sl.file_index = c.u32();
            sl.file_offset = c.u64();
            sl.length = c.u64();
            if (!c.ok) return corrupt(L"truncated slice table");
            if (sl.file_index >= idx.files.size()) return corrupt(L"slice file index out of range");
            if (idx.files[sl.file_index].is_dir) return corrupt(L"slice targets a directory");
            if (sl.file_offset + sl.length < sl.file_offset ||
                sl.file_offset + sl.length > idx.files[sl.file_index].size)
                return corrupt(L"slice exceeds file size");
            slice_sum += sl.length;
            file_slice_total[sl.file_index] += sl.length;
            ch.slices.push_back(sl);
        }
        if (slice_sum != ch.unpacked_size) return corrupt(L"chunk slice sum mismatch");
        unpacked_sum += ch.unpacked_size;
        idx.chunks.push_back(std::move(ch));
    }
    if (!c.ok || c.pos != c.size) return corrupt(L"trailing bytes in index");
    if (unpacked_sum != total_unpacked) return corrupt(L"total size mismatch");
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        if (!idx.files[i].is_dir && file_slice_total[i] != idx.files[i].size)
            return corrupt(L"file slice coverage mismatch");
    }
    idx.total_unpacked = total_unpacked;
    return true;
}

// ---- filters --------------------------------------------------------------

void delta_encode(std::uint8_t* data, std::size_t n, std::size_t dist = 1) {
    if (dist == 0) dist = 1;
    for (std::size_t i = n; i-- > dist;)
        data[i] = static_cast<std::uint8_t>(data[i] - data[i - dist]);
}
void delta_decode(std::uint8_t* data, std::size_t n, std::size_t dist = 1) {
    if (dist == 0) dist = 1;
    for (std::size_t i = dist; i < n; ++i)
        data[i] = static_cast<std::uint8_t>(data[i] + data[i - dist]);
}

// Pick the delta distance whose transformed sample has the lowest
// entropy (16-bit stereo PCM wants 4, mono 2, float maybe none).
// Returns 0 when no distance beats the raw sample by a clear margin.
int pick_delta_dist(const std::uint8_t* p, std::size_t n) {
    if (n < 4096) return 1;
    const double raw_h = shannon_entropy(p, n);
    std::vector<std::uint8_t> scratch(p, p + n);
    int best = 1;
    double best_h = 0.0;
    bool have_best = false;
    for (int dist : {1, 2, 3, 4, 8}) {
        std::copy(p, p + n, scratch.begin());
        delta_encode(scratch.data(), n, static_cast<std::size_t>(dist));
        const double h = shannon_entropy(scratch.data(), n);
        if (!have_best || h < best_h) {
            best = dist;
            best_h = h;
            have_best = true;
        }
    }
    if (best_h >= raw_h - 0.02) return 0;  // delta does not help here
    return best;
}

// x86 BCJ (E8/E9 call/jump relative-to-absolute) from the vendored LZMA
// SDK Bra86 converters (already linked for foreign formats). Chunk-local
// pc=0/state=0 on both sides keeps encode/decode exact inverses.
extern "C" Byte* z7_BranchConvSt_X86_Enc(Byte* data, SizeT size, UInt32 pc, UInt32* state);
extern "C" Byte* z7_BranchConvSt_X86_Dec(Byte* data, SizeT size, UInt32 pc, UInt32* state);

void bcj_encode86(std::vector<std::uint8_t>& d) {
    if (d.empty()) return;
    UInt32 state = 0;
    z7_BranchConvSt_X86_Enc(d.data(), d.size(), 0, &state);
}
void bcj_decode86(std::vector<std::uint8_t>& d) {
    if (d.empty()) return;
    UInt32 state = 0;
    z7_BranchConvSt_X86_Dec(d.data(), d.size(), 0, &state);
}

// ---- codecs -----------------------------------------------------------------

std::vector<std::uint8_t> zstd_compress(const std::vector<std::uint8_t>& in, const ProfileConfig& cfg) {
    std::vector<std::uint8_t> out;
    // One CCtx per worker thread, reused: creation at high levels is
    // level-priced and repeated per chunk dominated small-chunk paths.
    thread_local ZSTD_CCtx* cctx = ZSTD_createCCtx();
    if (!cctx) return out;
    ZSTD_CCtx_reset(cctx, ZSTD_reset_session_only);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, cfg.zstd_level);
    if (cfg.zstd_window_bytes > 0) {
        unsigned wl = 10;
        std::uint64_t w = cfg.zstd_window_bytes;
        while ((1ull << wl) < w && wl < 27) ++wl;
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, static_cast<int>(wl));
    }
    const std::size_t cap = ZSTD_compressBound(in.size());
    out.resize(cap);
    const std::size_t r = ZSTD_compress2(cctx, out.data(), cap, in.data(), in.size());
    if (ZSTD_isError(r)) return {};
    out.resize(r);
    return out;
}

bool zstd_decompress(const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst,
                     std::size_t dst_len) {
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (!dctx) return false;
    const std::size_t r = ZSTD_decompressDCtx(dctx, dst, dst_len, src, src_len);
    ZSTD_freeDCtx(dctx);
    return !ZSTD_isError(r) && r == dst_len;
}

// Cap concurrent LZMA2 encoders by the profile memory budget
// (encoder working set is roughly 10x dictionary size).
struct LzmaGate {
    std::mutex m;
    std::condition_variable cv;
    unsigned active = 0;
    unsigned limit = 1;
    bool acquire() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [this]() { return active < limit; });
        ++active;
        return true;
    }
    void release() {
        {
            std::lock_guard<std::mutex> lk(m);
            if (active > 0) --active;
        }
        cv.notify_all();
    }
};

// LZMA2 encode via FAST-LZMA2 (vendored, BSD-3): multithreaded radix
// match finder, standard LZMA2 chunk stream out (SDK Lzma2Dec reads it
// unchanged — verified). Built with NO_XXHASH + omitProperties so the
// stream starts directly with chunk headers; we prepend the dict prop
// byte ourselves, keeping the packed framing (prop || chunks) identical
// to the old SDK-encoder output.
std::vector<std::uint8_t> lzma2_compress(const std::vector<std::uint8_t>& in,
                                         const ProfileConfig& cfg, unsigned dict_override) {
    std::vector<std::uint8_t> packed;
    const int level = cfg.fl2_level ? cfg.fl2_level : (cfg.lzma_extreme ? 10 : 8);
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    unsigned threads = cfg.fl2_threads ? cfg.fl2_threads : std::max(1u, hw / 2);
    threads = std::max(1u, std::min(threads, hw));
    FL2_CCtx* cctx = FL2_createCCtxMt(threads);
    if (!cctx) return packed;
    FL2_CCtx_setParameter(cctx, FL2_p_omitProperties, 1);
    FL2_CCtx_setParameter(cctx, FL2_p_compressionLevel, static_cast<size_t>(level));
    if (cfg.fl2_high)
        FL2_CCtx_setParameter(cctx, FL2_p_highCompression, 1);
    std::uint64_t dict = cfg.lzma_dict_bytes ? cfg.lzma_dict_bytes : (1ull << 24);
    if (dict_override > 0) dict = dict_override;
    dict = std::clamp<std::uint64_t>(dict, 1ull << 12, 1ull << 30);
    FL2_CCtx_setParameter(cctx, FL2_p_dictionarySize, static_cast<size_t>(dict));
    // Chunks are independent units (the .lcp index is the reset
    // boundary); periodic in-stream dict resets only cost ratio here.
    FL2_CCtx_setParameter(cctx, FL2_p_resetInterval, 0);
    const unsigned char prop = FL2_getCCtxDictProp(cctx);
    const std::size_t cap = FL2_compressBound(in.size());
    packed.resize(cap + 1);
    packed[0] = prop;
    // Level 0: keep the parameters set above (a positive level would
    // re-apply the preset table and discard dict/highCompression).
    const std::size_t r = FL2_compressCCtx(cctx, packed.data() + 1, cap, in.data(),
                                           in.size(), 0);
    FL2_freeCCtx(cctx);
    if (FL2_isError(r)) return {};
    packed.resize(r + 1);
    return packed;
}

bool lzma2_decompress(const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst,
                      std::size_t dst_len) {
    if (src_len == 0) return false;
    SizeT dest_len = dst_len;
    SizeT src_used = src_len - 1;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    const SRes r = Lzma2Decode(dst, &dest_len, src + 1, &src_used, src[0], LZMA_FINISH_ANY,
                               &status, &g_Alloc);
    return r == SZ_OK && dest_len == dst_len;
}

struct ChunkResult {
    std::uint8_t codec = kCodecStore;
    std::uint8_t filter = kFilterNone;
    std::uint16_t delta_dist = 1;
    std::vector<std::uint8_t> packed;
};

// Per-chunk encode, fixed codec by profile class (no trial races):
// Maximum/Ultra encode LZMA2-class chunks directly with FAST-LZMA2;
// Fast/Default and sub-1 MiB chunks use zstd. Delta pre-filter for
// AudioSamples and BCJ-x86 for Executable-dominant chunks when the
// profile allows them (both chunk-local and reversed on decode).
ChunkResult encode_chunk(const std::vector<std::uint8_t>& payload, ContentClass dominant,
                         const ProfileConfig& cfg, bool exe_magic, LzmaGate& gate) {
    ChunkResult res;
    const std::size_t sample_n =
        static_cast<std::size_t>(std::min<std::uint64_t>(payload.size(), cfg.sample_bytes));
    SampleStats stats = analyze_sample(payload.data(), sample_n, exe_magic);
    BlockDecision decision =
        choose_block(cfg, dominant, payload.size(), stats);
    // The chooser's entropy-based Store is only a heuristic: a chunk
    // that starts with random bytes may still contain long compressible
    // runs later. Only the Store profile, empty chunks, and
    // AlreadyCompressed-dominant chunks skip the zstd trial outright;
    // otherwise zstd is tried and kept only when it actually shrinks.
    const bool force_store = payload.empty() || dominant == ContentClass::AlreadyCompressed ||
                             (cfg.zstd_level == 0 && !cfg.allow_lzma);
    if (decision.algorithm == Algorithm::Store && force_store) {
        res.codec = kCodecStore;
        res.packed = payload;
        return res;
    }
    std::vector<std::uint8_t> transformed = payload;
    if (decision.apply_delta && transformed.size() > 1) {
        const int dist = pick_delta_dist(transformed.data(), sample_n);
        if (dist > 0) {
            delta_encode(transformed.data(), transformed.size(),
                         static_cast<std::size_t>(dist));
            res.filter = kFilterDelta1;
            res.delta_dist = static_cast<std::uint16_t>(dist);
        }
    }
    if (decision.apply_bcj_x86 && cfg.allow_bcj_x86 && res.filter == kFilterNone &&
        transformed.size() >= 64) {
        // Entropy guard: BCJ must not raise sample entropy (protects
        // non-code data that merely lands in an Executable chunk).
        const std::size_t sn =
            static_cast<std::size_t>(std::min<std::uint64_t>(transformed.size(), sample_n));
        std::vector<std::uint8_t> probe(transformed.begin(), transformed.begin() + sn);
        const double before = shannon_entropy(probe.data(), sn);
        bcj_encode86(probe);
        if (shannon_entropy(probe.data(), sn) <= before + 0.01) {
            bcj_encode86(transformed);
            res.filter = kFilterBcjX86;
        }
    }
    // Fixed codec by profile class: Maximum/Ultra encode LZMA2-class
    // chunks directly with FAST-LZMA2 (no serial trial races). Small
    // chunks and Fast/Default stay on the zstd path below.
    if (cfg.allow_lzma && payload.size() >= cfg.min_chunk_for_lzma &&
        dominant != ContentClass::AlreadyCompressed) {
        gate.acquire();
        std::vector<std::uint8_t> fl2 = lzma2_compress(transformed, cfg, 0);
        gate.release();
        if (!fl2.empty() && fl2.size() < transformed.size()) {
            res.codec = kCodecLzma2;
            res.packed = std::move(fl2);
            return res;
        }
        // FL2 failed or did not shrink: fall through to zstd/store.
    }
    std::vector<std::uint8_t> zstd = zstd_compress(transformed, cfg);
    if (!zstd.empty() && zstd.size() < transformed.size()) {
        res.codec = kCodecZstd;
        res.packed = std::move(zstd);
    } else {
        // Zstd did not shrink it (or failed): store the raw transform.
        res.codec = kCodecStore;
        res.packed = transformed;
        res.filter = res.filter;  // stored delta still reversed on read
        return res;
    }
    return res;
}

// Decode one chunk payload back to the original bytes (filter reversed).
bool decode_chunk(const StoredChunk& ch, const std::uint8_t* packed, std::size_t packed_len,
                  std::vector<std::uint8_t>& out) {
    out.assign(static_cast<std::size_t>(ch.unpacked_size), 0);
    bool ok = false;
    if (ch.codec == kCodecStore) {
        if (packed_len == ch.unpacked_size) {
            std::memcpy(out.data(), packed, packed_len);
            ok = true;
        }
    } else if (ch.codec == kCodecZstd) {
        ok = zstd_decompress(packed, packed_len, out.data(), out.size());
    } else if (ch.codec == kCodecLzma2) {
        ok = lzma2_decompress(packed, packed_len, out.data(), out.size());
    }
    if (!ok) return false;
    if (ch.filter == kFilterDelta1 && out.size() > 1)
        delta_decode(out.data(), out.size(), ch.delta_dist ? ch.delta_dist : 1);
    if (ch.filter == kFilterBcjX86) bcj_decode86(out);
    return true;
}

}  // namespace

bool is_lcp_archive(const std::wstring& path) {
    std::uint8_t magic[8] = {};
    return plat::read_at(path, 0, magic, 8) && std::memcmp(magic, kVolumeMagic, 8) == 0;
}

bool lcp_compress(const std::vector<std::wstring>& inputs, const JobOptions& opts,
                  const ProgressFn& progress, std::wstring& error) {
    ProfileConfig cfg = profile_for(opts.profile);
    if (opts.zstd_level_override != -1000)
        cfg.zstd_level = opts.zstd_level_override;
    if (opts.no_lzma)
        cfg.allow_lzma = false;
    if (opts.archive_path.empty()) {
        error = L"output archive path is empty";
        return false;
    }
    std::vector<plat::InputEntry> entries;
    if (!plat::collect_inputs(inputs, opts.archive_path, entries, error)) return false;

    // File entries for the index (original order preserved).
    std::vector<StoredFile> files(entries.size());
    std::vector<core::FileEntry> plan_files(entries.size());
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        files[i].name = entries[i].stored_rel;
        files[i].size = entries[i].is_dir ? 0 : entries[i].size;
        files[i].is_dir = entries[i].is_dir;
        files[i].modified_unix = plat::file_modified_unix(entries[i].full_path);
        files[i].content_class = static_cast<std::uint8_t>(entries[i].content_class);
        if (!entries[i].is_dir) total += entries[i].size;
        plan_files[i].path = plat::wide_to_utf8(entries[i].stored_rel);
        plan_files[i].size = files[i].size;
        plan_files[i].content_class = entries[i].content_class;
        plan_files[i].extension = entries[i].extension;
        plan_files[i].order = static_cast<std::uint32_t>(i);
    }
    ChunkPlan plan = plan_chunks(plan_files, cfg);

    const unsigned hw = std::thread::hardware_concurrency();
    unsigned workers = opts.threads ? opts.threads : worker_count(hw, cfg);
    if (workers == 0) workers = 1;
    if (workers > 64) workers = 64;

    // Per-file streaming hashes, fed by the sequential producer pass.
    std::vector<XXH64_state_t*> file_hash(entries.size(), nullptr);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].is_dir) {
            file_hash[i] = XXH64_createState();
            if (file_hash[i]) XXH64_reset(file_hash[i], 0);
        }
    }
    auto free_hashes = [&]() {
        for (auto* h : file_hash) {
            if (h) XXH64_freeState(h);
        }
        std::fill(file_hash.begin(), file_hash.end(), nullptr);
    };

    // Output file + header placeholder.
    if (!plat::ensure_parent_dir(opts.archive_path)) {
        error = L"cannot create output directory for: " + opts.archive_path;
        free_hashes();
        return false;
    }
    HANDLE out = CreateFileW(opts.archive_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        error = L"cannot create archive: " + opts.archive_path;
        free_hashes();
        return false;
    }
    auto fail_cleanup = [&](const std::wstring& msg) {
        CloseHandle(out);
        DeleteFileW(opts.archive_path.c_str());
        free_hashes();
        error = msg;
        return false;
    };

    ByteWriter header;
    header.magic(kVolumeMagic);
    header.u32(kFormatVersion);
    header.u32(static_cast<std::uint32_t>(kHeaderSize));
    header.u32(static_cast<std::uint32_t>(opts.profile));
    header.u32(0);
    header.u64(0);
    header.u64(0);
    if (!plat::write_all(out, header.buf.data(), header.buf.size()))
        return fail_cleanup(L"write failed: " + opts.archive_path);

    // FAST-LZMA2 job gate: concurrent FL2 jobs = workers / threads-per-job
    // (each job's internal threads share one match finder, so total
    // hardware threads stay bounded; memory scales with job count).
    LzmaGate gate;
    {
        unsigned per_job = cfg.fl2_threads ? cfg.fl2_threads
                                           : std::max(1u, workers / 2);
        per_job = std::max(1u, per_job);
        gate.limit = std::max(1u, workers / per_job);
        if (!cfg.allow_lzma) gate.limit = 1;
    }

    // Bounded in-flight slots (backpressure between producer/workers/writer).
    unsigned slots = 2;
    if (cfg.target_chunk_bytes > 0 && cfg.io_buffer_bytes > 0) {
        std::uint64_t by_bytes = cfg.io_buffer_bytes / cfg.target_chunk_bytes;
        slots = static_cast<unsigned>(std::clamp<std::uint64_t>(by_bytes, 2, workers * 3ull));
    }
    std::mutex slot_m;
    std::condition_variable slot_cv;
    unsigned in_flight = 0;

    std::atomic<bool> cancelled{false};
    std::atomic<bool> failed{false};
    std::mutex err_m;
    std::wstring job_error;
    auto set_error = [&](const std::wstring& m) {
        {
            std::lock_guard<std::mutex> lk(err_m);
            if (job_error.empty()) job_error = m;
        }
        failed = true;
        slot_cv.notify_all();
    };

    struct FinishedChunk {
        ChunkResult result;
        std::uint64_t xxh64 = 0;
        std::size_t unpacked = 0;
    };
    std::map<std::size_t, FinishedChunk> finished;
    std::mutex fin_m;
    std::condition_variable fin_cv;
    bool writer_done = false;

    std::atomic<std::uint64_t> done_bytes{0};
    std::mutex progress_m;
    auto emit_progress = [&](const char* phase, const std::wstring& current) {
        Progress p;
        p.done_bytes = done_bytes.load();
        p.total_bytes = total;
        p.fraction = total ? static_cast<double>(p.done_bytes) / static_cast<double>(total) : 1.0;
        p.phase = phase;
        p.current_file = plat::wide_to_utf8(current);
        std::lock_guard<std::mutex> lk(progress_m);
        if (progress && !progress(p)) {
            cancelled = true;
            slot_cv.notify_all();
            fin_cv.notify_all();
        }
    };

    std::vector<StoredChunk> stored_chunks(plan.chunks.size());
    std::thread writer([&]() {
        std::uint64_t offset = kHeaderSize;
        for (std::size_t i = 0; i < plan.chunks.size(); ++i) {
            FinishedChunk fc;
            {
                std::unique_lock<std::mutex> lk(fin_m);
                fin_cv.wait(lk, [&]() {
                    return finished.count(i) > 0 || failed.load() || cancelled.load() ||
                           writer_done;
                });
                auto it = finished.find(i);
                if (it == finished.end()) break;
                fc = std::move(it->second);
                finished.erase(it);
            }
            if (failed.load() || cancelled.load()) break;
            // Release slot only after the result is consumed below;
            // written first so backpressure still bounds resident data.
            StoredChunk sc;
            sc.offset = offset;
            sc.packed_size = fc.result.packed.size();
            sc.unpacked_size = plan.chunks[i].payload_bytes;
            sc.codec = fc.result.codec;
            sc.filter = fc.result.filter;
            sc.delta_dist = fc.result.delta_dist;
            sc.xxh64 = fc.xxh64;
            sc.slices = plan.chunks[i].slices;
            if (!plat::write_all(out, fc.result.packed.data(), fc.result.packed.size())) {
                set_error(L"write failed while compressing archive");
                break;
            }
            offset += fc.result.packed.size();
            stored_chunks[i] = std::move(sc);
            {
                std::lock_guard<std::mutex> lk(slot_m);
                if (in_flight > 0) --in_flight;
            }
            slot_cv.notify_all();
            done_bytes += plan.chunks[i].payload_bytes;
            emit_progress("Compressing", entries.empty() ? std::wstring{} : entries[0].stored_rel);
        }
    });

    plat::ThreadPool pool(workers);
    emit_progress("Compressing", entries.empty() ? std::wstring{} : entries[0].stored_rel);

    // Producer handle cache: slices arrive grouped by file, so keep the
    // current input file open instead of reopening it per slice.
    struct ProdHandleGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~ProdHandleGuard() {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    };
    ProdHandleGuard prod;
    std::size_t prod_file = static_cast<std::size_t>(-1);

    for (std::size_t ci = 0; ci < plan.chunks.size() && !failed.load() && !cancelled.load();
         ++ci) {
        const Chunk& chunk = plan.chunks[ci];
        std::vector<std::uint8_t> payload;
        payload.resize(static_cast<std::size_t>(chunk.payload_bytes));
        std::size_t fill = 0;
        bool read_ok = true;
        for (const ChunkSlice& sl : chunk.slices) {
            const auto& entry = entries[sl.file_index];
            if (sl.file_index != prod_file) {
                if (prod.h != INVALID_HANDLE_VALUE) {
                    CloseHandle(prod.h);
                    prod.h = INVALID_HANDLE_VALUE;
                }
                prod.h = plat::open_shared_read(entry.full_path, false);
                if (prod.h == INVALID_HANDLE_VALUE) {
                    set_error(L"cannot read input file: " + entry.full_path);
                    read_ok = false;
                    break;
                }
                prod_file = sl.file_index;
            }
            if (!plat::read_at_handle(prod.h, sl.file_offset, payload.data() + fill,
                                      static_cast<std::size_t>(sl.length), false)) {
                set_error(L"cannot read input file: " + entry.full_path);
                read_ok = false;
                break;
            }
            if (file_hash[sl.file_index]) {
                XXH64_update(file_hash[sl.file_index], payload.data() + fill,
                             static_cast<std::size_t>(sl.length));
            }
            fill += static_cast<std::size_t>(sl.length);
        }
        if (!read_ok) break;

        {
            std::unique_lock<std::mutex> lk(slot_m);
            slot_cv.wait(lk, [&]() {
                return in_flight < slots || failed.load() || cancelled.load();
            });
            if (failed.load() || cancelled.load()) break;
            ++in_flight;
        }

        const std::uint64_t chunk_xxh = XXH64(payload.data(), payload.size(), 0);
        const ContentClass dominant = chunk.dominant_class;
        bool exe_magic = dominant == ContentClass::Executable;
        pool.submit([&, payload = std::move(payload), ci, exe_magic, chunk_xxh]() mutable {
            ChunkResult r = encode_chunk(payload, dominant, cfg, exe_magic, gate);
            {
                std::lock_guard<std::mutex> lk(fin_m);
                finished[ci] = FinishedChunk{std::move(r), chunk_xxh, payload.size()};
            }
            fin_cv.notify_all();
        });
    }
    pool.wait_idle();
    {
        std::lock_guard<std::mutex> lk(fin_m);
        writer_done = true;
    }
    fin_cv.notify_all();
    writer.join();

    if (failed.load() || cancelled.load()) {
        std::wstring msg;
        {
            std::lock_guard<std::mutex> lk(err_m);
            msg = job_error;
        }
        if (cancelled.load() && msg.empty()) msg = L"cancelled";
        return fail_cleanup(msg.empty() ? L"compression failed" : msg);
    }

    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (file_hash[i]) {
            files[i].xxh64 = entries[i].is_dir ? 0 : XXH64_digest(file_hash[i]);
        }
    }
    free_hashes();

    // Index + footer.
    ByteWriter index;
    index.u32(static_cast<std::uint32_t>(files.size()));
    for (const auto& f : files) {
        std::string name = plat::wide_to_utf8(f.name);
        index.u32(static_cast<std::uint32_t>(name.size()));
        index.bytes(name.data(), name.size());
        index.u64(f.size);
        index.u8(f.is_dir ? 1 : 0);
        index.u8(f.content_class);
        index.u64(f.xxh64);
        index.u64(static_cast<std::uint64_t>(f.modified_unix));
    }
    index.u32(static_cast<std::uint32_t>(stored_chunks.size()));
    for (const auto& ch : stored_chunks) {
        index.u64(ch.offset);
        index.u64(ch.packed_size);
        index.u64(ch.unpacked_size);
        index.u8(ch.codec);
        index.u8(ch.filter);
        index.u16(ch.delta_dist);
        index.u64(ch.xxh64);
        index.u32(static_cast<std::uint32_t>(ch.slices.size()));
        for (const auto& sl : ch.slices) {
            index.u32(sl.file_index);
            index.u64(sl.file_offset);
            index.u64(sl.length);
        }
    }
    LARGE_INTEGER pos{};
    if (!SetFilePointerEx(out, LARGE_INTEGER{}, &pos, FILE_CURRENT) || !plat::write_all(out, index.buf.data(), index.buf.size())) {
        CloseHandle(out);
        DeleteFileW(opts.archive_path.c_str());
        error = L"write failed while writing archive index";
        return false;
    }
    ByteWriter footer;
    footer.magic(kFooterMagic);
    footer.u64(static_cast<std::uint64_t>(pos.QuadPart));
    footer.u64(index.buf.size());
    footer.u64(total);
    footer.u64(XXH64(index.buf.data(), index.buf.size(), 0));
    footer.u32(kFormatVersion);
    footer.u32(static_cast<std::uint32_t>(files.size()));
    footer.u64(stored_chunks.size());
    const bool ok = plat::write_all(out, footer.buf.data(), footer.buf.size());
    CloseHandle(out);
    if (!ok) {
        DeleteFileW(opts.archive_path.c_str());
        error = L"write failed while writing archive footer";
        return false;
    }
    emit_progress("Compressing", L"");
    return true;
}

namespace {

// Entry-name key for per-entry extraction matching: '/'-separated, no
// trailing slash, no leading "./". Callers pass names as list_archive
// returns them; this only absorbs separator/trailing-slash differences.
std::wstring norm_entry_name(std::wstring name) {
    for (auto& c : name) {
        if (c == L'\\') c = L'/';
    }
    while (name.size() > 2 && name.compare(0, 2, L"./") == 0) name.erase(0, 2);
    while (name.size() > 1 && name.back() == L'/') name.pop_back();
    return name;
}

bool prepare_extract_tree(const ArchiveIndex& idx, const std::wstring& dest,
                          std::wstring& error,
                          const std::vector<char>* selected = nullptr) {
    if (!plat::ensure_dir(dest)) {
        error = L"cannot create destination directory: " + dest;
        return false;
    }
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        if (selected && !(*selected)[i]) continue;
        const auto& f = idx.files[i];
        const std::wstring target = plat::join_path(dest, plat::slashes_to_back(f.name));
        if (f.is_dir) {
            if (!plat::ensure_dir(target)) {
                error = L"cannot create directory: " + target;
                return false;
            }
        } else {
            if (!plat::ensure_parent_dir(target)) {
                error = L"cannot create directory for: " + target;
                return false;
            }
            HANDLE h = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                error = L"cannot create file: " + target;
                return false;
            }
            CloseHandle(h);
        }
    }
    return true;
}

bool read_and_decode_chunk(HANDLE arc_h, bool overlapped, const StoredChunk& ch,
                           std::vector<std::uint8_t>& out, std::wstring& error) {
    std::vector<std::uint8_t> packed(static_cast<std::size_t>(ch.packed_size));
    if (ch.packed_size > 0 &&
        !plat::read_at_handle(arc_h, ch.offset, packed.data(), packed.size(),
                              overlapped)) {
        error = L"corrupt archive: cannot read chunk data (archive truncated?)";
        return false;
    }
    if (!decode_chunk(ch, packed.data(), packed.size(), out)) {
        error = L"corrupt archive: chunk decompression failed";
        return false;
    }
    if (XXH64(out.data(), out.size(), 0) != ch.xxh64) {
        error = L"corrupt archive: chunk checksum mismatch";
        return false;
    }
    return true;
}

}  // namespace

// Shared extract core. `entry_names == nullptr` extracts everything;
// otherwise only the named entries are prepared/written, chunks with no
// slice of a selected file are never decoded, and partially-selected
// chunks are decoded (and checksum-verified) whole but write only the
// selected slices. Progress counts bytes of selected files only.
bool lcp_extract_impl(const JobOptions& opts,
                      const std::vector<std::wstring>* entry_names,
                      const ProgressFn& progress, std::wstring& error) {
    ArchiveIndex idx;
    if (!parse_index(opts.archive_path, idx, error)) return false;
    std::vector<char> selected;
    const std::vector<char>* selected_ptr = nullptr;
    std::uint64_t total = idx.total_unpacked;
    if (entry_names) {
        if (entry_names->empty()) {
            error = L"no entries selected for extraction";
            return false;
        }
        selected.assign(idx.files.size(), 0);
        total = 0;
        for (const auto& want : *entry_names) {
            const std::wstring key = norm_entry_name(want);
            bool found = false;
            for (std::size_t i = 0; i < idx.files.size(); ++i) {
                if (norm_entry_name(idx.files[i].name) == key) {
                    if (!selected[i] && !idx.files[i].is_dir) total += idx.files[i].size;
                    selected[i] = 1;
                    found = true;
                }
            }
            if (!found) {
                error = L"entry not found in archive: " + want;
                return false;
            }
        }
        selected_ptr = &selected;
    }
    const std::wstring dest = opts.dest_dir.empty() ? L"." : opts.dest_dir;
    if (!prepare_extract_tree(idx, dest, error, selected_ptr)) return false;

    // Persistent positional handles: one overlapped writer per output
    // file plus one shared overlapped reader for the archive. Workers
    // write slices at disjoint offsets concurrently without reopening
    // files per slice (and without an NTFS close per slice).
    std::vector<HANDLE> out_handles(idx.files.size(), INVALID_HANDLE_VALUE);
    struct ExtractHandlesGuard {
        std::vector<HANDLE>* v = nullptr;
        HANDLE arc = INVALID_HANDLE_VALUE;
        ~ExtractHandlesGuard() {
            if (v) {
                for (HANDLE h : *v)
                    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            }
            if (arc != INVALID_HANDLE_VALUE) CloseHandle(arc);
        }
    };
    ExtractHandlesGuard handles_guard{&out_handles, INVALID_HANDLE_VALUE};
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        if (idx.files[i].is_dir) continue;
        if (selected_ptr && !selected[i]) continue;
        const std::wstring target =
            plat::join_path(dest, plat::slashes_to_back(idx.files[i].name));
        out_handles[i] = plat::open_shared_write_overlapped(target);
        if (out_handles[i] == INVALID_HANDLE_VALUE) {
            error = L"cannot open output file: " + target;
            return false;
        }
    }
    handles_guard.arc = plat::open_shared_read(opts.archive_path, true);
    if (handles_guard.arc == INVALID_HANDLE_VALUE) {
        error = L"cannot open archive: " + opts.archive_path;
        return false;
    }

    unsigned workers = opts.threads ? opts.threads : std::thread::hardware_concurrency();
    if (workers == 0) workers = 4;
    if (workers > 64) workers = 64;
    std::atomic<std::uint64_t> done{0};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> failed{false};
    std::mutex err_m;
    std::wstring job_error;
    std::mutex progress_m;
    auto emit = [&](const std::wstring& current) {
        Progress p;
        p.done_bytes = done.load();
        p.total_bytes = total;
        p.fraction = total ? static_cast<double>(p.done_bytes) / static_cast<double>(total) : 1.0;
        p.phase = "Extracting";
        p.current_file = plat::wide_to_utf8(current);
        std::lock_guard<std::mutex> lk(progress_m);
        if (progress && !progress(p)) cancelled = true;
    };

    plat::ThreadPool pool(workers);
    for (std::size_t ci = 0; ci < idx.chunks.size(); ++ci) {
        if (cancelled.load() || failed.load()) break;
        if (selected_ptr) {
            bool needed = false;
            for (const ChunkSlice& sl : idx.chunks[ci].slices) {
                if (selected[sl.file_index]) { needed = true; break; }
            }
            if (!needed) continue;  // chunk covers no selected file: skip decode
        }
        pool.submit([&, ci]() {
            if (cancelled.load() || failed.load()) return;
            const StoredChunk& ch = idx.chunks[ci];
            std::vector<std::uint8_t> data;
            std::wstring local_error;
            if (!read_and_decode_chunk(handles_guard.arc, true, ch, data, local_error)) {
                {
                    std::lock_guard<std::mutex> lk(err_m);
                    if (job_error.empty()) job_error = local_error;
                }
                failed = true;
                return;
            }
            std::size_t off = 0;
            std::uint64_t selected_bytes = 0;
            std::size_t first_selected = ch.slices.empty() ? 0 : ch.slices[0].file_index;
            for (const ChunkSlice& sl : ch.slices) {
                const bool take = !selected_ptr || selected[sl.file_index];
                if (take) {
                    first_selected = sl.file_index;
                    const StoredFile& f = idx.files[sl.file_index];
                    const std::wstring target =
                        plat::join_path(dest, plat::slashes_to_back(f.name));
                    if (!plat::write_at_handle(out_handles[sl.file_index], sl.file_offset,
                                               data.data() + off,
                                               static_cast<std::size_t>(sl.length))) {
                        {
                            std::lock_guard<std::mutex> lk(err_m);
                            if (job_error.empty()) job_error = L"cannot write file: " + target;
                        }
                        failed = true;
                        return;
                    }
                    selected_bytes += sl.length;
                }
                off += static_cast<std::size_t>(sl.length);
            }
            done += selected_ptr ? selected_bytes : ch.unpacked_size;
            emit(idx.files.empty() ? std::wstring{} : idx.files[first_selected].name);
        });
    }
    pool.wait_idle();
    if (failed.load()) {
        std::lock_guard<std::mutex> lk(err_m);
        error = job_error.empty() ? L"extraction failed" : job_error;
        return false;
    }
    if (cancelled.load()) {
        error = L"cancelled";
        return false;
    }
    emit(L"");
    return true;
}

bool lcp_extract(const JobOptions& opts, const ProgressFn& progress, std::wstring& error) {
    return lcp_extract_impl(opts, nullptr, progress, error);
}

bool lcp_extract_entries(const JobOptions& opts,
                         const std::vector<std::wstring>& entry_names,
                         const ProgressFn& progress, std::wstring& error) {
    return lcp_extract_impl(opts, &entry_names, progress, error);
}

bool lcp_list(const JobOptions& opts, std::vector<ArchiveEntryInfo>& entries,
              std::wstring& error) {
    ArchiveIndex idx;
    if (!parse_index(opts.archive_path, idx, error)) return false;
    entries.clear();
    // Compressed size per file, proportional share of its chunks.
    std::vector<std::uint64_t> comp(idx.files.size(), 0);
    for (const auto& ch : idx.chunks) {
        for (const auto& sl : ch.slices) {
            if (ch.unpacked_size > 0) {
                comp[sl.file_index] += ch.packed_size * sl.length / ch.unpacked_size;
            } else {
                comp[sl.file_index] += ch.packed_size;
            }
        }
    }
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        ArchiveEntryInfo e;
        e.name = idx.files[i].name;
        e.size = idx.files[i].size;
        e.compressed_size = comp[i];
        e.is_dir = idx.files[i].is_dir;
        e.modified_unix = idx.files[i].modified_unix;
        entries.push_back(std::move(e));
    }
    return true;
}

bool lcp_test(const JobOptions& opts, const ProgressFn& progress, std::wstring& error) {
    ArchiveIndex idx;
    if (!parse_index(opts.archive_path, idx, error)) return false;
    HANDLE arc_h = plat::open_shared_read(opts.archive_path, false);
    if (arc_h == INVALID_HANDLE_VALUE) {
        error = L"cannot open archive: " + opts.archive_path;
        return false;
    }
    struct ArcHandleGuard {
        HANDLE h;
        ~ArcHandleGuard() { CloseHandle(h); }
    } arc_guard{arc_h};
    const std::uint64_t total = idx.total_unpacked;
    std::uint64_t done = 0;
    // Sequential in chunk order so per-file hashes can be verified too.
    std::vector<XXH64_state_t*> file_hash(idx.files.size(), nullptr);
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        if (!idx.files[i].is_dir) {
            file_hash[i] = XXH64_createState();
            if (file_hash[i]) XXH64_reset(file_hash[i], 0);
        }
    }
    auto cleanup = [&]() {
        for (auto* h : file_hash) {
            if (h) XXH64_freeState(h);
        }
    };
    for (const StoredChunk& ch : idx.chunks) {
        std::vector<std::uint8_t> data;
        if (!read_and_decode_chunk(arc_h, false, ch, data, error)) {
            cleanup();
            return false;
        }
        std::size_t off = 0;
        for (const ChunkSlice& sl : ch.slices) {
            if (file_hash[sl.file_index]) {
                XXH64_update(file_hash[sl.file_index], data.data() + off,
                             static_cast<std::size_t>(sl.length));
            }
            off += static_cast<std::size_t>(sl.length);
        }
        done += ch.unpacked_size;
        if (progress) {
            Progress p;
            p.done_bytes = done;
            p.total_bytes = total;
            p.fraction = total ? static_cast<double>(done) / static_cast<double>(total) : 1.0;
            p.phase = "Testing";
            if (!progress(p)) {
                cleanup();
                error = L"cancelled";
                return false;
            }
        }
    }
    for (std::size_t i = 0; i < idx.files.size(); ++i) {
        if (!idx.files[i].is_dir && file_hash[i] && idx.files[i].xxh64 != 0) {
            if (XXH64_digest(file_hash[i]) != idx.files[i].xxh64) {
                cleanup();
                error = L"corrupt archive: file checksum mismatch for " + idx.files[i].name;
                return false;
            }
        }
    }
    cleanup();
    return true;
}

}  // namespace lc::core

// ---- lc_api dispatch --------------------------------------------------------

namespace lc {
namespace {

bool has_lcp_extension(const std::wstring& path) {
    std::wstring lower = lc::platform::to_lower_wide(path);
    const std::wstring suffix = L".lcp";
    return lower.size() >= suffix.size() &&
           lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
}
bool has_zip_extension(const std::wstring& path) {
    std::wstring lower = lc::platform::to_lower_wide(path);
    const std::wstring suffix = L".zip";
    return lower.size() >= suffix.size() &&
           lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Foreign formats written by formats::archive_write (single-file codecs,
// TAR variants, CAB). ".zip" keeps its own compatible deflate path above.
bool has_foreign_extension(const std::wstring& path) {
    std::wstring lower = lc::platform::to_lower_wide(path);
    static const wchar_t* kSuffixes[] = {
        L".zipx", L".cab", L".7z", L".tar.gz", L".tgz", L".tar.bz2", L".tar.xz",
        L".tar.zst", L".tar.lz4", L".tar.br", L".tar", L".gz", L".zst",
        L".lz4", L".bz2", L".xz", L".br",
    };
    for (const wchar_t* suffix : kSuffixes) {
        const std::wstring suf(suffix);
        if (lower.size() > suf.size() &&
            lower.compare(lower.size() - suf.size(), suf.size(), suf) == 0)
            return true;
    }
    return false;
}

int effort_for_profile(core::ProfileId profile) {
    switch (profile) {
        case core::ProfileId::Store:
        case core::ProfileId::Fast:
            return 0;
        case core::ProfileId::Default:
            return 1;
        case core::ProfileId::Maximum:
            return 2;
        case core::ProfileId::Ultra:
            return 3;
    }
    return 1;
}

// Absolute, slash-normalized, lowercased path for equality/prefix checks.
std::wstring absolute_lower(const std::wstring& p) {
    wchar_t buf[32768] = L"";
    DWORD n = GetFullPathNameW(p.c_str(), 32768, buf, nullptr);
    std::wstring s = n > 0 && n < 32768 ? std::wstring(buf, n) : p;
    for (wchar_t& c : s)
        if (c == L'/')
            c = L'\\';
    while (s.size() > 3 && s.back() == L'\\')
        s.pop_back();
    return lc::platform::to_lower_wide(s);
}

// The output must never be (or be inside) an input: writing it would
// truncate/replace the source mid-read and produce a corrupt archive
// (e.g. shell "Compress to <name>.zip" on a file already named <name>.zip).
bool output_overlaps_input(const std::vector<std::wstring>& inputs,
                           const std::wstring& archive) {
    const std::wstring out = absolute_lower(archive);
    for (const std::wstring& input : inputs) {
        const std::wstring in = absolute_lower(input);
        if (out == in)
            return true;
        if (lc::platform::path_is_dir(input) && out.size() > in.size() &&
            out.compare(0, in.size(), in) == 0 && out[in.size()] == L'\\')
            return true;
    }
    return false;
}

}  // namespace

bool compress_paths(const std::vector<std::wstring>& inputs, const JobOptions& opts,
                    const ProgressFn& progress, std::wstring& error) {
    if (output_overlaps_input(inputs, opts.archive_path)) {
        error = L"The output archive would overwrite an input file: " + opts.archive_path;
        return false;
    }
    if (has_zip_extension(opts.archive_path)) {
        unsigned threads = opts.threads
                               ? opts.threads
                               : std::thread::hardware_concurrency();
        if (threads == 0) threads = 4;
        return formats::archive_write(inputs, opts.archive_path,
                                      effort_for_profile(opts.profile), threads,
                                      progress, error);
    }
    if (has_foreign_extension(opts.archive_path)) {
        unsigned threads = opts.threads
                               ? opts.threads
                               : std::thread::hardware_concurrency();
        if (threads == 0) threads = 4;
        return formats::archive_write(inputs, opts.archive_path,
                                      effort_for_profile(opts.profile), threads,
                                      progress, error);
    }
    // .lcp (and any other extension) go to the native container.
    return core::lcp_compress(inputs, opts, progress, error);
}

bool extract_archive(const JobOptions& opts, const ProgressFn& progress, std::wstring& error) {
    if (core::is_lcp_archive(opts.archive_path)) {
        return core::lcp_extract(opts, progress, error);
    }
    const std::string kind = formats::sniff_format(opts.archive_path);
    if (kind == "lcp") return core::lcp_extract(opts, progress, error);
    if (!kind.empty()) {
        return formats::any_extract(opts.archive_path,
                                    opts.dest_dir.empty() ? L"." : opts.dest_dir, progress, error);
    }
    if (has_lcp_extension(opts.archive_path)) {
        // Named .lcp but magic missing: let the native parser say why.
        return core::lcp_extract(opts, progress, error);
    }
    error = L"unsupported archive format: " + opts.archive_path;
    return false;
}

bool extract_entries(const JobOptions& opts,
                     const std::vector<std::wstring>& entry_names,
                     const ProgressFn& progress, std::wstring& error) {
    if (entry_names.empty()) {
        error = L"no entries selected for extraction";
        return false;
    }
    const std::wstring dest = opts.dest_dir.empty() ? L"." : opts.dest_dir;
    if (core::is_lcp_archive(opts.archive_path)) {
        return core::lcp_extract_entries(opts, entry_names, progress, error);
    }
    const std::string kind = formats::sniff_format(opts.archive_path);
    if (kind == "lcp") return core::lcp_extract_entries(opts, entry_names, progress, error);
    if (kind == "zip" || kind == "tar" || kind == "gz") {
        return formats::any_extract_entries(opts.archive_path, dest, entry_names,
                                            progress, error);
    }
    if (has_lcp_extension(opts.archive_path)) {
        return core::lcp_extract_entries(opts, entry_names, progress, error);
    }
    if (!kind.empty()) {
        error = L"unsupported archive format: " + opts.archive_path;
        return false;
    }
    error = L"unsupported archive format: " + opts.archive_path;
    return false;
}

bool list_archive(const JobOptions& opts, std::vector<ArchiveEntryInfo>& entries,
                  std::wstring& error) {
    if (core::is_lcp_archive(opts.archive_path)) {
        return core::lcp_list(opts, entries, error);
    }
    const std::string kind = formats::sniff_format(opts.archive_path);
    if (kind == "lcp") return core::lcp_list(opts, entries, error);
    if (!kind.empty()) return formats::any_list(opts.archive_path, entries, error);
    if (has_lcp_extension(opts.archive_path)) return core::lcp_list(opts, entries, error);
    error = L"unsupported archive format: " + opts.archive_path;
    return false;
}

bool test_archive(const JobOptions& opts, const ProgressFn& progress, std::wstring& error) {
    if (core::is_lcp_archive(opts.archive_path)) {
        return core::lcp_test(opts, progress, error);
    }
    const std::string kind = formats::sniff_format(opts.archive_path);
    if (kind == "lcp") return core::lcp_test(opts, progress, error);
    if (!kind.empty()) return formats::any_test(opts.archive_path, progress, error);
    if (has_lcp_extension(opts.archive_path)) return core::lcp_test(opts, progress, error);
    error = L"unsupported archive format: " + opts.archive_path;
    return false;
}

}  // namespace lc
