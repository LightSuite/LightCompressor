# QA research findings — agent-driven Windows UI testing for LightCompressor

Date: 2026-12-26. Mode: reading only (no code changed in this round except
the already-landed WM_PRINTCLIENT support + resized layout). Sources:
repo skills, Context7 (FlaUI), Microsoft Learn, skills.sh/GitHub.

## 1. Local skills (already on disk)

- `.agents\skills\find-skills` (workspace root) — the Skills CLI itself:
  `npx skills find|add|check|update`; never install without confirmation;
  verify install count / source / audits before trusting a skill.
- `LightMusic\skills\lightmusic-ui\SKILL.md` — the visual gate: PaintWindow
  / equivalent surface inspection, WM_SIZE/DPICHANGED relayout +
  synchronous UpdateWindow, hit rects from the same layout as paint,
  resize/maximize captures at default/min/max.
- `LightMusic\skills\lightmusic-ux-regression\SKILL.md` §8 — never send
  Esc/keys/clicks to GetForegroundWindow/desktop; PostMessageW only to the
  specific app HWND; back up + restore mutated user files; clean only
  your own captures; foto ≠ aserción.

## 2. Skills.sh / GitHub candidates (read, not installed)

- `microsoft/win-dev-skills@winui-ui-testing` (202 installs, 540 stars,
  audits Pass): `winapp ui` over UIA — list-windows/inspect/search/
  wait-for/invoke/click/set-value/screenshot verbs, AutomationId-based,
  `--on sandbox` for input isolation. Applies fully only where real UIA
  controls exist. Our windows are owner-drawn (painted rects, no UIA
  children), so UIA sees at most the top-level window: the documented
  fallback for that case is Win32 messages (below).
- `ShortArrow/skills@windows-screenshot` (from the parallel LightMusic QA):
  choose the capture method BEFORE capturing; running window =
  PrintWindow by PID with PW_RENDERFULLCONTENT + DWM bounds; failed
  captures do not raise — validate the PNG (size, distinct colors).
- `vercel-labs/agent-browser@agent-browser` (2.3M installs): web/Electron
  only — not applicable to native owner-drawn Win32.

## 3. Context7 — FlaUI (/flaui/flaui)

- Lifecycle: `Application.Launch/Attach(pid)` → `GetMainWindow` →
  `Capture.Element(window).ToFile(...)`; dispose closes OUR instance.
- Waits: `Retry.WhileNull` / `Retry.WhileFalse` (poll with timeout +
  interval, ignore transient exceptions) — wait-until-clickable pattern.
  Never Thread.Sleep as synchronization.
- Anti-patterns: coordinate clicks without a snapshot, assertions on raw
  bitmaps, sleeps, leaking the app process.
- Win32 fallback (TextBox.cs): UIA patterns first; for legacy/owner-drawn
  controls fall back to Win32 window messages (WM_GETTEXT / WM_SETTEXT).
  Same family as our PostMessageW-to-own-HWND driving.

## 4. Microsoft Learn — PrintWindow

- Synchronous: the owning app renders on WM_PRINT, or WM_PRINTCLIENT when
  PW_PRINTCLIENT (0x1) is passed; PW_RENDERFULLCONTENT (2) asks DWM to
  include composited content. The app must handle WM_PRINTCLIENT to draw
  its client area into the caller's DC — done (both windows).
- Capture can return TRUE yet produce an empty/black surface if the app
  does not render on print; validation of the image is part of capturing.

## 5. Consensus best practice for agents (multiple sources this week)

- Human-written acceptance criteria first; the agent never edits criteria
  mid-run or self-approves. Deterministic final-state grader (files,
  registry, exit codes), numbered log (`ASSERT id PASS/FAIL detail`).
- Negative controls must bite: same assertions fail pre-install /
  post-uninstall. Repeat launches (pass^2) before claiming reliability.
- Wait by condition; screenshot per checkpoint as evidence only.
- Elevated surfaces: capture/click helpers at the same integrity (UIPI
  drops medium-integrity messages silently); declare manual steps
  (UAC approvals) in the log; blocked = BLOCKED, never PASS.
- Isolate tests (clean profile/env redirection or backup/restore).

## 6. What this means for LightCompressor (mechanism, no more improvisation)

1. Owned-drawn UI → PostMessageW to the specific HWND with geometry from
   the same layout used by paint; EnumWindows+class to find windows
   (FindWindowW proved unreliable from PowerShell on this machine).
2. Capture = PrintWindow(PW_RENDERFULLCONTENT) into a compatible DC,
   then GetDIBits, then validate (distinct colors, mean, dimensions).
   Current gap: the PowerShell GetDIBits path returns 0 lines while
   Python's identical sequence worked — the remaining unknown is the
   BITMAPINFO marshalling from PS (biSize/Colors). Next step is a tiny
   C++ capture helper (like the COM harness) instead of PS interop
   guesswork: one process, PrintWindow + GDI+ PNG save + validation,
   called by the harness.
3. Assertions stay on files/registry/exit codes (already the case in
   test_pipeline/test_edges/test_formats/test_shell); screenshots are
   numbered evidence in %TEMP%\lc-qa-shots, never the verdict.
4. Elevated setup steps stay unattended + log-asserted; no screen
   scraping of the Done window from medium integrity ever again.
