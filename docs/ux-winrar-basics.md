# UX basics checklist (modeled on WinRAR)

Living checklist the UI work is graded against; update it in the same change that implements or verifies an item. Deferred items stay listed until done. Full 2026-12-26 verification narrative (including the `CS_DBLCLKS` root-cause record) is in `docs\history\ux-winrar-basics-2026-12-26.md`.

## Navigation

Window opens on a real folder listing; first row `..` (hidden at drive root); plain click selects only (Ctrl toggles, Shift extends; never stages), checkbox square / Space / Add files to archive stage (staging survives navigation), `x` chip unstages; double-click folder/`..` enters/goes up; Up chip + clickable breadcrumbs; Backspace/Alt+Backspace go up (folder and archive views); double-click archive opens it inside the app; double-click a regular file opens it with its associated app (never stages); double-click on the checkbox square activates nothing; Esc inside an archive returns to the containing folder; status bar shows folder totals or staged count.

## Theme and visual rules

System light/dark followed everywhere (main, Options, compress dialog) via `WM_SETTINGCHANGE` reload; DWM immersive dark mode + rounded corners on every window; no cream/default class-brush backgrounds; accent ONLY as solid fills (primary button, checked checkbox, progress fill, selection HIGHLIGHT) — no accent-tint washes on rows/menus/chips/dialogs; flat solid progress bar; Segoe UI Variable throughout (fallback Segoe UI); menu/toolbar hover clearly visible in light + dark, open-menu state highlighted; compact (~32 px) content-sized buttons with ≥8 px gaps.

## Context menu

Run (file opens; folder enters; archive opens inside), Select all (Ctrl+A; highlights rows, never stages), Copy files (real `CF_HDROP`), Copy full names, Add files to archive (Alt+A → stages the selected rows then opens the Add-to-archive dialog), Delete (Del; removes staged rows from the list, never touches disk), View file (Alt+V; temp extract + open), Sort by submenu (Name/Size/Date/Type + Ascending, checked state). DEFERRED: Create a new folder, Rename (F2), View as submenu.

## Dialogs

Options: app icon in title bar, theme background, height matches content. Compress dialog: format chips, profile radios, name field with caret/selection intact.

## Verification

Per UI change: build, launch, `PrintWindow` validated-PNG captures (main empty/populated, menu + button hover, Options, folder enter/up, archive enter/exit, context menu), read the captures, fix what they show. Screenshots are evidence, never the verdict; assertions stay state-based (see QA skill). Double-click behavior must be exercised with real input sequences, never posted messages alone (`CS_DBLCLKS` lesson). Not yet verified live: dark-theme capture, context-menu item hover, mid-operation progress fill, rubber-band drag painting.
