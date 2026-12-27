# formats — foreign-format interop (`src/formats/`)

Normative format truth table: `docs\formats-support.md` (do not duplicate
its matrix here; update both in the same change as any format change).
This file describes the module shape; that document says what is
supported, read/write, and how it is verified.

## API (`formats.h`, implemented in `formats.cpp` + `rar_reader.cpp`)

- `sniff_format(path)` — magic sniffing. Returns `lcp`, `zip`, `gz`,
  `bz2`, `xz`, `zst`, `lz4`, `7z`, `rar`, `cab`, `iso` (CD001 at 32769),
  or `tar` (ustar at 257, else header-checksum heuristic). Brotli and
  legacy LZMA-alone have no magic: `.br` / `.lzma` extension fallback.
  Unknown → `""`.
- `zip_write(inputs, zip_path, progress, error, zip_method=8,
  zstd_level=3, deflate_level=6, threads=0)` — parallel ZIP writer:
  entries compress independently (libdeflate for method 8, vendored zstd
  for method 93), then local headers + central directory are written
  sequentially.
- `archive_write(inputs, archive_path, effort, threads, progress,
  error)` — extension-driven write dispatch: `.zip` (deflate) / `.zipx`
  (Zstd method 93), `.cab` (MSZIP), `.7z` (solid LZMA2), TAR variants
  (`.tar`, `.tar.gz/.tgz`, `.tar.bz2`, `.tar.xz`, `.tar.zst`, `.tar.lz4`,
  `.tar.br`), and single-file `.gz/.zst/.lz4/.bz2/.xz/.br` (exactly one
  file). `effort` 0–3 maps fast/default/maximum/ultra (Store/Fast→0,
  Default→1, Maximum→2, Ultra→3 in the core dispatch). Anything else is
  a clean "Unsupported output format" error.
- `any_extract` / `any_extract_entries` / `any_list` / `any_test` —
  sniff-dispatched read side for ZIP, TAR and the single-file codecs
  (detecting TAR inside `.tar.*` streams), plus CAB, 7z, ISO and RAR.
  Note: the `lc_api` dispatcher in `container.cpp` only routes
  zip/tar/gz kinds into `any_extract_entries`; other kinds still work
  through `any_extract`/`any_list`/`any_test`.

All processing is in-process: no shell-out to `7z.exe` or any external
tool (no process-creation calls in `formats.cpp`), and RAR is never
written. Extract paths go through `safe_relative` (absolute, drive-letter
and `..` entries rejected); corrupt or truncated input returns `false`
with an English error string. A `false` progress callback aborts the job.

## Linked codecs

`scripts\build-objects.ps1` compiles `formats.cpp` + `rar_reader.cpp`
and the vendored sets, and `scripts\build.bat` links them into the
GUI/CLI/tests/selftest binaries: zstd, LZMA SDK (XZ/7z coders, PPMd,
BCJ, delta), FAST-LZMA2, zlib (gzip), libdeflate (ZIP deflate), bzip2,
LZ4 frame, Brotli, xxHash, and UnRAR 7.3.3 (read-only RAR). That script
is the build-integration record for the vendored source lists.

## Libarchive spike — outcome: SKIPPED (historical)

The original spike found no MSYS2/libarchive on the build machine and
did not vendor it. That is now moot for coverage: the hand-written
readers above cover the formats in `docs\formats-support.md`. The spike
note is kept only as history; do not treat 7z/RAR/TAR.BZ2/TAR.XZ/TAR.ZST
as sniff-only — they are implemented, subject to that table's limits.

## Verification

Support claims are verified by `scripts\test_corpus_matrix.ps1` and
`scripts\test_zip_chain.ps1`, gated in `docs\formats-support.md`.
Re-run them after any codec/container/dispatch change; this README does
not carry its own test log.
