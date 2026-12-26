# LightCompressor - Agent Guide

LightCompressor is a tiny portable Win32 GUI + CLI file compressor for the
Light suite. Native C++17, MinGW-w64; no installer framework, service or
driver. The app runs without admin rights for core features; never require
elevation for compressing, extracting, testing or batch operations.

## Portable agent rules (self-contained)

This repo is self-contained: these rules apply in any clone, on any machine,
with any agent tool or none. Optional user-level or workspace-level rules may
add to — never replace — this block; identical wording across layers is
intentional (loaders merge texts, they do not enforce precedence), so a rule
needed everywhere is repeated verbatim instead of referenced.

- Precedence: explicit user request > safety/Safe testing > this file > active repo skill > memory/history (never normative).
- Safe by default (phase 1): investigation, tests, subagents, audits and docs-only work do not launch/close/kill/elevate/install/schedule apps, send synthetic input, trigger UAC, or touch the user's live session. Pure tests, static review, sandbox runs and attach-only measurement only; report what was not verified live.
- Delivery (phase 2): only the parent session, only for code changes, only with the user present or on explicit request in this session. Subagents never deliver; they hand back build + checks + what was not verified live. A phase-2 code edit ends with the local rebuild installed/running (the copy this machine actually runs) left open for the user to test, with checks reported. Docs/rules-only and audit tasks end at phase 1 with a plain report.
- Context zoom in debugging, fixes and edits (micro/macro): zoom in (micro) = smallest repro and exact call site before changing code; zoom out (macro) = who contains/controls it, who consumes the result, and shared state (caches, registries, handles, config) before editing shared infrastructure. A symptom in several surfaces ⇒ shared layer, zoom out; in exactly one place ⇒ zoom in. Enumerate every consumer/writer and re-check aliasing, cache-key completeness and cross-context reuse. Declare the level when diagnosing (not for trivial edits). This condensed form is the portable method; a fuller method in optional user-level rules may expand it when present, never contradict it.
- Git/language: never commit/push/tag/publish unless explicitly asked; Conventional Commits in English. Chat in Spanish; code, docs and artifacts in English.
- Verification/tests by phase: while iterating, compile only (use the repo's fast/skip-tests build path when one exists) and run only the pure test exe when pure logic changed. The full gate — complete build, full test set, installer/sandbox and visual checks — runs at phase-2 delivery, pre-release or release only; never run slow or invasive suites per iteration. Report actual output; if a check was not run or failed, say so plainly.

This file is the canonical home for LightCompressor invariants; skills carry
task detail only.

## Commands

| Command | Purpose |
|---|---|
| `scripts\build.bat` | Build `build\LightCompressor.exe` and `build\LightCompressor-tests.exe`, then run the tests (`TEST_OK`, `BUILD_OK`). `scripts\build.bat skip-tests` = app only, no tests (iteration fast path) |
| `build\LightCompressor.exe` | Launch the GUI (also accepts CLI verbs via AttachConsole) |
| `build\LightCompressor-cli.exe` | Console CLI (preferred for scripts/pipes): `compress [-P profile] [-o out.lcp] [--threads N] <files...>`, `extract [-o dest] <archive>`, `list`, `test`, `bench`, `--version`, `--help`; exit 0/1/2 |
| `build\LightCompressor-tests.exe` | Run the pure logic tests directly |
| `build\LightCompressor-selftest.exe` | Core roundtrip/corruption self-test (`SELFTEST_OK <n> checks`), wired into the full build |
| `build\lcshellext.dll` | Explorer `IExplorerCommand` cascade (launcher only; see `docs\shell-integration.md`) |
| `build\LightCompressorSetup.exe` | Self-contained installer/uninstaller; sandbox modes `--unattended [--dir <path>] [--no-system] [--no-shortcuts] [--no-shell] [--no-associations] [--no-launch] [--remove-data]`, `--uninstall` |
| `scripts\test_installer.ps1` | Sandboxed unattended install/uninstall in temp dirs (`TEST_INSTALLER_OK`) |
| `scripts\bench_zip.ps1` | ZIP benchmark vs 7-Zip/WinRAR: median timings + ratio, SHA256-tree integrity gate per cell (`BENCH_ZIP_OK`) |
| `scripts\test_zip_chain.ps1` | Diverse-corpus zip→7z→tar.xz→lcp→zipx→zip chain with per-hop SHA256 verification (`ZIP_CHAIN_OK`) |
| `scripts\release-local.ps1 [-BackupDir <dir>]` | Full build+test, package `dist\LightCompressor-v<version>-win64.zip` + setup + `.sha256` (local only, no GitHub) |
| `python scripts\make-icon.py` | Regenerate `resources\lightcompressor.ico` + sparse-package PNGs (family style: saturated gradient tile, white glyph, tinted secondary; edits to the icon go here, never hand-edit the .ico) |

## Versioning

- Single source of truth: `src\app_version.h` (`LIGHTCOMPRESSOR_VERSION_MAJOR/MINOR/PATCH`, `LIGHTCOMPRESSOR_VERSION_ANSI`, `LIGHTCOMPRESSOR_VERSION_WIDE`).
- Window title shows `LightCompressor v<version>`.
- Bump only `app_version.h`, rebuild, then release. Do not duplicate version strings in source or scripts.

## Architecture

- `src\main.cpp` - `wWinMain`: DPI awareness, CLI parsing (`--version`, `--help`, `compress`/`extract`/`test`/`batch` placeholders), single-instance mutex (`Local\LightCompressor.SingleInstance`), GDI+ + DirectWrite init, message loop. No compression logic lives here or in the UI.
- `src\core\` - pure compression logic (no Win32 UI dependencies), unit-tested via `build\LightCompressor-tests.exe`. GUI code must call into the core; the core must never depend on the GUI.
- `src\ui\main_window.*` - fixed logical-size custom-painted main window (drop zone, file list, profile selector, progress placeholders). Drawing goes through `Canvas` and DirectWrite text; keep the layout hierarchy and spacing rules below.
- `src\ui\theme.*` - system light/dark (`AppsUseLightTheme`) + accent palette (`AccentPalette`); reloaded on `WM_SETTINGCHANGE` (`ImmersiveColorSet`). UI follows Windows automatically; do not add a theme switch.
- `src\ui\text.*` / `gfx.*` - DirectWrite (Segoe UI Variable Display/Text, grayscale AA) text via an `IDWriteBitmapRenderTarget` seeded from the canvas so overlapping text never erases; `Canvas` is a 32-bit DIB with anti-aliased rounded shapes, reused across repaints and recreated only when its pixel size changes.
- `src\tests\test_main.cpp` - pure tests only; they must open no window and touch no user state.
- `src\shell\` (M3b, planned; spec in `docs\shell-integration.md`) - tiny in-proc `IExplorerCommand` DLL (`lcshellext.dll`) registered through a sparse MSIX package (`LightCompressor.ShellExtension`), WinRAR-style cascaded context submenu with icons. The DLL only launches `LightCompressor.exe` with CLI args; no codec/core code ever loads into Explorer. No legacy registry-verb context menus (new app, one modern path).
- `src\setup\` (M3b, planned) - self-contained installer/uninstaller in the sibling pattern: `%ProgramFiles%\LightCompressor`, HKLM `Uninstall\LightCompressor` (Add/Remove Programs), Desktop/Start Menu shortcuts + program group, file-association options with previous-ProgID save/restore on uninstall, sparse-package register/deregister, sandbox `--unattended --no-system` modes.

## UI rules

- **Spacing scale**: use 4/8/12/16 logical px steps. Card padding 12-16 px; 8 px gap between cards; at least 8 px between controls, buttons or combo boxes; at least 8 px between lists and scrollbars (center scrollbars in their gutter). Never leave a control closer than 8 px to a card edge, another control, or the window edge.
- **Text hierarchy (never flat)**: every screen must visually distinguish page/section labels, control labels and values, and status/hint text using font size, weight and color. Never render titles, section headers, descriptions and status in the same style/color. Empty states use the secondary text color; live status uses accent semibold so it never reads as a static label.
- **Interaction direction**: mouse wheel up increases the value under the cursor (sliders/knobs) or scrolls lists toward the top; wheel down decreases the value or scrolls toward the end. Dragging up/right increases; scrollbar thumbs move down/right as the scroll offset grows. Never invert wheel, drag or scrollbar direction.
- Before finishing any UI change (phase 2 only), capture and inspect a screenshot: check grid alignment, >= 8 px gutters, and that section headers, labels, values and status are distinguishable at a glance.

## Invariants

- Core compression features never require admin rights, a service, or a driver.
- Binaries stay portable and dependency-free (only Windows system DLLs: GDI+, DirectWrite, shell, advapi, ole32).
- No hardcoded user paths or drive letters. Use `%APPDATA%` (shell) and `HKCU`.
- Single instance via `Local\LightCompressor.SingleInstance` for plain launches (no paths): a second plain GUI launch restores the existing window. A launch WITH paths (file associations, shell Open/Add) opens a new window seeded with those paths, so opening a second archive shows that archive (verified live: two archives = two windows/processes).
- Theme follows Windows light/dark + accent automatically; no theme switch or decorative pills that look like status.
- Shell integration is modern-only (sparse package + `IExplorerCommand`); never ship legacy `HKCR\*\shell\<verb>` context menus, and never load compression core code into Explorer. File associations must save the previous ProgID per extension and restore it on uninstall; the effective default is the hash-protected UserChoice/UserChoiceLatest key, written only through the self-checked `assoc_hash` writer (refuses unknown hash schemes, never writes a wrong hash).
- Shared UI state to enumerate before editing shared infrastructure: text/gfx caches and format registry, the reused `Canvas` DIB surface, theme reload on `WM_SETTINGCHANGE`, and any core profile/settings state consumed by both GUI and CLI.
- Progress reporting: `docs\progress.md` is the living record of measured support, speeds and ratios. Update it in the same change whenever formats, speed or correctness claims move, copying fresh harness output (corpus matrix, zip chain, bench) with dates — never quote unmeasured numbers there or anywhere else. Procedure detail lives in `skills\lightcompressor-qa\SKILL.md`.
- Never commit, push, tag or publish releases unless the user explicitly asks.
- English only for code, identifiers, comments, docs, README and release notes; never expose personal paths or machine-specific config.

## Delivery

- **Delivery (phase 2 only, parent session with user present/on explicit request; Portable agent rules above govern):** for code changes the user receives the updated app running the latest build, ready to inspect/test; source edits, build output or passing tests alone are not a phase-2 deliverable. Subagents/docs-only tasks stop at phase 1 (build + tests + plain report). Every change ends with the app running the freshly built `build\LightCompressor.exe`, left open for the user. If it cannot be launched, report plainly which build/version remains running.

## Verification

- `scripts\build.bat` ends with `TEST_OK <n> checks` and `BUILD_OK`.
- Launch `build\LightCompressor.exe`; check title `LightCompressor v<version>`, cards for drop zone / file list / profile / progress, and the status line.
- CLI: `--version` and `--help` print and exit 0; `compress`/`extract`/`test`/`batch` report `NOT_IMPLEMENTED` without creating archives.

## Skills

- `skills\lightcompressor-engineering\SKILL.md` - implementation invariants
  (core/GUI separation, shell-extension launcher-only rule, association
  hash writer, single-instance nuance) plus pointers to the QA profile.
- `skills\lightcompressor-qa\SKILL.md` - safe agent-driven QA profile:
  existing `scripts\qa_lib.ps1` harness and suites, roundtrip/hash asserts,
  installer sandbox, elevated-by-default QA integrity.
- External skills (optional, not vendored): `microsoft/winapp-ui-automation`
  and `find-skills`, installed workspace-wide under
  `windows_tools\.agents\skills\`. Use Microsoft's only when the `winapp`
  CLI is present and real UIA controls exist (owner-drawn surfaces see
  nothing actionable); this repo must remain fully workable without them.
