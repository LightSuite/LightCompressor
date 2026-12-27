# LightCompressor - Agent Guide

Tiny portable Win32 GUI + CLI compressor (C++17, MinGW-w64, static; system DLLs only). Core features never require admin, a service, or a driver. This file is standalone; full Safe testing / elevated QA text lives in `windows_tools\AGENTS.md` and global rules in `~/.config/opencode/AGENTS.md` when present — lower copies never soften them.

## Safety and delivery

- Precedence: user request > safety/Safe testing > this file > active repo skill > memory/history (never normative); diagnosis zoom per global rules.
- Phase 1 (default; investigation, tests, subagents, audits, docs/rules): never launch/close/kill/elevate/install/schedule any app, send synthetic input, trigger UAC, or touch the user's live session; pure tests, static review, temp-isolated sandbox only; report what was not verified live. Never kill a running exe to unblock a build — report the lock.
- Phase 2 delivery (parent session only, code changes, user present or explicit in-session request; subagents never deliver): ends with the latest build running for the user per the delivery recipe below, verified by process/window + SHA256 vs `build\`, left open; if a check fails or launch is blocked, report actual output and which build remains. Docs/audit tasks end at phase 1.
- Delivery recipe: `scripts\build.bat`, then launch `build\LightCompressor.exe` (non-elevated), verify title `LightCompressor v<version>` and hash vs build output.
- Tests by phase: iterating = `scripts\build.bat skip-tests` + pure test exe if pure logic changed; full gate (build, tests, installer sandbox, visual) only at delivery/pre-release/release. Never leave temp binaries, scratch data, or helper processes behind.
- Git/language: never commit/push/tag/publish unless asked; Conventional Commits, English, imperative, lowercase. Chat Spanish; code/docs/artifacts English; never expose personal paths.

## Commands

| Command | Purpose |
|---|---|
| `scripts\build.bat` (`skip-tests` fast path; `clean-objects` full recompile) | Build GUI, CLI, shell DLL, identity package, setup, tests+selftest unless skipped; ends `TEST_OK`/`SELFTEST_OK`/`BUILD_OK` |
| `build\LightCompressor-cli.exe` | `compress [-P profile] [-o archive.lcp] [--threads N] [--level N] [--no-lzma] <files...>`, `extract [-o\|--to dest] [--here] [--threads N] <archive...>`, `list`/`test <archive>`, `bench [-P profile] [--threads N] <file-or-dir>`, `batch`, `--version`, `--help`; exit 0 ok / 1 failure / 2 usage |
| `build\LightCompressor-tests.exe` / `build\LightCompressor-selftest.exe` | Pure logic tests / core roundtrip+corruption self-test |
| `build\LightCompressorSetup.exe` | Installer/uninstaller; sandbox `--unattended [--dir <path>] [--no-system] [--no-shortcuts] [--no-shell] [--no-associations] [--no-launch] [--remove-data]`, `--uninstall` |
| `scripts\test_installer.ps1` (`TEST_INSTALLER_OK`), `test_roundtrip.ps1`, `test_pipeline.ps1`, `test_formats.ps1`, `test_edges*.ps1`, `test_nested.ps1`, `test_shell.ps1`, `test_ui.ps1`, `test_corpus_matrix.ps1`, `test_zip_chain.ps1` | Sandboxed installer, roundtrip/hash, pipeline, format, edge, nested, shell-COM, UI, corpus, ZIP-chain suites |
| `scripts\bench_zip.ps1` (`BENCH_ZIP_OK`), `bench*.ps1` | Integrity-gated benchmarks vs 7-Zip/WinRAR |
| `scripts\release-local.ps1 [-BackupDir <dir>]` | Full build+test; package `dist\LightCompressor-v<version>-win64.zip` + setup + `.sha256` (local only) |
| `python scripts\make-icon.py` | Regenerate icon + sparse PNGs; never hand-edit the `.ico` |

## DEV sandbox

- Identity (`src\app_identity.h`): `LightCompressor-DEV.exe` (`-DEV.` name) or `--dev` (stripped before AUMID/mutex/data) selects DEV; abort if isolated config folder/mutex unresolved. DEV-only: `%APPDATA%\LightCompressor-DEV`, mutex `Local\LightCompressor-DEV.SingleInstance`, classes `LightCompressor-DEV.{MainWindow,OptionsWindow,AddArchive,ShellJob}`, AUMID `LightSuite.LightCompressor-DEV`, title suffix ` (DEV)`; prod unchanged.
- Walls: `apply_state`/`apply_pending_associations` no-op in DEV (no shell/registry/MSIX writes); CLI write verbs refused (`main.cpp`); UI compress/extract/drag-temp writes need `lc_dev_write_allowed(path)` under absolute `LC_DEV_SANDBOX` root, unset/invalid refuses (fail closed); no elevation. `build.bat` copies `LightCompressor-DEV.exe` (warn-only if locked; never kill); one DEV, parent-launched (phase 2).
- Harness (tests only): `LightCompressor-render.exe --render build\qa\renders` (48 PNG) or `--flows build\qa\flows [flow]` (fake state, PNG/step, `UX_STEP`); tests in `test_main.cpp`.

## Module map

- `src\main.cpp` — GUI entry, console attach for CLI/shell verbs, single-instance, shell-job progress window; no compression logic.
- `src\core\` — pure compression logic + shared `cli.*` dispatcher (GUI and CLI call it; it never depends on GUI); law for profiles is `profile.h`, for `.lcp` layout `container.cpp` header.
- `src\formats\` — foreign formats behind magic sniffing (see `docs\formats-support.md`); never shell out to `7z.exe`.
- `src\ui\` — owner-drawn main/options windows, `Canvas` DIB, DirectWrite text, system theme/accent.
- `src\platform\` — file I/O, thread pool, `assoc_hash` UserChoice writer, per-user shell settings.
- `src\shell\` — `lcshellext.dll`, `IExplorerCommand` launcher only; no codec/core code in Explorer.
- `src\setup\` — self-contained installer/uninstaller; `%ProgramFiles%\LightCompressor`, HKLM ARP entry, associations with previous-ProgID restore.
- `src\tests\` — pure tests only: no window, no user state.

## Invariants

- Version: bump only `src\app_version.h`; never duplicate version strings.
- No hardcoded user paths/drive letters; use `%APPDATA%` (shell) and `HKCU`.
- Single instance (`Local\LightCompressor.SingleInstance`) for plain launches; a launch WITH paths opens a new seeded window.
- Theme follows Windows light/dark + accent automatically; no theme switch.
- Shell integration is modern-only (sparse package + `IExplorerCommand`); never legacy `HKCR\*\shell\<verb>` menus. Associations save previous ProgID per extension and restore on uninstall; defaults written only via self-checked `assoc_hash` (refuses unknown schemes, never writes a wrong hash, never raw UserChoice).
- Extract rejects unsafe entry paths (absolute, drive-letter, `..`); partial output removed on error; corrupt input fails cleanly, never partial success.
- Shared state to enumerate before editing shared infra (detail in engineering skill): text/gfx caches + format registry, reused `Canvas` DIB, theme reload on `WM_SETTINGCHANGE`, GUI/CLI profile+settings state.
- `docs\progress.md` is the living measured record: update it in the same change when format/speed/correctness claims move, copying fresh dated harness output — never unmeasured numbers (procedure in QA skill).

## UI rules

- Spacing on 4/8/12/16 logical px; card padding 12–16, gaps ≥8 px between cards/controls/lists/scrollbars and ≥8 px from any edge.
- Text hierarchy never flat: section labels, control labels/values, status/hints visually distinct; empty = secondary color, live status = accent semibold.
- Wheel/drag direction never inverted: up/right increases or scrolls toward top, down/left decreases or toward end. Screenshot-check UI changes at phase 2 (capture protocol in QA skill/windows_tools QA).

## Verification

- Full build ends `TEST_OK <n> checks`, `SELFTEST_OK`, `BUILD_OK`; CLI `--version`/`--help` exit 0.
- GUI: title, cards, status line as built; roundtrip/pipeline scripts assert SHA256 integrity.

## Skills and docs

- `skills\lightcompressor-ui\SKILL.md` — windowless PNG render gate: tests-only render command + rule (open every PNG before done).
- `skills\lightcompressor-engineering\SKILL.md` — implementation invariants + shared-state detail.
- `skills\lightcompressor-qa\SKILL.md` — repo QA cases citing the canonical elevated QA contract in `windows_tools\AGENTS.md`.
- `docs\formats-support.md` (normative format truth table), `docs\progress.md` (measured record), `docs\shell-integration.md`, `docs\formats-and-virtual-drive.md`, `docs\ux-winrar-basics.md`, `docs\pending.md`; executed narratives in `docs\history\`.
