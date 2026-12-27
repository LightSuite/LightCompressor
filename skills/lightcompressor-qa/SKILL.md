---
name: lightcompressor-qa
description: LightCompressor-specific QA cases citing the canonical elevated QA contract. Use for roundtrip/corruption, CLI, installer sandbox and GUI verification.
---

# LightCompressor QA

Canonical method (criteria/evidence, elevated harness, condition waits, `PrintWindow` capture validation, HWND-targeted `PostMessageW` driving of owner-drawn controls, independent-state asserts, negative controls, cleanup asserts, foreground independence, durable evidence outside `%TEMP%`): `windows_tools\AGENTS.md` § "Agent-driven Windows UI QA". Phase 1 launches nothing; GUI/sandbox automation runs only at phase 2 or on an agent-launched sandbox instance. Below are only the repo-specific cases.

Lean QA default per edit: one build/test pass and, for a UI change, inspect only the changed surface (at most 1-2 captures); rely on existing regression assertions; full matrices, pixel sweeps and coverage audits are pre-release only. Never weaken or delete a test to pass.

## Harness (reuse, do not reinvent)

- `scripts\qa_lib.ps1` — interaction only via `PostMessageW`/`SendMessageW` to our OWN HWNDs (never foreground/desktop); coordinates from `GetClientRect` + the HWND's logical layout; condition-poll waits; deterministic asserts (files, exit codes, window/class); validated `PrintWindow(PW_RENDERFULLCONTENT)` captures as numbered evidence, never the verdict; log in `build\qa\`.
- Double-click bug source: window class must carry `CS_DBLCLKS` or real input never yields `WM_LBUTTONDBLCLK` (posted messages bypass the style and give false positives) — assert double-click with real input sequences, not posted messages alone.
- Suites: `scripts\build.bat` (`TEST_OK` + `SELFTEST_OK` + `BUILD_OK`), `test_roundtrip.ps1`, `test_pipeline.ps1`, `test_formats.ps1`, `test_edges.ps1`/`test_edges2.ps1`, `test_nested.ps1`, `test_shell.ps1` (`SHELLTEST_OK`, COM harness drives `lcshellext.dll` directly), `test_ui.ps1`, `test_installer.ps1` (`TEST_INSTALLER_OK`, sandboxed unattended temp dirs), `bench*.ps1`.
- Integrity evidence: `test_corpus_matrix.ps1` (external fixtures + self-write rows, SHA256 tree compare; `docs\formats-support.md` is its truth table), `test_zip_chain.ps1` (zip→7z→tar.xz→lcp→zipx→zip, per-hop SHA256), `bench_zip.ps1` (LC vs 7-Zip vs WinRAR, integrity-gated). Reports land in `build\qa\`.
- Core asserts: roundtrip SHA256 vs inputs, corruption/truncation clean failures (no partial output, unsafe-path rejection), CLI exit codes 0/1/2, archive listing, installer sandbox state incl. previous-ProgID restore on uninstall.

## Progress record (`docs\progress.md`)

After any codec/container/profile/IO change, in the same change:

1. Run full gate (`scripts\build.bat`), then `test_corpus_matrix.ps1`, `test_zip_chain.ps1`, `bench_zip.ps1` — all green before numbers move.
2. Copy fresh dated output (corpus, tier, machine class) into `docs\progress.md`; keep correction notes; unmeasured changes go to its pending list, never quoted as gains. Never hand-edit numbers from memory.
3. If support changed, update `docs\formats-support.md` in the same change.

## External skills (optional, not vendored)

`microsoft/winappcli@winapp-ui-automation` only when the `winapp` CLI is present AND real UIA controls exist (LightCompressor is owner-drawn — the `qa_lib.ps1` path stays canonical); `find-skills` for read-only discovery only: verify candidate installs, reputation, GitHub stars and skills.sh audits, read the real `SKILL.md` yourself (search metadata is not trustworthy), and never install without explicit user confirmation. The repo stays fully workable without them.
