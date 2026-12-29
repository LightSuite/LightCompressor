# Format support truth table

Normative support matrix. Verified by `scripts\test_corpus_matrix.ps1` (60-file deterministic corpus): every external fixture must list/test/extract hash-exact, every self-write row (`w-`) must roundtrip in-app and open in the stock external reader where one exists (`x-` rows). Benchmarks: `scripts\bench_zip.ps1` (integrity-gated). Re-run the matrix and update this table in the same change as any format change.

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

Integrity tripwire: `scripts\test_zip_chain.ps1` chains zip → 7z → tar.xz → lcp → zipx → zip over a diverse corpus, SHA256-verifying the full tree after every hop; run it after any codec/container/dispatch change.

Installer/Options associations, Explorer open-with/context-menus and the browse fallback all read the shared supported list in `src\assoc_support.h`: read+write formats above plus read-only `.rar`, `.lzma` and `.iso` (browsing/extraction only; `.rar/.lzma/.iso` are not write formats), with `.001` recognized for shell browsing but not offered as a default association (too generic to claim globally). Unsupported `.tz/.z/.lzh/.lz` are deliberately absent from every offer list, so Windows never routes them to LightCompressor.
