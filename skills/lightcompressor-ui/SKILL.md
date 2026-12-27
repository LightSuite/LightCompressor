---
name: lightcompressor-ui
description: LightCompressor UI rules pointer plus the mandatory windowless PNG render gate. Read before any change to windows, layout, fonts, colors, icons, lists or dialogs.
---

# LightCompressor UI

Canonical UI rules live in `AGENTS.md` § "UI rules" (spacing scale, text hierarchy, wheel/drag direction) and the elevated-QA capture contract in `windows_tools\AGENTS.md`. This skill carries only the windowless render gate.

## Windowless PNG render (phase 1, no live instance)

- Command (after `scripts\build.bat`, which builds the tests-only harness): `build\LightCompressor-render.exe --render build\qa\renders` — optional third argument filters by screen (`main` or `options`).
- Output: `build\qa\renders\*.png` (gitignored via `build\`). Screens/cases are listed in `src\tests\render_windows.cpp` (`kCases`): main window (folder view normal/empty/long-names/many-rows, progress running/done, error status, archive browse + browse-empty) and the Options dialog (normal, shell unavailable + long error, empty extensions), each at light/dark × 96/144 DPI in a child process per variant.
- The harness unity-includes the real paint TUs (`src\ui\main_window.cpp`, `src\ui\options_window.cpp`) with fake in-memory state only: no window is created, no user file is read or written, and the only registry access is the theme/accent read in `load_theme()`. It fails loudly (`RENDER_FAIL`, non-zero exit, `RENDER_DONE failures>0`) when text does not rasterize (probe string) or an image is blank/poor.
- Rule (lean/optional): during iteration use the DEV sandbox or at most 1-2 changed-surface captures/PNGs when useful; render/flow modes are optional self-check/debug/pre-release tools, never a per-iteration or pixel-sweep requirement. Full matrices and coverage audits are pre-release only; without a reviewed capture report "not visually verified". The render does not cover window placement, interactions, real OS clipping, or screens whose paint is fused into a window procedure (the "Add to archive" dialog and the shell-job progress window in `src\main.cpp` are not covered).
- PNG renders are lossless-compressed; pixel assertions are against decoded pixels.

## Windowless flow harness (phase 1, no live instance)

- Command (same tests-only exe): `build\LightCompressor-render.exe --flows build\qa\flows [flow]` (`--ux` is an alias). Each flow runs at light/96 and dark/144 in child processes, drives the real `MainWindow`/`OptionsWindow` hit-tests and handlers with fake in-memory state (crafted `WM_*` messages, no window, no OS input), writes one PNG per step (`<flow>_<step>_<theme>-<dpi>.png`) and prints `UX_STEP <flow>/<step> PASS|FAIL detail`; the run ends `UX_ALL_DONE runs=N failures=0` (non-zero exit on any failure). Fixtures are self-generated under the flow output dir; the `devconfig`/`devwall` flows set DEV mode first and restore `%APPDATA%\LightCompressor-DEV` afterwards.
- Flows: `pilot`/`browse`/`marquee`/`modejump` (selection, staging, archive browse, marquee), `busy` (progress running/cancel/done/error, busy inert guards), `clearadd`, `toolbar` (Test/Extract/Up/Clear buttons), `scroll` (overflow wheel clamps, scrolled click/checkbox, Up navigation), `options`/`devwall` (toggles, shell-off, Cancel, DEV sandbox wall + wired Apply), `edges` (empty view, long names), `profile`, `devconfig` (isolated config save/load).
- Not covered (printed as `UX_NOT_COVERED`, never faked as PASS): native Add-files dialog, modal Add-to-archive dialog, Extract-to-folder picker, popup/context menus and the Options dialog opener (need HWND/modal loops), the shell-job window, real extract/compress job execution, CLI write-verb refusal (needs a launched exe).


## Coverage inventory

Every window/page/dialog/button/menu/shortcut listed from code with its status (probado / falla / no cubrible / pendiente) and code/harness reference: `docs\qa-coverage.md`. Keep it updated when a control or harness item is added; it is a reference map, not a per-iteration ritual.
