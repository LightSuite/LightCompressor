# LightCompressor — Formats and virtual drive

Status: research / design proposal. No code exists yet.
Date: 2026-12-26. Versions and prices below were checked on the web on that
date; items marked *(unverified)* were not built or measured locally.

Safe-testing note: this document is static research only. Nothing was
launched, installed, mounted, or tested live.

## 1. Native container format

### 1.1 Name and extension

Recommended: **`.lcp`** — *LightCompressor Pack*.

Justification:

- Short (3 letters), matches the product name, easy to type and to
  associate in Explorer/Register (`ProgId LightCompressor.lcp`).
- Does not collide with the obvious generic words (`zip`, `7z`, `rar`,
  `tar`) and reads as a proper name rather than a codec.
- The extension alone must never be trusted — detection is by magic
  bytes (below), because users rename files.

Alternatives considered and rejected: `.lc` (too generic, likely taken),
`.lca` (reads as "local certificate authority"), `.lightpack`
(unwieldy), `.lzip` (an existing, different format — `lzip`).

*(Unverified)*: a quick search found no dominant `.lcp` archive format,
but a full collision/trademark check was not done. If a conflict appears,
fall back to `.lcpa`.

### 1.2 Design goals (what the format must give us)

1. Native write is the flagship feature, so the format must be ours,
   documented, and versioned — no third party can break it.
2. **Random access** to any file and any byte range without scanning
   the whole archive (needed for parallel extract, resume/repair, and
   later for the virtual drive).
3. **Parallel extraction**: independent chunks decompress on separate
   threads with no shared decoder state.
4. **Repair / resume**: a damaged or truncated volume loses only the
   affected chunks; an interrupted write can be resumed or verified
   chunk-by-chunk.
5. **Encryption that authenticates** (unlike legacy 7z CBC, §3).
6. **Multi-volume** from day one, even if the UI exposes it late.
7. Streamable write: we must not need the whole input in memory, and
   ideally not need a seekable output for the common case — but the
   index design below assumes a seekable file for the fast path and
   degrades gracefully (sidecar index) otherwise.

### 1.3 Layout

```
+-------------------------------------------------------------+
| Volume header (fixed, per volume)                            |
|  magic "LCPVOL01", format version, volume no., flags, ...    |
+-------------------------------------------------------------+
| Chunk 0 data  (packed: [codec] -> [encrypt] -> bytes)      |
| Chunk 1 data                                                 |
| ...                                                          |
+-------------------------------------------------------------+
| Chunk index (may be split into index blocks, §1.5)           |
+-------------------------------------------------------------+
| Footer (fixed size, replicated: primary + backup)            |
|  index offset/length, index hash/tag, KDF params, volumes,   |
|  total sizes, format version, magic "LCPEND01"               |
+-------------------------------------------------------------+
```

Volumes after the first carry the same volume header; only the **last**
volume carries the authoritative footer/index. Every volume repeats a
minimal "volume map" (volume id, expected length, hash of volume
header) so a reader can assemble a set and detect a missing/swapped
volume. If the last volume is missing, earlier volumes are still
parseable chunk-by-chunk (repair mode, §1.6) — the chunk headers are
self-describing enough for a scan.

### 1.4 Chunking — the core decision

- Input is cut into **independent chunks** of uncompressed data.
  Default target: **4 MiB** uncompressed per chunk, configurable
  256 KiB – 16 MiB. Smaller chunks = finer random access, worse ratio
  and more index overhead; 4 MiB is the usual sweet spot *(unverified —
  to be benchmarked)*.
- Each chunk is compressed **independently** (no solid blocks across
  chunk boundaries) with one codec: `store`, `deflate` (compat),
  `zstd` (default), or `xz/lzma2` (max ratio). Codec choice is per
  archive (stored in the index), not per chunk, to keep the header
  small — per-chunk override only for `store` (already-compressed data
  such as JPEG/MP4/zip members, detected per file).
- Files are packed sequentially into the chunk stream; a file may span
  chunks, and a chunk may contain the tail of one file and the head of
  the next. The file table (§1.5) maps `(file_id, file_offset)` to
  `(chunk_id, chunk_offset)`, so random access is arithmetic, not a scan.
- Solid compression across files (7z-style) is **rejected for .lcp**:
  it maximises ratio but destroys random access and parallel extract,
  which are the reasons this format exists. Users who want max ratio
  can pick xz/lzma2 chunks and a large chunk size.

Per-chunk header (packed data is preceded by, or indexed by):

| Field | Size | Notes |
|---|---|---|
| chunk_id | u64 | monotonic, never reused |
| packed_offset / packed_len | u64 each | absolute in the volume set |
| unpacked_len | u32 | 0 only for the terminal chunk |
| codec_id, flags | u8 each | encrypted? stored? |
| chunk_hash | 32 B | SHA-256 (or BLAKE2b-256) of the *unpacked* chunk |
| nonce/tag | 12 B + 16 B | only when encrypted (§3) |

### 1.5 Index and footer

The index lives at the end (seekable read: open, read footer, seek to
index, done — listing a 100 GB archive is fast). It contains:

- **File table**: per file — name (UTF-8; also store UTF-16LE on
  Windows? decision: UTF-8 only, names are validated on extract),
  size, timestamps, attributes, first chunk + offset, CRC-32/64 and
  SHA-256 of the unpacked file, symlink/junction targets.
- **Chunk table**: one entry per chunk (§1.4 fields).
- **Volume table**: per volume — id, length, packed byte range.
- **Archive metadata**: creation time, tool version, comment (optional,
  length-prefixed so it can be skipped).

For very large archives the index is split into **index blocks**
(e.g. one block per 64k chunks), each block hash-chained into the
footer, so listing can be lazy and a corrupt block does not invalidate
the rest. The footer holds: index offset+length, index SHA-256 (or
AEAD tag when encrypted), backup-footer offset, volume count, format
version, KDF parameters (§3), and a final magic. The footer is written
**twice** (primary at EOF, backup immediately before it) and updated
in place during a resumable write, so a crash mid-write leaves a
parseable archive whose last footer describes all complete chunks.

### 1.6 Repair and resume

- **Resume write**: because chunks are independent and each completed
  chunk is fsynced before the in-place footer update, an interrupted
  creation can be resumed by appending from the next chunk. This needs
  a `--resume` pass that re-reads the footer, trusts only chunks whose
  hash verifies, and truncates anything after them.
- **Repair read**: if the footer/index is lost, a scan mode walks
  volume/chunk headers, verifies per-chunk hashes, and rebuilds a
  partial index. Files touching a damaged chunk are reported, others
  extract normally. This is only possible because chunks are
  self-describing and hashes are per chunk, not per archive.
- Per-chunk hash failure during normal extract = that chunk (and any
  file range inside it) fails; the rest of the archive is unaffected.
  Error messages must name the file and chunk, not just "CRC failed".

### 1.7 Multi-volume

- Split size is user-chosen (e.g. 700 MB / 4.5 GB presets, or fixed MiB).
- Naming: `name.lcp.001`, `name.lcp.002`, … (last volume also `.lcp`
  is *not* used — uniform suffixes avoid "which one is the archive?"
  confusion and match 7z/RAR behaviour). Single-volume archives are
  just `name.lcp`.
- The volume table in the footer is authoritative; file-name order is a
  hint for when a volume is renamed. Missing volume = clear error
  listing which part is needed, with the option to extract the files
  that do not touch it (§1.6).

## 2. External format support

### 2.1 Candidate engines

**(a) libarchive (recommended engine for foreign formats).**
BSD-2-Clause core (some files BSD-3/public-domain; BLAKE2 triple-
licensed — keep the notices). C library, CMake, explicitly supports
Windows incl. MinGW. Static linking pays only for enabled formats.
MSYS2 (mingw-w64-ucrt64) ships current libarchive (3.8.x seen in
search results) plus zlib/bzip2/xz/zstd/lz4 — that is the low-pain
route on MinGW; building every dependency from source with CMake is
the fallback and is real work (expat, libxml2, nettle/openssl links
vary by config). *(Unverified: no local build was attempted in this
research; binary-size impact with all filters static is estimated
2–5 MB stripped — measure before committing.)*

Hard limits that shape the design:

- libarchive is **streaming**: "no built-in support for random access
  nor for in-place modification". Listing = full scan; extracting one
  file from a solid 7z = decompress from the start of its block.
  Mitigation: when opening a foreign archive for listing/virtual-drive
  use, do one scan and cache a LightCompressor index (sidecar or in
  memory) mapping files to byte ranges where the format allows it
  (zip, tar, cab, iso); for solid formats accept block-granular access.
- Read here, write there: it cannot write RAR, CAB, ARJ or WIM.

**(b) 7-Zip SDK / command coupling (avoid).**
Shelling out to `7z.exe` is rejected for the core: another binary to
distribute and keep in sync, stdout parsing, AV/DRM false positives,
and a GPL tool in the loop. Embedding the 7-Zip SDK is large C++,
effectively MSVC-oriented, and still leaves patch ownership with us.
Acceptable only as an *optional, user-installed* fallback for exotic
reads (ARJ/WIM) in a later phase — never as the MVP engine, and never
required for .lcp.

**(c) libzip.** BSD, seekable, read/write ZIP only, with AES support.
Good ZIP engine, but redundant if libarchive already reads/writes ZIP.
Revisit only if libarchive's ZIP writer proves inadequate (ZIP64 edge
cases, append/). Not MVP.

**(d) Custom minimal.** Own ZIP/TAR writer + zstd/xz/zlib/bzip2 codecs.
Smallest footprint and no surprises, but RAR/7z/CAB/ISO reads are
months of work. This is the *fallback* if libarchive static/MinGW
proves painful: ship .lcp + ZIP + TAR.* first, defer the rest. Do not
decide now — spike libarchive first (Roadmap, Phase 0).

### 2.2 Matrix

R = read, W = write, via libarchive unless noted.
"Codec" rows are single-file streams, not containers.

| Format | Read | Write | Notes |
|---|---|---|---|
| **.lcp (native)** | ✅ own reader | ✅ own writer | §1; zstd default, xz/lzma2 optional, store, deflate for compat |
| ZIP (incl. ZIP64, zip64 extra) | ✅ libarchive | ✅ libarchive | MVP compat write. Deflate/store only for max compat; bzip2/zstd-in-zip methods break old readers — do not use by default |
| 7z | ✅ libarchive | ✅ libarchive | libarchive writes plain 7z; encrypted-7z *write* is not relied on (our encrypted write is .lcp). Solid blocks: no byte-random-access |
| RAR (v4/v5) | ✅ libarchive, mostly | ❌ (proprietary / no writer) | Some RAR5 features may fail; never promise 100%. No RAR write, ever |
| TAR / PAX / GNU tar | ✅ | ✅ | + filters below; `tar.<ext>` trivially follows |
| GZIP (.gz) | ✅ filter (zlib) | ✅ | single stream; `.tar.gz` = TAR+GZIP |
| BZIP2 (.bz2) | ✅ filter | ✅ | single stream |
| XZ / LZMA (.xz) | ✅ filter (liblzma) | ✅ | single stream; also our .lcp max-ratio codec |
| ZSTD (.zst) | ✅ filter | ✅ | needs libzstd linked in; single stream |
| LZ4 (.lz4) | ✅ filter | ✅ | single stream; fast, worse ratio |
| ISO9660 (Joliet/RockRidge) | ✅ | ✅ limited | write via libarchive is limited; treat ISO *write* as post-MVP. Read is solid |
| CAB | ✅ libarchive | ❌ | read-only is the industry norm |
| ARJ | ❌ libarchive has none | ❌ | Legacy. Read only via optional external 7-Zip in a post-MVP phase (§2.1b), or skip. Do not write ARJ |
| LHA/LZH | ✅ libarchive (read) | ❌ | Legacy read, same rationale as ARJ for write: none |
| WIM | ❌ libarchive has none | ❌ | Needs wimlib (LGPL) or 7-Zip. Post-MVP candidate: read-only via wimlib if licensing/footprint acceptable *(unverified)* |

Also available essentially free from libarchive, not marketed:
cpio, ar, xar, mtree, WARC read. Keep them hidden or expert-only;
every extra format is a test obligation.

### 2.3 Recommended MVP scope

- **Write**: `.lcp` (native, encrypted or not), `.zip` (compat).
  Everything else write-capable in libarchive (tar.*, 7z, iso) is
  "free" but only **advertised/tested** after its own smoke tests pass.
- **Read**: ZIP, 7Z, RAR, TAR + gz/bz2/xz/zst/lz4 filters, ISO, CAB,
  LHA/LZH — i.e. what libarchive gives us once built. ARJ and WIM are
  explicitly **not** MVP; they are the first post-MVP additions,
  behind an adapter interface so the engine can be swapped.
- **Engine abstraction**: all foreign-format access goes through one
  internal interface (`IArchiveReader`/`IArchiveWriter`-style,
  streaming in, entries out) so swapping libarchive for a custom
  minimal engine (§2.1d) touches one adapter, not the UI/core.

## 3. Encryption

### 3.1 .lcp: AES-256-GCM per chunk

- Cipher: **AES-256-GCM** (AEAD) — confidentiality *and* authentication
  per chunk. Wrong password or flipped bit = tag failure at that chunk,
  a clean error, not garbage output followed by a CRC mismatch.
- Key hierarchy: password → KDF → master key. Per chunk:
  `nonce = random 96-bit, stored with the chunk` (never derived only
  from chunk_id — a re-created archive must not reuse a nonce under the
  same key). Chunk hash (§1.4) is over plaintext and is *in addition
  to* the GCM tag (hash = integrity/repair, tag = authenticity).
- KDF: preferred **Argon2id** if a small, auditable implementation is
  acceptable (extra dependency — decide in Phase 0 spike); fallback
  **PBKDF2-HMAC-SHA256** with a high iteration count (OWASP currently
  recommends ~600k for this construction *(verify at implementation
  time)*) using only Windows CNG (`BCrypt`) — zero new dependencies.
  Either way: random 128-bit salt in the footer, parameters stored in
  the footer so they can be raised later without breaking old files.
- **Header/index encryption**: the index (file names, sizes, chunk
  table) is encrypted with a separate derived key and AEAD-tagged;
  the footer then contains only salt/KDF params/nonce/tag/verifier.
  Listing an encrypted .lcp requires the password — same guarantee as
  7z's `-mhe=on`, but always-on (no unencrypted-names footgun).
  Password *verification* = successful index AEAD open; report
  "wrong password" before touching any chunk.
- Implementation via Windows CNG (`BCryptGenRandom`, `BCryptKeyDerivation`,
  AES-GCM) keeps us dependency-free on Windows; a portable fallback
  (e.g. a small public-domain AES-GCM) is a Phase-0 decision if CNG
  ergonomics hurt.

### 3.2 Contrast with 7z (for reading 7z we inherit its scheme)

7z uses AES-256 in **CBC** mode with an iterated SHA-256 KDF
(2^19 ≈ 524k rounds default) and **no authentication tag**: a wrong
password is detected only when decompression/CRC fails downstream.
Header encryption exists but is *optional* (off by default in GUI
terms; `-mhe=on` needed), so by default names/sizes leak. CBC's
tampering is unauthenticated — modified ciphertext produces modified
plaintext that may still decompress. None of this is a reason to
*fail* reading 7z; it is why we do not copy the scheme for .lcp.

### 3.3 Password-protected foreign reads

Encrypted ZIP (traditional PKZIP and WinZip AES) and encrypted RAR/7z
reads come from libarchive; password prompt plumbing is ours. We must
not promise to *write* encrypted ZIP/7z in MVP — passwords on write
are a .lcp feature.

## 4. Virtual drive (Phase 3+, post-MVP — research only)

Goal: mount an archive or ISO as a logical drive letter, Virtual
CloneDrive-style, so Explorer and any app can browse/execute/read
files without extracting. Read-only is the only sane v1 target:
writing back into compressed chunks means recompression, index
rewrites, and partial-chunk rewrites — a separate product.

### 4.1 Mechanisms, honestly

**(a) Custom kernel driver — reject for this project.**
Two sub-options, both bad for a solo/small team:

- *Minifilter*: intercepts an existing filesystem/volume. Wrong shape
  for "archive as drive": there is no underlying volume to filter, and
  synthesising one via a filter is contortion.
- *Virtual disk / storage port driver*: the honest equivalent of
  CloneDrive — presents a block device, Windows mounts a filesystem
  (e.g. UDF/ISO9660/CDFS) on top. Correct semantics for ISO, wrong for
  ZIP/7z/.lcp (they are not block devices; every logical block read
  becomes a chunk decompress + cache lookup in kernel or a usermode
  round-trip). Kernel decompression code, crash = BSOD, and the full
  signing/WHQL burden below. Only justified if we were shipping a
  commercial optical-drive emulator — we are not.

Driver signing reality (checked 2026-12-26): since Windows 10 1607,
kernel drivers on Secure-Boot retail systems must be Microsoft-signed.
Paths: **attestation signing** (EV cert + Hardware Dev Center account,
no HLK, but since Dec 2023 attestation-signed drivers can no longer be
published to Windows Update for retail — usable when distributed via
your own installer) or **WHCP/HLK certification** (full hardware lab
kit testing, required for Windows Update publication; Microsoft has
announced that from H2 2027 production retail drivers must go through
WHCP). EV certificates run roughly **$300–600+/yr** depending on CA
(seen: SSL.com ~$299/yr on multi-year terms; DigiCert/GlobalSign
higher) *(prices move; verify before budgeting)*, plus the Partner
Center/Hardware Developer Program registration. HVCI (memory
integrity, on by default on many Windows 11 installs) additionally
requires NX-clean, HVCI-compatible driver code — another reason a
hand-rolled kernel filesystem is the most expensive path. A custom
kernel driver is therefore a **no** for Phase 3; revisit only with a
funded driver team.

**(b) WinFSP — recommended (with a licensing condition).**
Windows File System Proxy: a signed kernel FSD + user-mode DLL; our
code is a normal user-mode process implementing callbacks
(create/open/read/directory enumeration/…). Latest seen: **v2.2
(2026)** (`winfsp-2.2.26323.msi`), actively maintained, installer ships
a Microsoft-signed driver — *we ship no kernel code and sign nothing*.
Read-only archive mounting maps naturally: enumeration from our index,
`Read` = seek into the chunk cache (§4.3), no writes to implement.

Licensing — the catch, often misstated as "LGPL": WinFsp is
**GPLv3 with a special exception** that permits linking the platform
DLL and redistributing the unmodified installer **only for FLOSS**
software (Free Software Definition / Open Source Definition compliant)
that carries the copyright notice and is not mixed with proprietary
code. Commercial/closed-source use needs the paid commercial licence
(seen 2026: ~USD 2,400/3 yr individual, ~USD 6,000/3 yr organisation).
So: if LightCompressor is open-source under a FLOSS licence, WinFsp is
usable under the exception; if it ever goes closed-source, budget the
commercial licence *before* designing around WinFsp. This decision
gates Phase 3 and must be made (and recorded) before Phase 3 starts.

**(c) Dokan — viable alternative, weaker than WinFsp for us.**
Dokany (current 2.x line, e.g. 2.3.1.x seen) is **LGPL** for the
user-mode library *and* driver, MIT for tools/samples — friendlier
licensing than WinFsp (dynamic linking keeps our code's licence
separate; no FLOSS-only restriction). Same architecture class as
WinFsp: signed driver + user-mode callbacks. Downsides vs WinFsp:
smaller ecosystem, historically more protocol quirks (its own
network-provider DLL, `dokannp3`, for drive-letter mounting), and FUSE
wrapper maturity. Dokan is the fallback if WinFsp's GPL-exception
terms don't fit but a user-mode mount is still wanted, and the
licence-first choice if the product must stay licence-free.

**(d) ProjFS — not a virtual drive.**
Microsoft's Projected File System is a *projection* API over a local
directory (virtualization root) on NTFS/ReFS: it synthesises
placeholders and hydrates file data on open, designed for VFSForGit-style
huge repos. It is **not** a general FUSE replacement: no drive-letter
device of your own, no interception of arbitrary filesystems, writes
become local files under the root (so we would be *caching extracted
data on disk*, with quota/eviction problems), and no progress/offline
UX signals. It could serve a narrower future feature ("browse archive
contents in place under a folder, hydrate on open") with zero driver
signing — worth a spike only if a folder-based mount is acceptable.
It does not satisfy "logical drive".

**(e) Native Windows image mount — use it, don't reinvent it.**
`Mount-DiskImage` / Explorer *Mount* handles **ISO** (optical, read-only),
and **VHD/VHDX/VHDSet** (admin for VHD) natively, assigning a drive
letter with no driver of ours. For `.iso` (and compatible `.img`) this
is strictly better than any third-party mount: zero install, zero
signing. For ZIP/7z/RAR/.lcp there is no native path — thatgap is what
(b)/(c) would fill. WIM is serviced via DISM (`Mount-WindowsImage`),
not a drive mount for browsing arbitrary content.

### 4.2 Recommendation

1. **ISO/IMG/VHD(X)**: delegate to the native Windows mount (§4.1e).
   Our contribution: context-menu/UX integration only.
2. **Archives (.lcp, ZIP, 7z, RAR, TAR…, CAB)**: **WinFsp** read-only
   mount, *conditional* on the FLOSS/GPL-exception fit (§4.1b); if that
   fit fails, **Dokan** (LGPL) as the alternative. Decision recorded as
   an architecture gate at the end of Phase 2 — not before.
3. **Custom kernel driver**: no. (Cost, WHQL/HVCI burden, BSOD blast
   radius, no benefit over WinFsp for read-only archives.)
4. **ProjFS**: no for drive mounting; optional future folder-projection
   experiment only.

### 4.3 Architecture (WinFsp/Dokan path)

```
Explorer / apps
      │  drive letter  e.g.  L:\
┌─────▼──────────────────────────────────────────────────────┐
│ Mount service (user-mode, our process)                      │
│  FS callbacks: GetInfo, EnumDir, Open, Read, Close, ...     │
│  read-only: writes -> STATUS_ACCESS_DENIED / MEDIA_WRITE_   │
│             PROTECTED (never silently dropped)              │
├─────────────────────────────────────────────────────────────┤
│ Archive session                                             │
│  index (in-memory; built once at mount, from §1.5 table     │
│  for .lcp, or one libarchive scan cached for foreign fmts)  │
│  file -> (chunk range | byte range/file offset) map         │
├─────────────────────────────────────────────────────────────┤
│ Random-access reader + chunk cache (§4.4)                   │
│  pread chunk -> decrypt -> decompress -> serve range        │
└─────────────────────────────────────────────────────────────┘
      ▲ owned/signed by WinFsp/Dokan project, not by us
┌─────┴──────────────────────────────────────────────────────┐
│ WinFsp FSD (kernel, third-party signed)  <->  winfsp-x64.dll│
└─────────────────────────────────────────────────────────────┘
```

- **Session model**: one mount = one archive opened read-only
  (`FILE_SHARE_READ`, no write handle). The mount process is a
  per-user service/helper launched on demand from the GUI;
  unmount = terminate session (fail pending reads cleanly).
- **Drive letter**: request a free letter at mount time
  (WinFsp `Mount` with a drive-letter prefix; Dokan equivalent),
  preferring letters shown free in the GUI picker; never steal a
  letter in use. Multiple simultaneous mounts (different letters) are
  allowed if each has its own session process — isolation over
  cleverness. Volume label = archive base name (sanitised, ≤32 chars);
  serial number derived from archive hash so Windows' icon/thumbnail
  caching stays stable across remounts.
- **Namespace**: directories synthesised from the file table; files
  report real size/timestamps/attributes from the index. Case
  handling: expose names as stored; lookups case-insensitive with
  exact-case preservation on enumeration (Windows semantics). Names
  illegal on Windows (trailing dots/spaces, reserved device names,
  `:` `*` `?`…) are sanitised at *index-build* time with a reversible
  mapping kept in the session, or the mount refuses that archive with
  a precise error — decide in Phase 3 spike, do not silently mangle.
- **Change notifications**: read-only ⇒ the *archive* never changes
  under us; notifications are still needed for
  correctness of Explorer refresh on mount/unmount and on
  archive-file replacement detection: watch the archive file itself
  (`ReadDirectoryChangesW` on its folder / `FILE_NOTIFY_CHANGE_*` on
  the handle); if the file's size/mtime/hash changes, mark session
  stale, notify via the FS notification API, and require remount
  (never hot-swap content under open handles).
- **Lifecycle/errors**: capacity/volume-info callbacks report archive
  uncompressed size as total, 0 free. Unsupported operations (write,
  truncate, rename, delete, set-size) return the FS-appropriate
  error; apps must see "read-only media", not hangs. Password-
  protected archives: prompt at mount (not per-read); wrong password
  aborts the mount before any letter appears.

### 4.4 Performance: random-access chunk cache

This is where the §1 chunk design pays off — and where foreign formats
hurt:

- **.lcp / ZIP / TAR / CAB / ISO**: byte-range reads map to 1–2 chunks.
  Cache decompressed chunks in an LRU (budget: configurable, default
  ~256 MiB) keyed by `(volume, chunk_id)`; serve reads from cache;
  coalesce concurrent misses on the same chunk (single-flight) so
  Explorer's thumbnail storm doesn't decompress one chunk 40×.
  Prefetch: on sequential reads (tell-tale `Read` offset pattern),
  pre-decompress the next chunk on a worker thread.
- **Solid formats (7z solid, RAR solid)**: one logical block may span
  many files; random access degrades to "decompress block from its
  start to the needed offset". Cache at *block* granularity with the
  same LRU; document that mounted browsing of solid archives is
  slower. (Another reason .lcp forbids cross-chunk solid blocks.)
- **Encrypted**: cache holds *plaintext* chunks in memory only, for
  the session lifetime, zeroised on unmount; never write plaintext
  cache to disk (temp files would defeat the encryption).
- **Threading**: the FS callbacks may arrive concurrently; the reader
  must use `pread`-style positional I/O (`ReadFile` with overlapped
  offset / `NtReadFile` offset) — no shared file pointer.
- **Limits to state plainly**: a mounted archive is *not* an extracted
  folder. Anti-virus scanning, media indexing, and random seek-heavy
  apps (databases, games loading scattered assets) will thrash the
  cache. That is acceptable and expected; the UI copy must say
  "browsing/preview mount", not "extracted".

### 4.5 Licensing and signing summary

| Path | Kernel code we ship | Signing burden | Licence position |
|---|---|---|---|
| Native ISO/VHD mount | none | none | Windows built-in |
| WinFsp | none (theirs, signed) | none (use their installer; redistributing *unmodified* installer is permitted under the exception) | GPLv3 + FLOSS exception, or commercial licence (~$2.4k/$6k per 3 yr seen 2026) |
| Dokan | none (theirs, signed) | none (use their signed driver/installer) | LGPL (lib+driver) / MIT (tools) — dynamic linking keeps our licence separate |
| Custom driver | ours | EV cert ($300–600+/yr) + Partner Center + attestation (no WU retail) or WHCP/HLK; HVCI-clean code; H2-2027 WHCP-for-retail changes | ours to maintain, forever |

Solo/small-project path: **never sign a kernel driver**. Consume a
third party's already-signed driver (WinFsp or Dokan) via their
installer, or use Windows' own mount. The only signing we may ever
want is ordinary user-mode code signing (OV ~$150–300/yr seen) for
SmartScreen reputation — unrelated to driver loading.

## 5. Open questions (decide in Phase 0/1 spikes, not here)

1. libarchive static + MinGW: build time, binary size, which filters
   link cleanly (zstd/xz/bzip2/expat/xml2/nettle pain points).
2. Chunk size default (1/2/4/8 MiB) vs ratio/speed on real corpora.
3. Argon2id dependency vs PBKDF2-only (CNG) for .lcp encryption.
4. Chunk hash: SHA-256 everywhere vs BLAKE2b-256 (speed, code size).
5. `.lcp` extension collision check; ProgId/help registration.
6. LightCompressor's own licence — gates WinFsp (§4.1b). Record early.

## 6. Sources (checked 2026-12-26)

- libarchive formats/wiki + MSYS2 `mingw-w64-libarchive` PKGBUILD
  (3.8.12, BSD-2, deps incl. xz/zstd/bzip2/expat/libxml2).
- WinFsp v2.2 release + License.txt (GPLv3 FLOSS exception) +
  commercial licence page; WinFsp Building doc (EV + attestation flow
  for *building* WinFsp — not needed to consume it).
- Dokan/Dokany project pages + licensing (LGPL lib/driver, MIT tools),
  2.3.x line.
- Microsoft Learn: Driver Signing Options / Attestation Signing,
  HVCI compatibility, Register for the Hardware Developer Program
  (EV cert required); `Mount-DiskImage` (ISO/VHD/VHDX/VHDSet);
  ProjFS overview (projection/hydration model).
- 7zFormat/7zAes references for AES-256-CBC, 2^19 SHA-256 KDF,
  optional header encryption.
- EV/OV certificate prices: vendor pages seen via search (SSL.com,
  DigiCert-class pricing) — treat as indicative only.
