# LightCompressor — core

Normative format truth table: `docs\formats-support.md` (do not duplicate
its matrix here; update both in the same change as any format change).
Measured numbers live in `docs\progress.md`; nothing below is a benchmark
claim.

## What is implemented

- `lc_api.h` is the public contract (`compress_paths`, `extract_archive`,
  `list_archive`, `test_archive`, `extract_entries`, CLI entry points).
  Dispatch lives in `container.cpp`: compression routes by output
  extension — `.zip` and the foreign extensions (`.zipx`, `.cab`, `.7z`,
  TAR variants, single-file codecs) go to `formats::archive_write`, and
  everything else, `.lcp` included, goes to the native container.
  Extraction/list/test dispatch by magic sniffing first, with a `.lcp`
  extension fallback to the native parser.
- Native `.lcp` (`container.cpp` header comment is the layout law):
  `LCPVOL01` header, independent chunks with no per-chunk on-disk header,
  file/chunk index, `LCPEND01` footer, all little-endian. Writer emits
  format v3; v2 archives remain readable; v1 is rejected cleanly.
- Per chunk: codec 0=Store, 1=Zstd, 2=Lzma2, plus optional pre-filters
  (byte-delta with distances 1/2/3/4/8, BCJ-x86). Files are grouped by
  content class + extension into chunks (`chunk_plan.h`); oversized
  files split across consecutive chunks. Compression and extraction run
  over a thread pool, one job per chunk.
- Per-block choice (`block_choose.h`): Store profile, empty chunks,
  AlreadyCompressed class and near-max-entropy samples (≥7.95 bits/byte)
  go Store; Maximum/Ultra pick LZMA2 for chunks ≥ the profile minimum
  (1 MiB) unless the caller reports Zstd won the sample; everything else
  is Zstd. BCJ-x86 applies to Executable chunks and delta to
  AudioSamples chunks when the profile allows them.
- Integrity: XXH64 per chunk over the pre-filter payload (the
  extract/test gate), XXH64 per file, and XXH64 over the index in the
  footer. Corruption detection only — archives are not authenticated,
  and there is no password support today (`passwordless` in `lc_api.h`
  is a reserved field).

## Profiles (`profile.h` is law, this is a summary)

| Profile | Chunk | Zstd | LZMA2 (Maximum/Ultra only) |
|---|---|---|---|
| Store | 8 MiB | — | disabled |
| Fast | 2 MiB | level −3, 2 MiB window | disabled |
| Default | 8 MiB | level 9, 8 MiB window | disabled |
| Maximum | 32 MiB | level 19, 8 MiB window | FAST-LZMA2 level 8, 64 MiB dict, BCJ+delta allowed |
| Ultra | 64 MiB | level 19, 8 MiB window (small chunks) | FAST-LZMA2 level 10 high, 128 MiB dict, BCJ+delta allowed |

LZMA2 encoding uses FAST-LZMA2 (`FL2_*`) and decoding the LZMA SDK
decoder; Zstd uses the vendored zstd. Brotli and Deflate exist in the
`Algorithm` enum but are foreign-format codecs, not `.lcp` chunk codecs.

## Linked codecs (core path)

Vendored and compiled by `scripts\build-objects.ps1`: zstd, LZMA SDK,
FAST-LZMA2 for `.lcp` encoding, and xxHash (`XXH64*`). The same script
links the foreign-format set (zlib, libdeflate, bzip2, LZ4 frame, Brotli,
UnRAR) into GUI/CLI/tests — see `src\formats\README-formats.md`.

## Not implemented

Single-volume only (no multi-volume sets, resume-write or repair-scan),
no encryption, no dictionary training. Brotli/deflate are never used for
the native format.
