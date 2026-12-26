# formats — foreign-format interop (`src/formats/`)

Implements `formats.h` exactly: `sniff_format`, `zip_write`, `any_extract`,
`any_list`, `any_test`. Streaming only; no whole archive is held in memory.
Never shells out to `7z.exe` or any external tool. Never writes RAR.

## Supported

| Kind | Sniff magic | Read (list/extract/test) | Write |
|---|---|---|---|
| ZIP (`PK\x03\x04`, empty `PK\x05\x06`) | yes | store + deflate, ZIP64 (central/local/EOCD), data-descriptor entries tolerated via central sizes, CRC + size verified | store (empty/dir) + deflate (zlib level 6, raw), ZIP64 extra when sizes/offset overflow, UTF-8 name flag (bit 11), directory entries, seek-back header fill (no data descriptors), recursive walk |
| TAR (plain) | `ustar` at 257, else header-checksum heuristic | ustar prefix, GNU longname (`L`), PAX (`x`/`g`: `path`, `size`), dirs, regular files; links listed/skipped on extract | — |
| GZ single file | `1F 8B` (+ first decompressed block is not a TAR header) | name from gzip `FNAME` header, else archive base name minus `.gz`/`.tgz`; multi-member gzip continued; trailer CRC enforced by zlib | — |
| TAR.GZ | `1F 8B` + TAR header in first decompressed block | streamed TAR over own inflate (`windowBits 31`) | — |
| LCP | `LCPVOL01` | sniff only here (native reader lives in core) | — |
| BZ2, XZ, ZST, 7Z, RAR, ISO | sniffed (`BZh`, `FD 37 7A`, `28 B5 2F FD`, `37 7A BC AF 27 1C`, `Rar!`, `CD001` @32769) | **unsupported** — clean English error, `false` | — |

Path traversal protection on every extract path (ZIP, TAR, GZ): entries that
are absolute, carry a drive letter, or contain a `..` component are rejected
before anything is written for that entry; partial output files are removed
on any error/cancel. Corrupt or truncated input returns `false` with an
error string — never a partial success.

Progress/cancellation: `zip_write` reports uncompressed bytes done/total;
ZIP extract/test reports by uncompressed bytes; TAR/GZ streaming reports by
underlying archive bytes consumed. A `false` callback return aborts, deletes
the partial output archive/file, and sets error `Cancelled.`.

## libarchive spike — outcome: SKIPPED

Time-boxed spike performed during this implementation:

- `C:\msys64` does not exist on this machine: no pacman, no
  `archive.h`, no `libarchive.a` (UCRT64 or MinGW64) to link against.
- Vendoring and building libarchive + its MinGW dependency chain
  (expat/libxml2/nettle/openssl/xz/zstd/bzip2) from source does not fit the
  spike budget and risks exactly the static-link pain `plan.md` flags.
- The system `tar.exe` (bsdtar/libarchive 3.8.9) and `7z.exe` exist, but
  shipped code must never shell out to them (distribution, parsing, AV
  false positives), so they were used only to *create test archives*.

Consequence: 7z/RAR reading and TAR.BZ2/TAR.XZ/TAR.ZST stay sniffed-but-
unsupported until either (a) an MSYS2 UCRT64 static libarchive + headers are
vendored pinned, or (b) hand-written minimal readers for those containers
land. Do not advertise those formats as readable until then.

## Build integration (for the parent `scripts/build.bat`)

Add `src/formats/formats.cpp` plus the vendored zlib translation units
(their own `#include "zlib.h"` resolves relative to `third_party/zlib/`;
`formats.cpp` includes `../../third_party/zlib/zlib.h`, so **no extra `-I`
is required**):

```
src\formats\formats.cpp
third_party\zlib\adler32.c
third_party\zlib\crc32.c
third_party\zlib\deflate.c
third_party\zlib\inflate.c
third_party\zlib\inffast.c
third_party\zlib\inftrees.c
third_party\zlib\trees.c
third_party\zlib\zutil.c
```

No new defines. No new link libraries (`libstdc++fs` is not needed with
GCC 16; `std::filesystem` is in the standard library). `uncompress`,
`infback`, `compress`, `gzread`/`gzwrite` etc. are intentionally excluded —
this code uses only streaming `deflate`/`inflate` + `crc32`.

## Verified in TEMP (phase 1, test exe linked formats.cpp + zlib above)

- `zip_write` roundtrip (dirs, empty file, 200 KB repetitive file, binary
  0..255, unicode filename) → own list/test/extract; SHA-256 of every
  extracted file equal to the originals (`Get-FileHash`).
- System 7-Zip 26.06 `t` on our ZIP: `Everything is Ok`, exit 0.
- System `tar.exe` (bsdtar 3.8.9) archives `sys.tar` and `sys.tar.gz`,
  and a 7-Zip-created ZIP: sniff/list/test/extract all OK, hashes equal.
- Single-file `.gz`: correct name + content.
- PAX tar.gz with a 120-char filename: correct long name extracted.
- Empty ZIP: sniff `zip`, test/extract OK.
- Corrupt byte in ZIP deflate data and in TAR.GZ mid-stream, and a
  truncated ZIP: `any_test` returns false with a clean error.
- Traversal ZIP (`../evil.txt`, `C:/evil2.txt`): extract rejected,
  nothing written outside the destination.
- Sniff-only magics (crafted): `lcp`, `zst`, `rar`, `iso` all detected.
- Unsupported clean errors: `bz2`, `xz`, real `.7z` all return false.
  - TAR.GZ corruption was caught by header checksum; gzip trailer CRC is
    also enforced by the drain-to-stream-end in the GZ/TAR reader.
