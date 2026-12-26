---
name: lightcompressor-qa
description: How to verify LightCompressor safely and repeatably (core roundtrip/corruption tests, CLI exit codes, installer sandbox, agent-driven GUI checks via PostMessage/PrintWindow) with deterministic asserts and durable evidence.
---

# LightCompressor QA

Follow the global canonical method (`Agent-driven Windows UI QA` in the
user-level AGENTS.md when present; this repo must stay workable without it).
Repo safe-testing rules win on precedence: phase 1 launches nothing;
GUI/sandbox automation applies in phase 2 (parent session) or to a sandbox
instance the agent launched itself.

## Existing harness (reuse, do not reinvent)

- `scripts\qa_lib.ps1` — interaction only via `PostMessageW`/`SendMessageW`
  to our OWN HWNDs (never `GetForegroundWindow()`/desktop); coordinates from
  `GetClientRect` + logical layout of that HWND; waits poll a condition;
  asserts are deterministic state checks (files, exit codes, window/class);
  screenshots are numbered evidence, never the verdict.
- Suites: `scripts\build.bat` (`TEST_OK` + `SELFTEST_OK` + `BUILD_OK`),
  `test_roundtrip.ps1`, `test_pipeline.ps1`, `test_formats.ps1`,
  `test_edges.ps1`/`test_edges2.ps1`, `test_nested.ps1`, `test_shell.ps1`
  (harness `SHELLTEST_OK`), `test_ui.ps1`, `test_installer.ps1`
  (`TEST_INSTALLER_OK`, sandboxed unattended temp dirs), `bench*.ps1`.
- Format/integrity evidence: `scripts\test_corpus_matrix.ps1`
  (external fixtures + self-write rows, SHA256 tree compare),
  `scripts\test_zip_chain.ps1` (diverse corpus through
  zip→7z→tar.xz→lcp→zipx→zip with per-hop SHA256), and
  `scripts\bench_zip.ps1` (LC vs 7-Zip vs WinRAR ratios/speeds,
  integrity-gated). Their reports land in `build\qa\`.
- Background: `docs\qa-research.md` (consensus + the PrintWindow-from-PS
  gap: prefer a tiny C++ capture helper over PS interop guesswork).

## Profile

- **QA runs elevated by default** (every repo): launch the QA instance
  elevated so clicks/captures are same-integrity direct. The app's own
  `asInvoker` normal launch/core features needing no admin are product
  facts and never downgrade QA integrity; a specific non-elevated test
  (e.g. asserting a core operation works without admin) is declared in the
  criteria first. Setup Done capture/click from medium integrity would be
  dropped by UIPI — the elevated QA instance avoids that brake by design.
- **Capture**: `PrintWindow` + `PW_RENDERFULLCONTENT` per HWND, validated
  before use (size, distinct colors, not blank); bounds from DWM extended
  frame when available. Minimized/cloaked windows render blank/stale —
  preflight iconic/cloaked state; if minimized, declare the capture
  `BLOCKED` or restore first (restore steals focus briefly — declare it);
  never assert PASS from a blank frame.
- **Foreground independence**: HWND-targeted messages only; never cursor,
  keyboard injection or `SendInput`. The user may work in other apps (even
  fullscreen games) or click inside the app mid-run: steps stay idempotent,
  state is re-verified right before every decisive click and the effect
  verified after; if ambient input changed state, re-navigate, never
  blind-retry.
- **Asserts**: roundtrip integrity (extracted files SHA256 vs inputs),
  corruption handling (selftest), CLI exit codes 0/1/2, archive listing,
  installer sandbox state (files/HKLM/associations incl. previous-ProgID
  restore), `TEST_OK`/`SELFTEST_OK`/`TEST_INSTALLER_OK` markers. Negative
  controls must bite (asserts fail pre-install / on corrupted archives).
- **Durable evidence**: keep QA helpers, logs and shots in `build\qa\`
  (gitignored) or an evidence directory — never `%TEMP%` (temp cleaners,
  including this app's own Temp rules, delete helpers/logs there mid-run;
  `qa_lib.ps1` currently logs under `%TEMP%\lc-qa-*.log` — treat moving
  that to `build\qa\` as a known fix for the repo owner). Back up and
  restore any user state a GUI test mutates; clean up only your own
  captures/processes; sandbox instances only (never a user instance
  launched before the test).

## Progress record (`docs\progress.md`)

`docs\progress.md` is the living, dated record of measured support,
speeds and ratios (rule in AGENTS.md Invariants; this section is the
procedure). After any change that touches codecs, containers,
profiles or I/O:

1. Run the full gate (`scripts\build.bat`), then
   `test_corpus_matrix.ps1`, `test_zip_chain.ps1` and
   `bench_zip.ps1` (medium tier unless the change clearly needs
   large). All must be green before numbers move.
2. Update `docs\progress.md` in the same change: replace the
   "latest measured" tables with the fresh output (date, corpus,
   tier, machine class), keep correction notes when a previous
   number turns out to have been mismeasured, and move
   applied-but-unmeasured changes into the "pending measurement"
   list instead of quoting expected gains.
3. If support changed, update `docs\formats-support.md` too (the
   normative truth table) — `progress.md` only summarizes it.

Never hand-edit numbers from memory: copy them from the harness
CSV/report output of the run you just did.

## External skills (optional, not vendored)

- `microsoft/winappcli@winapp-ui-automation` (installed workspace-wide under
  `windows_tools\.agents\skills\`): use only when the `winapp` CLI is present
  AND real UIA controls exist. LightCompressor windows are owner-drawn with
  no UIA tree, so the `qa_lib.ps1` PrintWindow/PostMessage path above stays
  canonical; borrow only its ideas (re-resolve before acting, condition
  waits, `--json` envelopes).
- `find-skills` (`vercel-labs/skills`, same workspace install): discovery
  only — verify installs/stars/audits and read the real SKILL.md before
  trusting any candidate; never install without explicit user confirmation.

This repo must remain fully workable without the external skills.
