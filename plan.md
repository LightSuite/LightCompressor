# LightCompressor — Plan

Status: M0 scaffold built and verified (`cmd /c scripts\build.bat` →
`TEST_OK 5 checks` + `BUILD_OK`, re-run by the parent session; GUI not
launched — phase 1). Research integrated from `src\core\README-core.md` and
`docs\formats-and-virtual-drive.md` + `docs\roadmap.md`. Name check:
**Compressor** is the correct English spelling (a program that compresses);
"Compresser" does not exist.

## What it is

A tiny, portable, native Win32 compressor in the Light family mold
(LightAPM / LightAPO / LightMonitor / LightSuite): C++17, MinGW-w64, static,
no installer framework, no service, no admin for the core features.

Core differentiators, in order:

1. **Win on both axes at once** — smaller output than 7-Zip/WinRAR *and*
   faster extraction than both. Honest constraint: ratio and speed trade off
   inside a single algorithm, so the win comes from the design around the
   algorithms, not from a magic codec:
   - **Independent, parallel chunks** as the unit of compression. 7-Zip/LZMA
     decompression is essentially single-threaded; independent chunks let
     extraction saturate every core and enable random access (extract one
     file, resume, repair, mount) without decoding the whole archive.
   - **Adaptive per-block algorithm selection**: each block is tried with the
     fast codec (zstd) and the max-ratio codec (LZMA2) at the profile's level;
     the smaller result wins. Fast profile favors zstd (huge MB/s), Ultra
     favors LZMA2 `9e` / zstd `--ultra -22` with long-distance matching.
   - **File grouping before chunking**: files sorted/grouped by type and
     similarity into solid blocks (the 7z lesson) so similar files share
     dictionary context, plus preprocess filters (BCJ for executables, delta
     for PCM/audio) where they pay off.
   - Measured by a benchmark gate against 7z/WinRAR on a fixed corpus
     (ratio + MB/s compress + MB/s decompress per profile). No claim ships
     without numbers; where a profile loses on one axis, the plan says so.
   - Honest expectation (core research): the clear win is extraction speed
     (parallel chunks: roughly 3–8× vs single-stream 7z). Default profile
     targets ~5–10% worse ratio than `7z -mx=9` in exchange for that speed;
     Ultra targets parity ±1–2% with `7z -mx=9`. "Highly superior on both
     axes at once" is **not** promised per profile — the benchmark gate
     decides what each profile actually claims.

2. **Lightweight**: single portable `.exe`, system DLLs only, statically linked
   codecs, target < ~5 MB, idle RAM near zero, no background service in MVP.

3. **Comfortable UI**: same Light visual system — system light/dark + Windows
   accent (no theme switch), DirectWrite text, custom-painted cards,
   4/8/12/16 spacing scale, ≥8 px gutters, clear text hierarchy
   (title / labels / values / hints / accent status never share one style),
   tray quick panel in the family pattern if a tray icon earns its place.

## Format strategy

- **Native container**: `.lcp` (LightCompressor Pack), magic
  `LCPVOL01`/`LCPEND01`, independent 4 MiB chunks (configurable), no
  solid-blocks across chunks → random access, parallel extract, per-chunk
  resume/repair, replicated footer + authenticated index at the end.
  Multi-volume `.lcp.001…`. Encryption (when it lands): AES-256-GCM per chunk,
  index always encrypted, PBKDF2-HMAC-SHA256/CNG default (Argon2id only if
  that dependency is accepted) — deliberately stronger than 7z's
  unauthenticated CBC header scheme. Full design in
  `docs/formats-and-virtual-drive.md`.
- **Compatibility**: **libarchive statically linked** behind one adapter
  (BSD-2; MSYS2 UCRT64 helps, but static MinGW deps — expat/xml2/nettle/zstd/xz
  — are the known pain point and get a Phase-0 spike with a minimal-custom
  fallback). MVP: **write** `.lcp` + `.zip` (deflate/store/ZIP64); **read**
  ZIP, 7z, RAR, TAR+gz/bz2/xz/zst/lz4, ISO, CAB, LHA/LZH. ARJ/WIM post-MVP.
  Never write RAR (proprietary). Never shell out to `7z.exe`.

## Windows integration (installer + shell)

Full spec: `docs/shell-integration.md`. Summary:

- **Installer** (`LightCompressorSetup.exe`, family pattern): self-contained,
  elevates on Install, `%ProgramFiles%\LightCompressor`, copies itself as
  `Uninstall.exe`, HKLM `Uninstall\LightCompressor` entry → **shows in
  Add/Remove Programs**. Sandbox modes (`--unattended --no-system …`) mirror
  the siblings.
- **Post-install options** (modeled on WinRAR's setup page):
  - *Associate with*: `LCP` + read formats (ZIP, 7Z, RAR, TAR, GZ, BZ2, XZ,
    ZST, LZ4, CAB, Z, LZH, LZ, ZIPX, 001; ISO off by default), Toggle all.
    Previous ProgID per extension is saved and restored on uninstall;
    capabilities + RegisteredApplications registered for Default Programs.
    (UserChoice default-app hash: Phase-0 spike, never faked.)
  - *Interface*: Desktop shortcut, Start Menu entry, `LightCompressor\`
    program group (app + uninstall lnk).
  - *Shell integration*: integrate into shell + **cascaded context menus** +
    icons in context menus. WinRAR's 4th option, "Legacy context menus", is
    **deliberately absent** — we are new, one modern path only. The cascade
    is the **only** menu shape (no single direct entry, no toggle): the
    legacy `Cascade` registry value is always written as 1 and ignored by
    the DLL (live-verified 2026-12-26 on `demo.lcp`).
- **Context menu**: verified locally that WinRAR does this with a sparse
  MSIX package (`WinRAR.ShellExtension`) + small in-proc
  `IExplorerCommand` DLL (`rarext.dll`) — not legacy registry verbs. We
  mirror that: tiny `lcshellext.dll` (launcher only, zero codec code in
  Explorer) + sparse package `LightCompressor.ShellExtension`, cascade =
  Open with / Add to archive… / Compress to "‹name›.lcp" / …zip /
  Extract files… / Extract to "‹name›\" / Extract Here (email variants
  post-MVP). Phase-0 spike confirms registration on Windows 11 before M3b.

## Virtual drive (post-MVP, explicitly out of scope for build 1)

Virtual CloneDrive-style: mount an archive/ISO as a logical drive letter and
browse it read-only.

- A hand-written kernel driver is **not** the MVP path: WHQL/attestation
  signing, HVCI and maintenance cost are disproportionate for this family.
- Recommended route (details in `docs/formats-and-virtual-drive.md`):
  **WinFsp v2.2** (already-signed kernel driver + user-mode DLL): our process
  implements the filesystem in user mode; reads decompress only the needed
  chunks into an LRU cache with single-flight + prefetch. Native Windows
  mounting covers ISO/VHDX with zero driver work in the meantime. **License
  gate**: WinFsp FLOSS terms (GPLv3 + exception) must fit the project's
  licensing; if not, **Dokan 2.3.x (LGPL)**; commercial WinFsp (~USD 2.4k/6k
  per 3 years, web-checked 2026-12-26) is the paid fallback. ProjFS is ruled
  out (folder projection, not a drive).
- Phased after the compressor core + formats are proven (Phase 3 in
  `docs/roadmap.md`).

## Repo layout (family conventions)

```
LightCompressor/
  AGENTS.md            self-contained agent rules + invariants
  plan.md              this file
  README.md
  scripts/build.bat    -> BUILD_OK (+ TEST_OK), skip-tests fast path
  src/
    app_version.h      single version source (0.1.0)
    core/              pure logic, no Win32, unit-tested (profiles, chunk planner, container format)
    platform/          Win32 integration later (files, threads)
    shell/             lcshellext.dll (tiny IExplorerCommand launcher) — M3b
    setup/             self-contained installer/uninstaller — M3b
    ui/                theme.* text.* gfx.* main_window.* (adapted from LightAPM)
    tests/             pure tests -> LightCompressor-tests.exe
    main.cpp           wWinMain + CLI (compress/extract/test/list/bench)
  docs/                formats-and-virtual-drive.md, roadmap.md, memory.md
  resources/           icon + VERSIONINFO
  build/  dist/        gitignored outputs
```

## Profiles (initial targets, tuned by the benchmark gate)

| Profile | Codec plan | Chunk | Goal |
|---|---|---|---|
| Store | none | — | instant |
| Fast | zstd `-3`..`-7`, parallel | 4 MiB | extraction ≫ 7z |
| Default | zstd `-13`ish / LZMA2 mid, adaptive | 8 MiB | ≈7z-default ratio (±), ≫ extraction; ~5–10% behind `7z -mx=9` ratio |
| Maximum | LZMA2 `9` / zstd `-19`, adaptive | 16 MiB | beats 7z `-9` ratio |
| Ultra | LZMA2 `9e` + BCJ/delta, long-range dict | 32 MiB | best ratio, extraction still parallel |

## Milestones

1. **M0 — Scaffold + research** ✅ done this pass: repo skeleton compiles
   (`TEST_OK 5 checks`, `BUILD_OK` — parent re-verified), UI shell
   (`src\ui\`: theme/text/gfx/main_window adapted from LightAPM), pure core
   headers (`src\core\`: `profile.h`, `chunk_plan.h`, `block_choose.h`),
   `docs\formats-and-virtual-drive.md`, `docs\roadmap.md`, this plan.
   Phase 1 only: GUI never launched, `--version` output not captured (GUI
   subsystem exe — verify at phase 2).
2. **M1 — Native container + zstd** ✅ done: `.lcp` v1 (independent chunks,
   xxh64, parallel compress/extract, cancel), CLI + console `LightCompressor-cli.exe`,
   `SELFTEST_OK 40 checks`. Parent bench (23.4 MiB corpus): Default compress
   1061 MiB/s / extract 497 MiB/s; Maximum archive 4 196 239 B vs `7z -mx=9`
   4 198 057 B (parity; corpus has a 4 MiB random floor).
3. **M2 — LZMA2 adaptive blocks + profiles + filters** ✅ done (BCJ-x86
   omitted, documented; byte-delta included). Adaptive rule: LZMA2 kept only
   when it beats zstd by `lzma_min_gain` on chunks ≥ profile minimum.
4. **M3 — UI MVP** ✅ done: drag&drop, add/remove list, profile + format
   selector, progress/cancel worker, persisted config. Not yet visually
   verified live (phase-2 screenshot pending at M0; see Verification).
5. **M3b — Shell integration + installer** ✅ built + sandbox-verified
   (`TEST_INSTALLER_OK`, 19 PASS, `--no-system` temp install/uninstall):
   `lcshellext.dll` cascade, sparse manifest + assets, setup options page,
   HKLM Add/Remove Programs entry, association backup/restore.
   **Live-verified 2026-12-26**: real elevated install, sparse package
   `Status: Ok` from the install root (desktop4/desktop5/comServer schema
   mirrored from WinRAR; unsigned package requires Developer Mode —
   production fix is signing, see `docs/shell-integration.md`), COM cascade
   enumerated against the installed DLL (file and `.lcp` menus correct;
   cosmetic: names fall back to `Archive.lcp`).
6. **M4 — Format breadth** 🟡 partial: ZIP/TAR/GZ/TAR.GZ read+write done
   (own code + vendored zlib, anti-traversal, ZIP64). 7z/RAR/BZ2/XZ/ZST
   reading: sniffed, clean unsupported error (libarchive spike rejected —
   see `src/formats/README-formats.md`). ISO listing not implemented.
7. **M5 — Virtual drive spike**: WinFSP prototype mounting `.lcp`/`.iso`
   read-only; driver-signing decision with real numbers. ⏳ pending.
8. **Release packaging** ✅ local: `scripts\release-local.ps1` → `dist\`
   zip (2.3 MB) + setup (6.8 MB) + `.sha256` sidecars. No GitHub yet.

## Verification rules (family standard)

- Iterate: `scripts\build.bat skip-tests` (compile only). Gate at delivery:
  full build + `LightCompressor-tests.exe` (`TEST_OK`, `BUILD_OK`) + benchmark
  numbers attached to any performance claim.
- Phase 1 (default): no launch/kill/install/elevate/synthetic input on the
  live session; pure tests and static review only. Phase 2 delivery
  (parent session only): rebuild, relaunch the fresh `build\LightCompressor.exe`,
  leave it open for inspection, report actual output.
- No commit/push/tag unless explicitly asked. Chat in Spanish; all artifacts
  (code, docs, commits) in English.

## Decisions taken in M0 (research docs are canonical)

- **Codec stack**: zstd (BSD, primary) + LZMA2 via the public 7-Zip LZMA SDK
  (Maximum/Ultra) + XXH64 for chunk/file integrity. Brotli deferred; deflate
  only for ZIP interop; RAR excluded (proprietary). Local check: system
  MinGW-w64 GCC 16.2 ships none of zstd/lzma/brotli/xxhash — vendoring steps
  with pinned versions are in `src/core/README-core.md` §3. Nothing is
  vendored or linked yet.
- **Reading library**: libarchive static behind one adapter (Phase-0 spike;
  custom-minimal fallback). Size/speed under MinGW not yet measured.
- **Native format**: `.lcp`, magic `LCPVOL01`/`LCPEND01` (extension collision
  not exhaustively checked — Phase-0 item).
- **Encryption**: AES-256-GCM per chunk + encrypted index, PBKDF2-HMAC-SHA256
  via CNG by default; timing (M2 vs later) still open. Never roll our own
  crypto primitives beyond vetted libs (bcrypt).
