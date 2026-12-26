# LightCompressor — compression core design

Status: design + pure-logic headers (`profile.h`, `chunk_plan.h`,
`block_choose.h`). No codec is wired in yet; nothing here has been
benchmarked. Numbers below are engineering estimates from published
benchmarks of the candidate libraries (labelled as such) and must be
replaced by the benchmark plan in §9 before any marketing claim.

## 1. The honest premise

Compression ratio, compression speed, and decompression speed form a
trade-off triangle: **no design is simultaneously best at all three on
every corpus.** 7-Zip/LZMA at `-mx=9` sets the ratio bar for general
data; zstd at level 3 is ~50–100× faster to compress than LZMA-9 and
~5–10× faster to decompress, at a ratio cost of roughly +5–15% bytes
versus LZMA-9 depending on corpus. WinRAR/RAR5 sits near LZMA on ratio.

Our differentiator is therefore **not** "smaller than 7z at `-mx=9`
everywhere". It is:

1. **Extraction speed**: independent chunks decompress in parallel on
   all cores. A single LZMA2 stream (7z solid block) decodes
   essentially single-threaded; parallel chunks give a near-linear
   speedup until memory bandwidth saturates. Expected: **3–8× faster
   extraction than 7z `-mx=9` on multi-core machines**, at a ratio cost
   of ~0.5–3% (chunk-boundary dictionary resets).
2. **Compression speed at Default**: zstd level 3 in parallel chunks
   reaches hundreds of MB/s — an order of magnitude above LZMA — at a
   ratio ~5–10% worse than 7z `-mx=5/9`. Users who want 7z ratio can
   pick Maximum/Ultra and pay LZMA compression time, while keeping
   parallel extraction.
3. **Ultra parity on ratio**: LZMA2 with a large dictionary, BCJ/delta
   filters and `extreme` mode lands within ±1–2% of 7z `-mx=9 -mfb=273`
   (the mf/nice-len/depth equivalents are profile parameters, tune by
   benchmark). Chunking costs a little ratio; the large dictionary and
   filters buy it back on exe/text corpora.

Where we **lose**, honestly: single-threaded compression speed at
Ultra (LZMA is slow for everyone), ratio at Default/Fast (by design),
and ratio on tiny-file archives if chunking is too fine. The profile
table (§5) says which axis each profile optimises; the UI must present
them that way, not as "better".

## 2. Candidate algorithms

| Algorithm | Ratio class | Compress | Decompress (1 thread) | Licence | Static size est. (x64, stripped) |
|---|---|---|---|---|---|
| **Zstd** (Meta) | strong; L19–22 close to LZMA on text | NT levels 1–7: 100s MB/s; L19–22: slow | ~500–1500 MB/s | BSD-3-Clause **or** GPLv2 (choose BSD) | ~450–700 KiB |
| **LZMA2** via 7-Zip LZMA SDK | best general ratio at dict ≥64 MiB | slow at extreme (tens of MB/s) | ~20–60 MB/s (dict-bound) | Public domain (SDK C sources) | ~150–250 KiB enc+dec |
| LZMA2 via liblzma (xz-utils) | same codec class, mature filters | same | same | Public domain | larger; autotools/CMake build friction under MinGW |
| **Brotli** (Google) | excellent on small/web text; no large-file edge | very slow at q11 | moderate, < zstd | MIT | ~200–300 KiB |
| Deflate (zlib / own) | weak (~10–20% worse than zstd-3) | fast | fast | zlib licence | own impl in sibling repos exists (see §3) |
| RAR/RAR5 | strong (≈LZMA) | — | — | **Proprietary. No SDK/licence to create .rar.** | excluded |

Decision: **embed zstd (primary, all profiles) + LZMA2 from the 7-Zip
LZMA SDK (Maximum/Ultra chunks only) + xxHash64** (zstd already bundles
xxHash; use the standalone single-file header to avoid duplicate
symbols — see §7). Defer Brotli (revisit only if small-file/web corpus
shows ≥2% win; its q11 cost is brutal). Deflate only if/when ZIP export
is required, reusing a known implementation — never for the native
format. RAR is excluded entirely (licensing, not technical merit).

Why the SDK over liblzma for v1: the SDK is a handful of C files
(`LzmaEnc.c`, `LzmaDec.c`, `Lzma2Enc.c`, `Lzma2Dec.c`, `LzFind.c`,
`MtDec.c` not needed) that compile directly under MinGW, public-domain,
and we implement only the filters we need (BCJ-x86, delta) ourselves.
Cost: filter correctness is on us (unit-test against `7z`/`xz -dc`
round-trips). If filter bugs bite, switch to liblzma raw streams
(`LZMA_FILTER_X86`, `LZMA_FILTER_DELTA`) — the profile/chooser headers
do not change.

## 3. Local availability check (this machine, 2026-12-26)

Checked: MinGW-w64 (WinLibs GCC 16.2, UCRT) include/lib dirs, sibling
repos under `windows_tools\`, and PATH.

- **Not present**: `zstd.h`, `lzma.h`, `brotli/*`, `xxhash.h`, any
  `libzstd/liblzma/libbrotli` archives. No vendored codec in siblings.
- **Present**: `C:\Program Files\7-Zip\7z.exe` 26.06 (benchmark
  reference only — do not link or redistribute its DLLs), and a
  home-grown deflate in `j0kz\LightConvert\src\core\deflate.{h,cpp}`
  (and a sibling copy in `LightDataDiff`) — usable later for ZIP
  interop after licence/quality review, not part of the native format.
- No network fetch was performed for this design pass.

### Vendoring steps (exact, do when network/codec work starts)

Pin versions in `THIRD_PARTY.md` with commit hashes; never float.

1. **zstd**: clone `facebook/zstd`, checkout a pinned release tag
   (e.g. `v1.5.6` — verify the tag exists at vendor time). Vendor only
   `lib/{common,compress,decompress}` + `lib/zstd.h` +
   `lib/deprecated/zstd_deprecated.h` (skip: programs, contrib, tests,
   dictionaries tooling). Build flags: `-DZSTD_STATIC_LINKING_ONLY`
   for our code, compile the lib sources with `-O3 -std=c99
   -DZSTD_LEGACY_SUPPORT=0`, strip. Record BSD-3 licence file.
2. **LZMA SDK**: download `lzma2407.7z` (or current) from
   **7-zip.org/sdk.html**, take `C/` sources listed in §2. Record the
   public-domain notice. Compile as C99, `-O3`.
3. **xxHash**: clone `Cyan4973/xxHash`, pin a release (e.g. `v0.8.3`).
   Vendor `xxhash.h` (+ `xxhash.c` if not using the single-header
   implementation macro). BSD-2-Clause. (zstd vendors a copy for its
   own checksums under its `lib/common/xxhash*`; prefer the standalone
   to have one XXH64 entry point — or use zstd's and declare ours
   there. Decide at vendor time, document it.)
4. Build both static into the single exe with
   `-static-libgcc -static-libstdc++`. Target: total exe ≤ ~3 MB.

## 4. Chunked parallel design (why extraction beats 7z) — and its cost

The archive is a sequence of **independent chunks** (`chunk_plan.h`).
Each chunk: payload = concatenation of file slices (similar files
grouped, §6), compressed with one codec + optional reversible
pre-filter, dictionary/window reset at chunk start, own XXH64 checksum
and compressed/original sizes in the index.

- **Parallelism**: compression and decompression are embarrassingly
  parallel across chunks. 7z solid blocks are one LZMA stream — decode
  is sequential regardless of cores. This alone is the extraction-speed
  win; it costs each chunk the dictionary warm-up (hence §5's chunk
  sizes grow with profile ambition).
- **Selective extraction**: decoding files X touches only chunks
  containing X. `extraction_amplification()` in `chunk_plan.h`
  quantifies the waste for UI reporting: a 10 KiB file inside a 16 MiB
  chunk costs one chunk decode, not the archive.
- **Bounded solid**: grouping by class/extension (§6) keeps most of the
  solid-block ratio benefit *inside* chunks among similar files.
- **Resilience**: a corrupt chunk fails alone (± its files), not the
  whole archive; index stores per-chunk checksums (§7).

Ratio cost of chunking is real and must be measured (§9 A/B):
expected 0.5–3% at 16–32 MiB chunks (Maximum/Ultra), 2–6% at 1 MiB
(Fast). If Ultra ratio trails 7z `-mx=9` by >1% on the text/exe corpus,
raise Ultra chunk to 64 MiB before touching codec parameters.

## 5. Profiles (law: `profile.h`; this table is its documentation)

| Profile | Codec (chooser may downgrade) | Chunk | zstd level / window | LZMA2 dict / preset | Filters | Threads |
|---|---|---|---|---|---|---|
| **Store** | none | 8 MiB | — | — | — | I/O only (≈1) |
| **Fast** | zstd | 1 MiB | −3 / 1 MiB | disabled | none | all |
| **Default** | zstd | 4 MiB | 3 / 8 MiB | disabled | none | all |
| **Maximum** | zstd-19, LZMA2 if chooser picks | 16 MiB | 19 / 32 MiB | 64 MiB, preset 9 extreme | BCJ-x86, delta (sampled) | all; LZMA workers capped by memory budget |
| **Ultra** | zstd-22, LZMA2 if chooser picks | 32 MiB | 22 / 128 MiB | 256 MiB, preset 9 extreme, nice-len 273 | BCJ-x86, delta (sampled) | all; LZMA budget 4 GiB |

Parameters are starting points for §9 tuning, not guarantees. Zstd
negative levels are the `ZSTD_fast` family — check the pinned zstd
header at vendor time for the supported range.

## 6. Grouping, sorting, filters, adaptive choice

**Grouping** (`plan_chunks`): stable sort by (content class rank,
extension, size desc, original order), then greedily fill chunks to
the profile target; oversized files split across consecutive chunks;
tiny files pack together. Content class comes from extension + magic
sniff (MZ/ELF → Executable, WAV/PCM → AudioSamples, known compressed
extensions → AlreadyCompressed, else extension tables) in the
(not-yet-written) classifier; the planner only consumes the class.

**Filters** (reversible, applied before the codec, recorded as
per-chunk flags): BCJ-x86 on executables (converts relative CALL/JMP
targets — historically 5–15% on PE/ELF text with LZMA, smaller with
zstd), byte-delta on PCM-like data. Never apply either to
AlreadyCompressed data. v1 BCJ: x86 only; ARM64 BCJ later if the
corpus justifies it.

**Adaptive per-block choice** (`block_choose.h`): decision from a
≤`sample_bytes` prefix sample only (entropy, NUL fraction, magic):
Store for AlreadyCompressed/entropy ≥7.95 bits/byte; LZMA2 for
Maximum/Ultra chunks ≥ `min_chunk_for_lzma` unless zstd won the
optional sampled trial; else zstd. v1 ships heuristics only; a sampled
trial-compression race (compress 256 KiB with both, extrapolate) is the
first upgrade candidate if §9 shows heuristic mis-picks cost >1%.

**Dictionary training** (later): `ZDICT_trainFromBuffer` on a
per-archive or shipped corpus dictionary helps many-small-files cases
(zstd `--train`). v1: none (chunking already bounds the loss); add
trained dictionaries to Fast/Default only if the small-files corpus in
§9 shows >3% available. Ship dictionaries as data, versioned, optional.

## 7. Integrity

- **Per chunk**: XXH64 over the *uncompressed* payload (stored in the
  index), verified after decompression. XXH64 runs at GB/s scale,
  ~10 KiB of code, BSD-2. Corruption detection is the requirement;
  archives are not authenticated.
- **Per file**: XXH64 of the file bytes in the index (cheap, computed
  during the same pass that reads the file for chunking increments —
  or in the chunker; decide in implementation, never a second read).
- **BLAKE3** (Apache-2.0/MIT): stronger (cryptographic) and very fast
  with SIMD/tree parallelism, but larger + SIMD dispatch complexity.
  Defer; adopt only if signed/verified archives become a feature.
- **CRC64**: no advantage over XXH64 here (slower in software, no
  interop need). Skip.

## 8. Thread pool, memory, I/O

- One job = one chunk. Producer reads chunk payloads ahead into a
  bounded byte queue (`io_buffer_bytes`); workers hold private codec
  state (per-thread `ZSTD_CCtx`/`ZSTD_DCtx`, LZMA stream) — no locks
  in the hot path; a single ordered writer drains a bounded reorder
  buffer so output order = chunk order. Backpressure everywhere:
  memory = read-ahead + in-flight compressed chunks, capped by profile.
- **LZMA memory guard**: an LZMA encoder at dict D uses roughly
  8–12×D working RAM (hash chains). Concurrent LZMA workers are capped
  by `lzma_memory_budget_bytes` (encoder ≈10×dict, decoder ≈1.2×dict
  estimates — measure, then fix constants); excess chunks fall back to
  zstd instead of swapping. Decompression dict is per-worker too.
- **I/O**: streaming buffered reads (`ReadFile`, 1–4 MiB buffers) for
  the sequential compression pass; mmap is *not* v1 — sequential access
  gains little from mapping, and mapping the growing output is
  impossible anyway. Revisit mmap for random-access extraction only if
  §9 shows page-fault behaviour winning; Win32 `PrefetchVirtualMemory`
  is the lever there. Output writes: single writer thread, large
  sequential writes, overlapped I/O optional later.

## 9. Benchmark plan (acceptance gates — run before claiming anything)

**References**: 7-Zip 26.06 (`-mx=0,5,9`, LZMA2, incl. `-mmt` off to
expose single-stream decode), WinRAR (default and `-m5`) if available
on the bench machine, plain `zstd` CLI at matching levels. Record
exact versions + command lines in the results file.

**Corpora** (pin by content hash, keep under `bench/` later):
enwik8/enwik9; Calgary + Canterbury (small-file behaviour); Silesia;
a snapshot of Windows SDK/System32 binaries (exe corpus, BCJ);
a source tree (text/code mix, many small files); mixed photo/data set
(already-compressed control). Report per-corpus, never only an average.

**Metrics**: output bytes (ratio vs original and vs 7z-mx9 bytes);
wall MB/s compress and decompress; total CPU-seconds; peak RSS.
Machine spec recorded; ≥3 runs, median.

**Acceptance thresholds** (initial gates; tighten after first data):

| Profile | vs 7z `-mx=9` size | Decompress wall | Compress wall |
|---|---|---|---|
| Fast | ≤ +25% | ≥ 3× faster | ≥ 5× faster |
| Default | ≤ +12% | ≥ 3× faster | ≥ 3× faster |
| Maximum | ≤ +3% | ≥ 2× faster | ≥ 0.8× (parity ok) |
| Ultra | ≤ +1% on text/exe | ≥ 2× faster | no gate (may be slower) |

Failure handling: if Ultra size gate fails, first raise chunk size,
then dict, then consider the sampled trial race; if decompress gates
fail, profile the writer/reorder path before blaming codecs. Publish
per-corpus tables including the corpora where we lose.

**Chunk-size A/B** (one-off, informs §5): same corpus/profile at
chunk ∈ {1,4,16,32,64} MiB → ratio loss curve; pick the knee.

## 10. Native format sketch (for the next agent; not headers yet)

Header (magic `LC01`) · file index (path, size, class, mtime?, XXH64,
chunk-slice map) · chunk table (offset, compressed size, original
size, codec id, filter flags, level/dict params, XXH64) · chunk data.
All integers little-endian, all sizes u64. Version field from day one.
ZIP/7z *reading* is out of scope for the core; ZIP *export* reuses
deflate later if wanted.

## 11. What is NOT done / not verified

- No codec vendored, linked, or benchmarked (§3, §9 are instructions).
- No format implemented; `src/core/` contains only the three
  pure-logic headers above, syntax-checked with
  `g++ -std=c++17 -fsyntax-only`.
- BCJ/delta, classifier, thread pool, I/O, dictionary training, and
  CLI/UI are future work. All speed/ratio figures are estimates.
