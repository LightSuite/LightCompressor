// SPDX-License-Identifier: MIT
// Pure-logic profile configuration for LightCompressor. No Win32, no
// third-party headers: safe to unit-test on any host with a C++17 compiler.
#pragma once

#include <cstddef>
#include <cstdint>

namespace lc::core {

// Compression primitives a chunk (or a whole small file) may use. The
// per-block chooser (block_choose.h) picks among these; there is no
// "archive-wide" algorithm, only a per-chunk decision.
enum class Algorithm : std::uint8_t {
    Store = 0,    // no transform; incompressible data, tiny inputs
    Zstd = 1,     // primary fast algorithm (BSD-3-Clause, see README-core.md)
    Lzma2 = 2,    // ratio-first algorithm for Maximum/Ultra chunks
    Brotli = 3,   // deferred (optional small-block use); not in v1 profiles
    Deflate = 4,  // only for ZIP interop output; never for the native format
};

// Coarse content classes used for grouping files into chunks and for
// filter selection. Derived from extension + magic sniffing by the caller.
enum class ContentClass : std::uint8_t {
    Unknown = 0,
    Executable,        // PE/ELF/Mach-O: BCJ filter may pay off
    Text,              // source, logs, XML/JSON/CSV
    AudioSamples,      // WAV and other raw PCM: Delta filter may pay off
    RawImage,          // BMP/TIFF and other uncompressed raster data
    AlreadyCompressed, // zip/jpg/mp3/...: Store is usually correct
    Data,              // databases, dumps, anything else
};

struct ProfileConfig {
    const char* name = "";
    std::uint64_t target_chunk_bytes = 4ull * 1024 * 1024;
    std::uint64_t zstd_window_bytes = 8ull * 1024 * 1024;  // 0 = follow level
    int zstd_level = 3;          // negative levels allowed (fast profiles)
    std::uint64_t lzma_dict_bytes = 0;  // 0 = LZMA disabled for this profile
    int lzma_preset = 6;         // liblzma preset intuition (extreme flag below)
    bool lzma_extreme = false;
    std::uint32_t lzma_nice_len = 0;   // 0 = encoder default for preset
    std::uint32_t lzma_depth = 0;      // 0 = encoder default for preset
    bool allow_lzma = false;     // per-chunk chooser may pick LZMA2
    bool allow_bcj_x86 = false;  // reversible x86 BCJ pre-filter on executables
    bool allow_delta = false;    // reversible byte-delta on PCM-like data
    std::uint64_t sample_bytes = 256ull * 1024;  // chooser sees at most this much
    double lzma_min_gain = 0.04;  // LZMA must beat Zstd sample by this fraction
    std::uint64_t min_chunk_for_lzma = 8ull * 1024 * 1024;
    unsigned thread_factor_percent = 100;  // of hardware_concurrency (0 = auto)
    std::uint64_t lzma_memory_budget_bytes = 1024ull * 1024 * 1024;   // concurrent LZMA workers cap
    std::uint64_t io_buffer_bytes = 256ull * 1024 * 1024;             // read-ahead + reorder bound
};

enum class ProfileId : std::uint8_t {
    Store = 0,
    Fast,
    Default,
    Maximum,
    Ultra,
};

// Single source of truth for profile parameters. Keep in sync with the
// table in README-core.md; the README documents intent, this code is law.
inline ProfileConfig profile_for(ProfileId id) {
    ProfileConfig c{};
    switch (id) {
        case ProfileId::Store:
            c.name = "Store";
            c.target_chunk_bytes = 8ull * 1024 * 1024;
            c.zstd_level = 0;
            c.io_buffer_bytes = 64ull * 1024 * 1024;
            break;
        case ProfileId::Fast:
            c.name = "Fast";
            c.target_chunk_bytes = 1ull * 1024 * 1024;
            c.zstd_window_bytes = 1ull * 1024 * 1024;
            c.zstd_level = -3;  // zstd fast mode: very quick, modest ratio
            c.sample_bytes = 64ull * 1024;
            c.io_buffer_bytes = 128ull * 1024 * 1024;
            break;
        case ProfileId::Default:
            c.name = "Default";
            c.target_chunk_bytes = 4ull * 1024 * 1024;
            c.zstd_window_bytes = 8ull * 1024 * 1024;
            // Cold-bench tuned (scripts/bench-cold.ps1, 250 MiB corpus):
            // level 9 strictly dominated level 3 (better ratio, faster
            // wall-clock via the parallel chunk pool). Was 3.
            c.zstd_level = 9;
            c.sample_bytes = 256ull * 1024;
            break;
        case ProfileId::Maximum:
            c.name = "Maximum";
            // Cold-bench tuned: 16 MiB/32 MiB window vs 4 MiB/8 MiB at the
            // same level differed by only ~0.1pt ratio but ~1.5x compress
            // time; LZMA2 trials are additionally sample-gated in
            // container.cpp. Was 16 MiB chunk / 32 MiB window.
            c.target_chunk_bytes = 8ull * 1024 * 1024;
            c.zstd_window_bytes = 16ull * 1024 * 1024;
            c.zstd_level = 19;
            c.lzma_dict_bytes = 64ull * 1024 * 1024;
            c.lzma_preset = 9;
            c.lzma_extreme = true;
            c.allow_lzma = true;
            c.allow_bcj_x86 = true;
            c.allow_delta = true;
            c.lzma_min_gain = 0.03;
            c.min_chunk_for_lzma = 8ull * 1024 * 1024;
            c.thread_factor_percent = 100;
            c.lzma_memory_budget_bytes = 2ull * 1024 * 1024 * 1024;
            break;
        case ProfileId::Ultra:
            c.name = "Ultra";
            c.target_chunk_bytes = 32ull * 1024 * 1024;
            c.zstd_window_bytes = 128ull * 1024 * 1024;
            c.zstd_level = 22;  // zstd --ultra ceiling
            c.lzma_dict_bytes = 256ull * 1024 * 1024;
            c.lzma_preset = 9;
            c.lzma_extreme = true;
            c.lzma_nice_len = 273;
            c.lzma_depth = 0;  // 0 = preset default (deep search is preset-bound)
            c.allow_lzma = true;
            c.allow_bcj_x86 = true;
            c.allow_delta = true;
            c.sample_bytes = 512ull * 1024;
            c.lzma_min_gain = 0.02;
            c.min_chunk_for_lzma = 16ull * 1024 * 1024;
            c.thread_factor_percent = 100;
            c.lzma_memory_budget_bytes = 4ull * 1024 * 1024 * 1024;
            c.io_buffer_bytes = 512ull * 1024 * 1024;
            break;
    }
    return c;
}

// Effective worker count for a host reporting `hardware_concurrency`
// (0 means "unknown": fall back to 4). Never returns 0.
inline unsigned worker_count(unsigned hardware_concurrency, const ProfileConfig& c) {
    unsigned base = hardware_concurrency == 0 ? 4u : hardware_concurrency;
    unsigned n = static_cast<unsigned>(
        (static_cast<std::uint64_t>(base) * c.thread_factor_percent + 99) / 100);
    return n == 0 ? 1u : n;
}

}  // namespace lc::core
