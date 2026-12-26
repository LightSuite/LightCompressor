// SPDX-License-Identifier: MIT
// Pure-logic chunk planner: given file metadata, decide the order files
// are packed in and the exact chunk boundaries. No I/O, no Win32.
//
// Design invariants (see README-core.md):
//  - Chunks are independent: each resets the dictionary/window, so any
//    chunk can be compressed or decompressed on any worker, in any
//    order, and selective extraction only decodes the chunks that
//    contain the requested files.
//  - Files are grouped by content class + extension so a chunk mostly
//    holds similar data (solid-block benefit inside the chunk, bounded
//    waste on selective extraction).
//  - A file larger than the remaining chunk space is split across
//    consecutive chunks; tiny files are packed together, never padded
//    to a whole chunk each.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "profile.h"

namespace lc::core {

struct FileEntry {
    std::string path;            // as supplied by the caller (order key only)
    std::uint64_t size = 0;
    ContentClass content_class = ContentClass::Unknown;
    std::string extension;       // lowercase, without dot; may be empty
    std::uint32_t order = 0;     // original listing order (stable tie-break)
};

// One contiguous slice of one file inside one chunk.
struct ChunkSlice {
    std::uint32_t file_index = 0;  // index into the caller's original vector
    std::uint64_t file_offset = 0;
    std::uint64_t length = 0;
};

struct Chunk {
    std::vector<ChunkSlice> slices;
    std::uint64_t payload_bytes = 0;  // sum of slice lengths (uncompressed)
    ContentClass dominant_class = ContentClass::Unknown;
};

struct ChunkPlan {
    std::vector<Chunk> chunks;
    std::uint64_t total_bytes = 0;
};

// Ordering rank for grouping: same-class files stay adjacent. Already
// compressed data sorts together so a whole chunk can go Store cheaply.
inline int class_rank(ContentClass c) {
    switch (c) {
        case ContentClass::Executable: return 0;
        case ContentClass::Text: return 1;
        case ContentClass::AudioSamples: return 2;
        case ContentClass::RawImage: return 3;
        case ContentClass::Data: return 4;
        case ContentClass::AlreadyCompressed: return 5;
        case ContentClass::Unknown: return 6;
    }
    return 6;
}

inline ContentClass dominant_class(const Chunk& chunk,
                                   const std::vector<FileEntry>& files) {
    // Class of the largest slice; Unknown for an empty chunk.
    ContentClass best = ContentClass::Unknown;
    std::uint64_t best_len = 0;
    for (const ChunkSlice& s : chunk.slices) {
        if (s.file_index >= files.size()) continue;
        if (s.length > best_len) {
            best_len = s.length;
            best = files[s.file_index].content_class;
        }
    }
    return best;
}

// Plan chunks for `files`. Pure and deterministic: same input -> same plan.
// Zero-length files produce no slices (the archive index still lists them).
inline ChunkPlan plan_chunks(const std::vector<FileEntry>& files, const ProfileConfig& cfg) {
    ChunkPlan plan;
    const std::uint64_t target = cfg.target_chunk_bytes == 0 ? 1 : cfg.target_chunk_bytes;

    // Grouping order: class, then extension, then larger files first
    // (big files then sit at chunk starts, small ones fill the tail),
    // then original order. Indices, not copies, so slices reference the
    // caller's vector.
    std::vector<std::uint32_t> order;
    order.reserve(files.size());
    for (std::uint32_t i = 0; i < files.size(); ++i) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        const FileEntry& fa = files[a];
        const FileEntry& fb = files[b];
        const int ra = class_rank(fa.content_class), rb = class_rank(fb.content_class);
        if (ra != rb) return ra < rb;
        if (fa.extension != fb.extension) return fa.extension < fb.extension;
        if (fa.size != fb.size) return fa.size > fb.size;
        return fa.order < fb.order;
    });

    Chunk cur;
    auto flush = [&]() {
        if (cur.slices.empty()) return;
        cur.dominant_class = dominant_class(cur, files);
        plan.total_bytes += cur.payload_bytes;
        plan.chunks.push_back(std::move(cur));
        cur = Chunk{};
    };

    for (std::uint32_t idx : order) {
        std::uint64_t remaining = files[idx].size;
        std::uint64_t offset = 0;
        while (remaining > 0) {
            // A fresh chunk always accepts at least one slice, even if the
            // slice alone exceeds the target (single huge file).
            const std::uint64_t space =
                cur.payload_bytes < target ? target - cur.payload_bytes : 0;
            const std::uint64_t take = (space == 0 || remaining <= space) ? remaining
                                                                           : space;
            cur.slices.push_back(ChunkSlice{idx, offset, take});
            cur.payload_bytes += take;
            offset += take;
            remaining -= take;
            if (cur.payload_bytes >= target) flush();
        }
    }
    flush();
    return plan;
}

// True when extracting `file_index` forces decoding chunks whose total
// payload is much larger than the file (the bounded-solid-block cost).
// Used by the UI/benchmarks to report worst-case selective-extraction
// amplification; not used in the hot path.
inline std::uint64_t extraction_amplification(const ChunkPlan& plan, std::uint32_t file_index) {
    std::uint64_t slice_bytes = 0, chunk_bytes = 0;
    for (const Chunk& c : plan.chunks) {
        bool hit = false;
        for (const ChunkSlice& s : c.slices) {
            if (s.file_index == file_index) {
                hit = true;
                slice_bytes += s.length;
            }
        }
        if (hit) chunk_bytes += c.payload_bytes;
    }
    return slice_bytes == 0 ? 0 : chunk_bytes / slice_bytes;
}

}  // namespace lc::core
