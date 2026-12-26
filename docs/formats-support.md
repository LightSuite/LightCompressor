# Format support truth table

Verified by `scripts\test_corpus_matrix.ps1` (deterministic corpus:
20 images + 20 music WAVs + 20 docs = 60 files). Every external fixture
must list/test/extract hash-exact through the app, and every self-write
row (prefix `w-`) must roundtrip through the app AND open in the stock
external reader where one exists (`x-` rows). Benchmarks live in
`scripts\bench_zip.ps1` (integrity-gated; see its CSV report).

| Extension | Read (list/test/extract) | Write | Notes |
|---|---|---|---|
| `.lcp` | Yes | Yes | Native format (parallel chunks, zstd/LZMA2 chooser) |
| `.zip` | Yes (store/deflate/Zstd-93/LZMA-14/PPMd-98, ZIP64) | Yes | Deflate via libdeflate (parallel per entry); encrypted entries: clean unsupported error |
| `.zipx` | Yes (incl. PPMd method 98) | Yes (Zstd method 93) | Stock 7-Zip cannot read method 93; 7-Zip-Zstd/libarchive can |
| `.7z` | Yes (LZMA/LZMA2/PPMd7/copy, BCJ/Delta, solid) | Yes (solid LZMA2) | Writer: single solid folder, plain header; reader: whole-folder in RAM (clean error if huge) |
| `.rar` | Yes (RAR4/RAR5, solid, multi-volume) | **No** | Read-only via vendored UnRAR (freeware, license in third_party/unrar); encrypted entries/headers: clean error, no password support; RAR writing is proprietary and never implemented |
| `.tar` | Yes | Yes | |
| `.gz` | Single file | Yes | Multi-member gzip decoded |
| `.tar.gz`, `.tgz` | Yes | Yes | |
| `.bz2`, `.tar.bz2` | Yes | Yes | Concatenated members decoded (pbzip2-style) |
| `.xz`, `.tar.xz` | Yes | Yes | SDK XzEnc/XzDec; CRC32/CRC64/SHA-256 checks verified |
| `.zst` | Single file | Yes | Multithreaded encode; windowLog 27 at maximum/ultra |
| `.tar.zst` | Yes | Yes | bsdtar-style `./` entries normalized; entry `.`/`./` skipped |
| `.lz4` | Single file (LZ4 frame) | Yes | Vendored LZ4F encoder; linked blocks |
| `.tar.lz4` | Yes | Yes | |
| `.br`, `.tar.br` | Yes | Yes | Concatenated streams decoded; stock 7-Zip has no Brotli (fork only) |
| `.lzma` | Single file (legacy alone format) | No | End-marker streams supported |
| `.cab` | Yes (stored/MSZIP, single cabinet) | Yes (MSZIP) | LZX/Quantum folders and spanned multi-cabinet sets: clean unsupported error |
| `.iso` | Yes (ISO9660 + Joliet + Rock Ridge NM, multi-extent) | No | No checksums exist in ISO; test proves readability |
| `.001` etc. (split volumes) | Yes (.001/.partN/.z01 sets) | No | Volumes are concatenated (spooled) then read as one stream; RAR sets chain inside UnRAR instead |
| `.tz`, `.z`, `.lzh`, `.lz` | No | No | Obscure/legacy; `.lz` (lzop) is GPL and deliberately excluded |

## Integrity torture: the ZIP chain

`scripts\test_zip_chain.ps1` is the corruption tripwire. It builds a
deliberately diverse corpus (20 text files across 10 extensions, 10
audio across 5, 10 images across 5, 10 data files across 5 — all
distinct content), packs a seed ZIP, then chains
zip → 7z → tar.xz → lcp → zipx → zip, extracting after every hop and
SHA256-comparing the full tree against the original manifest. Any
mismatch at any hop is a hard FAIL. Run it after any codec, container
or dispatch change; benchmarks (`scripts\bench_zip.ps1`) reuse the
same integrity gate before quoting speed/ratio numbers.

Installer associations (`kAssocExts`, setup + shell_settings mirrors)
list **only** formats the app really opens (every row marked Yes above
except `.001`, which is too generic to claim globally): every offered
extension really opens. Re-run the matrix after any format change and
update this table in the same commit.
