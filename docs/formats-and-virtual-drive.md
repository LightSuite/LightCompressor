# Native format and virtual drive

Living reference. Full 2026-12-26 research (design alternatives, licence/pricing checks, candidate engines) is preserved in `docs\history\formats-and-virtual-drive-research.md` and is not normative where it differs from code.

## `.lcp` native container (implemented: `src\core\container.cpp`, format v3)

- Layout (little-endian): header `LCPVOL01` + version/header size/profile/flags (40 B); independent chunks (no per-chunk on-disk header; sizes/checksums in index); index (file table: UTF-8 `/` names, size, dir flag, content class, per-file XXH64; chunk table: offset, packed/unpacked sizes, codec, filter, slices mapping chunk ranges to `(file, offset)`); footer `LCPEND01` (56 B: index offset/size, total unpacked, index XXH64, version, file/chunk counts).
- Codecs per chunk: Store, Zstd, LZMA2 (FAST-LZMA2 in Maximum/Ultra). Filters before codec: byte-delta (v3 carries distance; v2 distance 1 readable), BCJ-x86 on executables when the profile/class allows.
- Integrity: per-chunk XXH64 over the pre-filter payload gates extract/test; per-file XXH64 stored in the index. Corrupt/truncated input fails cleanly.
- Profiles (chunk size, levels, dictionaries, threads, filters): `src\core\profile.h` is law. Measured support/speeds: `docs\formats-support.md` + `docs\progress.md`.
- Not in code: encryption (field reserved, `passwordless` in `lc_api.h`), multi-volume `.lcp.001` sets, resume-write, repair-scan rebuild, replicated backup footer. Design intent for encryption/volume handling lives in the history research; track as pending in `docs\pending.md`, never advertise as present.

## Foreign formats

Own sniff/extract/write code in `src\formats\` over vendored codecs — libarchive was spiked and rejected (see history; never shell out to external archivers). Normative read/write matrix and its verification suites: `docs\formats-support.md`. Never write RAR (proprietary).

## Virtual drive (not implemented)

No code exists. Standing decision from research: read-only mount only; never a custom kernel driver (signing/WHQL/HVCI cost); ISO/VHD(X) via native Windows mount; archives via WinFsp (GPLv3+FLOSS exception or paid licence) or Dokan (LGPL) behind a licence gate recorded before any spike. Architecture sketch (session, chunk LRU cache with single-flight + prefetch, plaintext cache memory-only) is in the history research §4; open item in `docs\pending.md`.
