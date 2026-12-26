// SPDX-License-Identifier: MIT
// Pure-logic per-block algorithm chooser. The hot path feeds it a bounded
// sample of the chunk payload; it returns a decision the codec layer
// executes. Heuristics here are deliberately cheap (no trial compression
// in v1 except the optional sampled LZMA-vs-Zstd race behind
// `lzma_min_gain`); the benchmark plan in README-core.md decides whether
// to add trial compression later.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#include "profile.h"

namespace lc::core {

struct SampleStats {
    std::uint64_t bytes = 0;       // sample length actually examined
    double entropy_bits = 8.0;     // Shannon entropy per byte, 0..8
    double zero_fraction = 0.0;    // fraction of NUL bytes
    bool looks_executable = false; // caller sniffed MZ/ELF/Mach-O magic
};

struct BlockDecision {
    Algorithm algorithm = Algorithm::Zstd;
    bool apply_bcj_x86 = false;
    bool apply_delta = false;
    const char* reason = "";  // static string, for logs/tests only
};

// Shannon entropy of `data[0..n)`, in bits per byte. Pure, O(n + 256).
inline double shannon_entropy(const std::uint8_t* data, std::size_t n) {
    if (data == nullptr || n == 0) return 0.0;
    std::uint64_t hist[256] = {};
    for (std::size_t i = 0; i < n; ++i) ++hist[data[i]];
    double h = 0.0;
    const double total = static_cast<double>(n);
    for (int b = 0; b < 256; ++b) {
        if (hist[b] == 0) continue;
        const double p = static_cast<double>(hist[b]) / total;
        // log2 via natural log: <cmath> is fine and host/compiler-portable.
        h -= p * (log(p) / 0.6931471805599453);
    }
    return h;
}

inline SampleStats analyze_sample(const std::uint8_t* data, std::size_t n, bool executable_magic) {
    SampleStats s{};
    s.bytes = n;
    s.looks_executable = executable_magic;
    s.entropy_bits = shannon_entropy(data, n);
    if (n > 0 && data != nullptr) {
        std::uint64_t zeros = 0;
        for (std::size_t i = 0; i < n; ++i) zeros += (data[i] == 0);
        s.zero_fraction = static_cast<double>(zeros) / static_cast<double>(n);
    }
    return s;
}

// Decide the codec for one chunk from its sample stats.
// Rules (ordered, first match wins):
//  1. Store profile or empty chunk -> Store.
//  2. AlreadyCompressed class, or near-max entropy -> Store (codec would
//     only burn CPU to grow the data). Sparse data (many NULs) is the
//     opposite: entropy can be low yet structure trivial -> still codec.
//  3. Maximum/Ultra with a big enough chunk: LZMA2, unless the caller
//     already knows Zstd won the sampled race (zstd_sample_won flag from
//     the codec layer's optional trial); BCJ on executables, Delta on
//     PCM-like classes when the profile allows the filters.
//  4. Everything else: Zstd (BCJ pre-filter also applies to executables
//     under Maximum/Ultra, where it is measured to help zstd too).
inline BlockDecision choose_block(const ProfileConfig& cfg, ContentClass cls,
                                  std::uint64_t chunk_payload_bytes,
                                  const SampleStats& sample,
                                  bool zstd_sample_won = false) {
    BlockDecision d{};
    if (cfg.zstd_level == 0 && !cfg.allow_lzma) {
        d.algorithm = Algorithm::Store;
        d.reason = "store profile";
        return d;
    }
    if (chunk_payload_bytes == 0) {
        d.algorithm = Algorithm::Store;
        d.reason = "empty chunk";
        return d;
    }
    if (cls == ContentClass::AlreadyCompressed) {
        d.algorithm = Algorithm::Store;
        d.reason = "already compressed class";
        return d;
    }
    // >= 7.95 bits/byte is effectively random; a codec cannot win.
    if (sample.bytes >= 4096 && sample.entropy_bits >= 7.95) {
        d.algorithm = Algorithm::Store;
        d.reason = "near-max entropy sample";
        return d;
    }

    const bool filters_ok = cfg.allow_bcj_x86 || cfg.allow_delta;
    (void)filters_ok;
    // BCJ by dominant class (planner-assigned), not by chunk-start magic:
    // continuation chunks of a split executable have no MZ/ELF header at
    // their start and previously lost BCJ silently.
    if (cfg.allow_bcj_x86 && cls == ContentClass::Executable) d.apply_bcj_x86 = true;
    if (cfg.allow_delta && cls == ContentClass::AudioSamples) d.apply_delta = true;

    if (cfg.allow_lzma && chunk_payload_bytes >= cfg.min_chunk_for_lzma && !zstd_sample_won) {
        d.algorithm = Algorithm::Lzma2;
        d.reason = "ratio profile, chunk large enough for LZMA2";
        return d;
    }
    d.algorithm = Algorithm::Zstd;
    d.reason = cfg.allow_lzma && zstd_sample_won ? "zstd won sampled race"
                                                 : "default zstd";
    return d;
}

}  // namespace lc::core
