# UX basics checklist (modeled on WinRAR)

Source of truth for behavior: live WinRAR study 2026-12-26
(captures in `build\qa\winrar-live\`, `build\qa\ux-winrar-*.png`,
plus the user's context-menu photo). This file is the checklist the
UI work is graded against; update it in the same change that
implements or verifies an item. Deferred items stay listed here
until done — nothing silently drops.

## Navigation (the basics)

- [ ] Window opens showing a real folder listing (not only a staging list)
- [ ] First row is `..` (parent), hidden at drive root
- [ ] Double-click folder enters it; double-click `..` goes up
- [ ] Up arrow button at the path bar goes to the parent folder
- [ ] Breadcrumb segments in the path bar are clickable (jump to ancestor)
- [ ] Backspace / Alt+Backspace go up (folder view and archive view)
- [ ] Double-click an archive file opens it *inside* the app
- [ ] Inside an archive: Esc returns to the containing folder
- [ ] Staging: single-click toggles a file/folder in/out of the
      compress set; staged state survives folder navigation
- [ ] Double-click a regular file stages it (does not launch it)
- [ ] Status bar: folder totals when browsing, staged count when staged

## Windows 11 native theme (no drift)

- [ ] System light/dark followed everywhere (main, Options, compress dialog)
- [ ] DWM immersive dark mode + caption/text/border colors + rounded corners on every window
- [ ] No cream/default class-brush backgrounds anywhere
- [ ] Accent appears ONLY as solid fills: primary button, checked checkbox,
      progress fill, selection highlight (system HIGHLIGHT)
- [ ] No accent-tint washes on rows, menus, chips, breadcrumb, dialogs
- [ ] Left primary button: solid user accent (system-sourced), flat Win11
      style; hover/pressed are solid accent shades, disabled is neutral
- [ ] Bottom progress bar: neutral solid track, solid accent fill, flat
      (no stripes/gradient/tint), text beside it
- [ ] Path bar = Explorer-style pill; Up chip neutral icon button outside it
- [ ] Font = Segoe UI Variable throughout (fallback Segoe UI)
- [ ] WM_SETTINGCHANGE reloads theme live (light/dark switch without restart)

## Header / toolbar / menus

- [ ] Menu bar hover is clearly visible (light + dark)
- [ ] Open menu state stays highlighted while its popup is open
- [ ] Toolbar button hover is clearly visible (light + dark)
- [ ] Colors are solid (no washed/transparent-looking fills)
- [ ] Primary action (Compress) is solid system accent when enabled,
      muted when disabled
- [ ] Buttons are compact (~32px), content-sized, ≥8px gaps

## Context menu (right-click, WinRAR reference photo)

- [ ] Run (file → open; folder → enter; archive → open inside)
- [ ] Select all (Ctrl+A)
- [ ] Copy files to clipboard (Ctrl+C, real CF_HDROP)
- [ ] Copy full names to clipboard (text paths)
- [ ] Add files to archive (Alt+A → compress dialog with selection staged)
- [ ] Delete files (Del; removes from staging, never deletes user files)
- [ ] View file (Alt+V; extracts to temp and opens)
- [ ] Sort by submenu (Name/Size/Date/Type + Ascending, checked state)
- [ ] Create a new folder — DEFERRED (next round)
- [ ] Rename (F2) — DEFERRED (next round)
- [ ] View as submenu — DEFERRED (next round)

## Dialogs

- [ ] Options window: app icon in title bar, theme background (no
      cream class-brush band), height matches content
- [ ] Compress dialog: format chips, profile radios, name field with
      caret/selection behavior intact

## Verification protocol (every UI change)

1. Build (`scripts\build.bat`), launch the new build.
2. Capture with `PrintWindow` (validated PNG): main window empty,
   main window with items, menu hover, button hover, Options
   dialog, folder enter/up, archive enter/exit, context menu open.
3. Read the captures; fix what they show. Screenshots are evidence,
   never the verdict (assertions stay state-based).

## Verification record 2026-12-26 (phase 2, `build\qa\v2-*.png`, `v3-final.png`)

Verified live (light theme): folder listing with type icons, `..` row,
click = select only (native highlight), checkbox-only staging with
solid accent tick, Compress enables solid, double-click folder enters
(staged items survive), Backspace returns, context menu opens (Run /
Select all / Copy / Copy names / Add / Delete / View / Sort by),
Options dialog (icon, theme background, solid Apply), Up chip +
breadcrumb pill without overlap, left primary button solid user
accent, idle progress track visible at the bottom. Full build gate
(TEST_OK + SELFTEST_OK + BUILD_OK) passed before a paint-only
checkbox-on-selection fix; rebuild after it: BUILD_OK (skip-tests).

Not verified live yet: dark theme capture (system theme not flipped
during the run), context-menu item hover highlight, mid-operation
progress fill, rubber-band drag painting. Deferred unchanged:
Create a new folder, Rename, View as.

## Double-click root cause (found 2026-12-26, user report "crash")

The main window class was registered without `CS_DBLCLKS`, so Windows
never sent `WM_LBUTTONDBLCLK` for real mouse input — the
double-click handler was dead code in real usage and double-click
only ever selected. Posted-message tests bypass the class style and
gave false positives. Fixed by adding `CS_DBLCLKS` to the class
style in `MainWindow::create`. Verified with genuine injected mouse
input (`build\qa\v4-real-enter3.png`, `v4-real-up3.png`,
`v4-real-archive3.png`): double-click enters a folder, `..` goes up,
an archive opens inside. Lesson recorded: double-click behavior must
be tested with real input sequences, never posted messages alone.
(The process itself never crashed in that report: same pid alive and
responding, no dump, no Application Error event.)
