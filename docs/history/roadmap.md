# LightCompressor — Roadmap

Companion to `formats-and-virtual-drive.md` (format matrix, .lcp design,
encryption, virtual-drive research). This file is the phased plan.
Nothing here is implemented yet; phases are gates, not dates.

Global rules for every phase:

- Native `.lcp` write is the flagship; foreign formats are adapters.
- No kernel driver of our own, at any phase (see formats doc §4).
- Each phase ends with the repo's own checks passing (build + tests)
  and a plain statement of what was *not* verified live. Live-session
  delivery (install/relaunch) is a separate, parent-session step.

## Phase 0 — Spikes and decisions (throwaway code allowed)

Goal: kill the two biggest unknowns before any product code.

1. **libarchive spike**: static-build libarchive (+ zlib, bzip2, xz,
   zstd, lz4, expat/xml2 as needed) under the project's MinGW
   toolchain via CMake (prefer MSYS2 ucrt64 packages first, source
   build second). Record: build steps, binary size with/without each
   filter, which of ZIP/7Z/RAR(read)/TAR/ISO/CAB/LHA read+write smoke
   tests pass on sample files. Decision point: libarchive vs custom
   minimal engine (formats doc §2.1).
2. **Crypto spike**: AES-256-GCM + KDF through Windows CNG
   (BCrypt): PBKDF2-HMAC-SHA256 path is the zero-dependency baseline;
   measure Argon2id implementation cost only if PBKDF2 is rejected.
   Decide chunk hash (SHA-256 vs BLAKE2b-256).
3. **Licence decision**: record LightCompressor's licence. This gates
   the Phase 3 virtual-drive choice (WinFsp FLOSS exception vs Dokan
   LGPL vs paid WinFsp licence). *(Gate, not blocker for MVP.)*
4. **Extension check**: confirm `.lcp` is free enough to use
   (formats doc §1.1); otherwise fall back to `.lcpa`.

Exit criteria: spike results written down (sizes, timings, decisions),
engine chosen, crypto approach chosen. Spike code is deleted or kept
only as tests — it does not become the product by accretion.

## Phase 1 — MVP

Scope: a working compressor users can trust with real files.

**Core**

- `.lcp` writer/reader per formats doc §1: 4 MiB default chunks
  (configurable), zstd default codec, xz/lzma2 + store + deflate
  options, seekable footer + index, multi-volume write/read
  (`.lcp.001…`), per-chunk hashes, repair-scan read (footer lost ⇒
  rebuild partial index), resumable write after interruption.
- AES-256-GCM encryption with encrypted index (header encryption
  always-on) — password prompt, wrong-password detection via index
  tag, per-chunk nonce discipline (formats doc §3.1).
- Parallel extract across chunks; progress per file and per chunk.

**Foreign formats (via the Phase 0 engine)**

- Write: `.zip` (deflate/store, ZIP64) for compatibility.
  (tar.*/7z/iso write only if smoke-tested in Phase 0 — otherwise
  they are Phase 2.)
- Read: ZIP, 7Z, RAR (v4/v5, best-effort), TAR + gz/bz2/xz/zst/lz4
  single-stream filters, ISO9660, CAB, LHA/LZH. Encrypted ZIP/7z/RAR
  read with password prompt.
- Explicitly out: ARJ, WIM (no engine support — Phase 2 candidates),
  RAR/CAB/ARJ *write* (never / not applicable).

**UX surface (smallest useful)**

- GUI: add (files/folders → .lcp/.zip, compression level, password,
  split size), open/list, extract (with per-file selection).
- CLI: `create`, `list`, `extract`, `test` (verify hashes/tags) —
  scriptable exit codes, no interactive prompts when piped
  (password via flag/env/stdin only, documented).
- Explorer context menu: *Compress*, *Extract here*, *Open* —
  registration for `.lcp` + the read formats.

Exit criteria: round-trip tests (create → test → list → extract →
hash-compare) for .lcp (plain + encrypted + multi-volume + resume +
repair) and ZIP; foreign-read test corpus (one sample per format,
incl. one encrypted and one solid 7z); corrupt-chunk test proving
only affected files fail.

## Phase 2 — v1 hardening and breadth

- **Write breadth** (only what passed smoke tests): tar.gz/tar.xz/
  tar.zst, 7z write (unencrypted), ISO write if libarchive's limited
  writer meets our bar. Each new write format ships with its own
  round-trip test before it is advertised.
- **ARJ/WIM read** via an adapter spike: wimlib (LGPL) for WIM and an
  optional user-installed 7-Zip fallback for ARJ — both behind the
  same internal reader interface, both *optional* (absence is a clean
  "format not supported" error, never a crash). Revisit only if user
  demand justifies the footprint/licence.
- **Performance**: chunk-size benchmarking on real corpora (decide
  1/2/4/8 MiB default with data), multi-thread compression, prefetch
  on extract, large-file (>4 GiB, >100 GiB) tests.
- **Robustness**: fuzz the index/footer parsers; adversarial names
  (path traversal `../`, absolute paths, reserved device names,
  trailing dots/spaces) rejected or sanitised on extract — a test each.
- **UX polish**: archive properties (codec, ratio, chunk count,
  encryption state), drag-and-drop, recent archives, settings
  persistence. Native ISO/VHD *Mount* context-menu integration
  (delegate to Windows, formats doc §4.1e) — cheap, no driver.
- **Decisions locked**: final chunk size, KDF (Argon2id vs PBKDF2),
  .lcp format version 1 freeze (any later change = version 2, old
  files must still open).

Exit criteria: v1 = Phase 1 feature set + breadth above, test corpus
green, format v1 documented in-repo, licence recorded (Phase 1 gate),
and the **virtual-drive gate decision** taken (WinFsp FLOSS fit?
Dokan? paid licence? defer?) — Phase 3 does not start without it.

## Phase 3 — Virtual drive (read-only browse mount)

Precondition: Phase 2 exit criteria, licence decision recorded,
signed-driver consumption path chosen (WinFsp preferred, Dokan
fallback — formats doc §4.2). No custom kernel driver at any point.

1. **Provider spike (throwaway)**: mount a trivial read-only tree
   (in-memory files) via the chosen library; measure Explorer browse,
   open/read latency, unmount cleanliness, behaviour with HVCI/
   Secure Boot machines (third-party signed driver should just load).
   Confirm installer/redistribution terms work for our packaging.
2. **Archive session**: index-at-mount for .lcp (direct) and foreign
   formats (one libarchive scan into the same in-memory file→range
   map); drive-letter assignment UX (auto-free-letter + picker);
   volume label/serial stability; password-at-mount for encrypted.
3. **Random-access reader + chunk cache**: positional I/O,
   single-flight chunk loads, LRU plaintext cache (configurable,
   default ~256 MiB, memory-only, zeroised on unmount), sequential
   prefetch; solid-block formats served at block granularity with
   documented slowness (formats doc §4.4).
4. **Correctness edges**: unsupported ops return read-only-media
   errors (never hang); archive file changed on disk ⇒ stale session
   + remount required; illegal Windows names ⇒ sanitise-with-mapping
   or refuse-with-reason (decide in spike, test both paths);
   simultaneous mounts isolated per session process.
5. **Packaging**: bundle the third party's *unmodified* signed
   installer/driver flow (WinFsp exception terms / Dokan LGPL
   notices as applicable); our installer must not re-sign or patch
   their driver. Uninstall removes our helper + sessions; driver
   removal follows the vendor's mechanism.

Explicitly out of Phase 3: writable mounts (write-back into chunks),
kernel driver of our own, ProjFS drive mounting (folder projection is
a separate experiment, not this phase), mounting solid archives with
byte-level random access (physically unavailable — block-granular only).

Exit criteria: browse/read/execute-from-mount works for .lcp, ZIP and
ISO-backed sources on a clean Windows 11 VM (Secure Boot + HVCI on),
chunk-cache numbers recorded, licence notices shipped, and user-facing
copy that states plainly this is a read-only browsing mount.

## Phase 4+ — Candidates (only if Phase 3 succeeds)

- Writable .lcp overlay (copy-on-write chunks appended to the archive,
  index rewritten on commit) — still no kernel code; the FS provider
  gains a write path only for .lcp, never for foreign formats.
- Folder-based ProjFS projection as an alternative "browse in place"
  surface (no drive letter, no third-party driver) if users ask for it.
- ARJ/WIM if Phase 2 deferred them and demand persists.
- Anything requiring WHQL/kernel work stays out unless the project
  gains a funded driver effort — recorded here so it is a decision,
  not an accident.

## Non-goals (all phases)

- No shelling out to third-party archiver executables in the core path.
- No writing RAR, ARJ, or proprietary formats.
- No silent name mangling, no partial-extract presented as success.
- No plaintext temp files for encrypted archives (extract targets are
  the user's explicit choice; internal caches stay in memory).
