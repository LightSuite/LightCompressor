# LightCompressor - QA coverage inventory (derived from code)

Source of truth: `src\ui\main_window.cpp`, `src\ui\options_window.cpp`, `src\ui\theme.cpp`, `src\main.cpp`, `src\setup\setup.cpp`, `src\tests\render_windows.cpp`.
Harnesses: `build\LightCompressor-render.exe --flows build\qa\flows` (15 flows; default lean light/96 = 15 runs, `all` = light/96 + dark/144 = 30 runs, 0 failures; per-step PNG) and `--render build\qa\renders` (main 12 incl. hover-close/min/max + options 3 lean PNG, `all` = 60 PNG). Pure tests: `scripts\build.bat` -> `TEST_OK 194 checks`, `SELFTEST_OK 75 checks`. 2026-12-29 association-apply freeze fix: `assoc_hash::apply_defaults_batch` + single `SHChangeNotify`, Options worker-thread apply (`Applying…` status; windowless harness/seam synchronous, devwall s06 checks settled state), redundant PowerShell sparse registration skipped via AppModel package-repo probe; measured all-22-extension apply: per-extension 4274.5 ms -> batch 134.4 ms, full `apply_state` 5825.7 ms -> 179.7 ms (v0.2.2 -> v0.2.3); `test_main` checks empty/non-owned batch no-op, `options`/`devwall` flows 0 failures. 2026-12-29 browse activation + selection pass: entering/descending/refreshing folder or archive clears row selection, anchor and pointer drag; activating a browse file entry extracts that single entry to a unique temp dir and shells `open` on the exact extracted file (nested path preserved, never its containing folder) via a fake `ShellExecute` seam; folder activation navigates; covered by `browse s01,s05,s10,s13-s17` (real fixture archive) and `edges s10` (real fixture folder), renders `main_browse_light-96/dark-96` inspected with no selected rows. 2026-12-29 Win11 caption buttons pass: main + options caption rects 46x32 logical flush to window top/right edges (close rightmost, then max/restore, min) at 96/144/192 DPI; no top/right gaps, hit-testing before resize border; close hover full rect `#C42B1C` (pressed `#AA2216`) with top-right corner clipped to 8 logical px window radius (square when maximized) and white ~10px X; min/max full-rect subtle neutral hover; glyphs optically centered; restore = overlapping squares; renders `main_hover-close/min/max_light-96.png` inspected + `edges/s09_caption_buttons_win11_rects`. 2026-12-29 UI column contract pass (no auto-fill + horizontal scroll): every visible column keeps its explicit logical width in `col_order_` by id; leftover space is allowed to the right; vertical scrollbar gutter reserved in layout; overflow gets a layout-owned horizontal scrollbar (drag/wheel/Shift+wheel) and header/row cells clip/pan from the same `lay.col_l/col_r` rects; divider drag changes only the left column (min/max clamp); splitter/window/DPI relayout never changes stored widths; `Default (fit all columns)` resets order/visibility/widths and fits ALL visible columns including last; header menu adds `Size Column to Fit` / `Size All Columns to Fit` (widest header incl. sort indicator / cell + margins). Flow `columns` covers 100/150/200% DPI (s14-s16: reorder/width persistence, divider, splitter/window resize, fit-one/fit-all/default incl. last, overflow header+cell shift together, no overlaps); renders main normal/browse light+dark-96 inspected. 2026-12-29 native extraction progress + Max pill pass: right-panel Profile pill displays `Max` (internal `profile=Maximum` config/CLI unchanged); shell-launched extract/compress jobs (Explorer cascade / `LC_FORCE_PROGRESS`) show the native `IProgressDialog` on the main STA UI thread with its message pump, title/line/64-bit progress, `HasUserCancelled()` cancel and guaranteed `StopProgressDialog`; manifest Common Controls v6 dependency on app/cli/shellext/setup; new flow `extract` (5 steps: fake sink success/failure/cancel incl. total=0, real MainWindow extract success/failure with fake seam); real dialog visuals remain OS-owned (`no cubrible` in windowless harness). 2026-12-29 columns pass: resizable header columns (drag divider, dbl-click auto-fit, right-click header menu with `Default (fit all columns)`, persisted widths/visibility), draggable left/right pane splitter (persisted, dbl-click reset), row icon/checkbox/text vertical centering, solid-accent selected pills — covered by flow `columns` (15 steps) + light-96/dark/144 renders; the modal header menu itself still needs a live HWND (toggle logic covered via persisted state). Simple Explorer model: subtle 1px header separators at every boundary incl. right edge; dragging a divider sets only the left column's stored width (others untouched, last column fills to the pane edge, no drift); drag a header label to reorder columns (insertion pill/bar, persisted order, cells follow), click header still sorts; `Default (fit all columns)` restores default order/visibility and auto-fits non-last columns (`columns/s02,s07,s09-s13`). 2026-12-29 column alignment + association audit pass: one `kColumnSpecs`/`column_align_flag` table drives both header and cell paint (all six columns left-aligned per latest UI request; `columns/s08b_column_alignment_shared` checks spec + rasterized header/cell ink edges; `columns/s08d_header_menu_check_spacing` verifies the 16px check slot + 8px label gap and layout width; flow `columns` now 21 steps); `looks_like_archive` and installer/shell settings/shell extension now share `src\assoc_support.h`; shell manifest/open-with/context-menu drop unsupported `.z/.lzh/.lz` and add `.tgz/.br/.lzma`; `test_main` checks 22 offered associations (19 read+write + read-only `.rar/.lzma/.iso`), `.001` shell-only, unsupported absent from shared list + deployed manifest; `columns/s08c_supported_archive_exts`.
2026-12-29 redesign notes: classic menu bar replaced by command bar + Win11 overflow `…` menu (single `show_overflow_menu`; popup menus are custom faded `run_win11_menu` windows — still modal/interactive and not driven by flows); Add folder button added; Up/".." row removed from folder lists (navigation via Up button/Backspace); address field editable on click; main-window profile/format segmented controls are live again (clicks covered in DEV-isolated `devconfig/s04b`).
Status: **probado** = driven by a flow step (real hit-test/handler with fake in-memory state) or pure test; **falla** = known defect; **no cubrible** = windowless cannot drive it (modal HWND loop, native OS dialog, real job/OS effect); **pendiente** = drivable / not yet covered.

Counts: 55+ rows; 2026-12-29 update: profile/format segment clicks now probed (`devconfig/s04b`), Add folder button and overflow menu entries are modal/native-dialog paths (`no cubrible`), editable address path is new and pending flow coverage; test count `TEST_OK 97 checks`.

## Main window: chrome, menus, toolbar, path bar

| Control / surface | Code | Status | Evidence / gap |
|---|---|---|---|
| Folder listing on open, `..` first row hidden at root, breadcrumbs/Up chip paint | `main_window.cpp:626-638,812-915,4012+` | probado | renders `main/folder-*`; `edges 01` (empty root: Up hidden), `scroll 08` |
| Menu bar items File / Commands / Tools / Options / Help | `main_window.cpp:3414-3420`, `2815-2962` | no cubrible | `TrackPopupMenu` modal loop; menu item models not asserted |
| Header gear button -> Options dialog | `main_window.cpp:3421-3425`, `options_window.cpp:599` | no cubrible | modal CreateWindowEx loop (`UX_NOT_COVERED toolbar/gear_button_options_dialog`) |
| Toolbar Add files… (compress) | `main_window.cpp:3456-3459,975-1001` | no cubrible | native `GetOpenFileNameW` dialog |
| Toolbar Extract Here (compress) / missing-archive error | `main_window.cpp:3460-3468,3034-3039` | probado | error clean & no job: `clearadd 05`, `toolbar 03`, `edges 04` |
| Real Extract Here job (archive selected -> extraction) | `main_window.cpp:3034-3063` | no cubrible | `UX_NOT_COVERED toolbar/extract_button_with_archive_selected` |
| Toolbar Test (compress) | `main_window.cpp:3469-3472,3065` | probado | `toolbar 02` (fake archive clean failure), `clearadd 05`, `edges 03`; real archive pass not driven |
| Toolbar Clear | `main_window.cpp:3473-3476,1073` | probado | `clearadd 03`, `toolbar 05`, `edges 05` |
| Toolbar Compress: nothing-stageable error + DEV sandbox wall | `main_window.cpp:3499-3507,2964-3032` | probado | `toolbar 01`, `devwall 02` |
| Toolbar Compress with staged items -> modal Add-to-archive dialog | `main_window.cpp:2751-2813` | no cubrible | `UX_NOT_COVERED toolbar/compress_button_with_staged_items` |
| Compress-mode profile preset buttons + format chips (`profile_btn[]`, `btn_fmt_lcp/zip`) | `main_window.cpp:3477-3498` | pendiente | dead layout fields: never assigned in `layout()` (zero rects); controls live only in Add-to-archive dialog; `profile 01` asserts field state only |
| Browse toolbar Close archive | `main_window.cpp:3435-3438` | probado | `browse 11` (Esc path); toolbar click not separately driven |
| Browse toolbar Extract all / Extract to folder… / Extract selected | `main_window.cpp:3439-3450,1854-1895` | no cubrible | real extraction / folder picker (`UX_NOT_COVERED`) |
| Browse toolbar Test | `main_window.cpp:3451-3454` | pendiente | compress-mode Test covered; browse-mode Test not driven |
| Up chip (folder + archive levels) | `main_window.cpp:3508-3516` | probado | `scroll 08`, `toolbar 04`, `pilot 15`, `browse 06` |
| Breadcrumb segment clicks | `main_window.cpp:3517-3524` | pendiente | not driven |
| Wheel scroll up/down + clamps | `main_window.cpp:3391-3401` | probado | `pilot 09,10`, `scroll 02-04`, `edges 02` |
| Status bar (status / summary / error) | `main_window.cpp:2375-2379,913` | probado | `busy 15`, error steps across flows |

## Main window: list rows, selection, staging, navigation, drag

| Control / surface | Code | Status | Evidence / gap |
|---|---|---|---|
| Row plain click selects only (no staging) | `main_window.cpp:3605-3644` | probado | `pilot 02`, `browse 02`, `scroll 05` |
| Ctrl+click toggle selection / Shift+click range | `main_window.cpp:3545-3569,3622-3636` | probado | `pilot 03,04`, `browse 03,04` |
| Checkbox square stages/unstages (scrolled rows too) | `main_window.cpp:3617-3621,1367-1373` | probado | `pilot 07`, `scroll 06,07` |
| `x` chip unstages staged row | `main_window.cpp:3607-3616` | probado | `clearadd 02` |
| Double-click: folder / `..` enter, archive open inside, clean error on bad target | `main_window.cpp:3665-3687,1396-1408` | probado (error/guards) | `pilot 11,12,14`, `browse 05,10`, `busy 10` |
| Double-click regular file opens with associated app | `main_window.cpp:1403-1407` | no cubrible | `ShellExecuteW` on real path |
| Double-click on checkbox/chip activates nothing | `main_window.cpp:3679-3685` | probado | `pilot 08` |
| Rubber-band marquee (empty area / Ctrl additive / release cleans) | `main_window.cpp:3322-3362,3586-3598,3648-3662` | probado | `marquee 01-06`; paint not visually diffed (render covers static only) |
| Drag-out selected entries to Explorer | `main_window.cpp:3366-3375,1896-1977` | pendiente | `devwall 05` only tests temp-dir wall; real `DoDragDrop` not driven |
| Browse-space toggles selection; Space stages focus row in folder view | `main_window.cpp:3908-3931` | probado | `pilot 06`, `browse 07,09`, `busy 12` |
| Keyboard Up/Down (+Shift range), Enter, Backspace, Alt+Backspace, Esc | `main_window.cpp:3832-3980` | probado | `pilot 05,14,15`, `browse 06,08,10,11`, `busy 12,16`; Shift+Arrow (`:3868-3903`) not driven |
| Ctrl+A / Ctrl+C / Alt+A / Alt+V | `main_window.cpp:3951-3958,3971-3978` | pendiente | not driven (clipboard/dialog/ShellExecute side effects) |
| Delete removes staged row / clears browse selection (never disk) | `main_window.cpp:3947-3950,2236-2272` | probado | `clearadd 01,07`, `busy 12` |
| Right-click selects row outside selection | `main_window.cpp:3805-3827` | probado | `pilot 13` |
| Context menu (Run / Select all / Copy files / Copy names / Add files to archive / Delete / View file / Sort by submenu) | `main_window.cpp:2274-2373` | no cubrible | `TrackPopupMenu` modal loop (`UX_NOT_COVERED toolbar/menu_bar_and_context_menus`); handlers `ctx_*` (`:2059-2272`) not driven |
| WM_DROPFILES drop paths (compress + browse closes archive) | `main_window.cpp:3689-3711` | pendiente | not driven |
| WM_CLOSE while running requests cancel and waits | `main_window.cpp:3981-3988` | pendiente | not driven |
| Busy inert guards (Add/Compress/Test/Extract/Clear/rows/dblclick/right-click/keys/Cancel only live) | `main_window.cpp:3426-3433,3411+` | probado | `busy 01-16` |
| Error / done / cancelled job settlement (WM_APP_JOB_DONE) | `main_window.cpp:3152-3232` | probado | `busy 04,13,14,15` |
| Profile/format state + derived archive path (.lcp/.zip) | `main_window.cpp:1585-1586` | probado | `profile 01-03` |

## Options dialog

| Control / surface | Code | Status | Evidence / gap |
|---|---|---|---|
| Extension checkbox grid toggle (memory only) | `options_window.cpp:434-440,538-542` | probado | `options 02`, `options 08` (empty) |
| Desktop / Start menu shortcut rows | `options_window.cpp:441-445` | probado | `options 03` |
| Shell integration rows toggle when available | `options_window.cpp:445-448` | probado | `options 04` |
| Shell rows inert when unavailable | `options_window.cpp:445-448,553-560` | probado | `options 06` |
| Esc / Cancel close without apply | `options_window.cpp:422-425,455-458` | probado | `options 05,07`, `devwall 07` |
| Apply in DEV (walled, finishes without OS writes) | `options_window.cpp:338-364,426-433` | probado | `devwall 06` |
| Apply prod path (shellcfg apply, partial-apply note + Done, error status) | `options_window.cpp:338-364` | pendiente | prod registry/COM path not driven; partial-apply note + Done state not driven |
| WM_SETTINGCHANGE live theme reload | `options_window.cpp:402-410` | pendiente | not driven |
| WM_CLOSE close | `options_window.cpp:461-463` | pendiente | Esc/Cancel covered, close button not driven |

## Add-to-archive dialog, shell job window, DEV harness

| Control / surface | Code | Status | Evidence / gap |
|---|---|---|---|
| Add-to-archive dialog (name edit + caret, 6 format radios, 5 profile radios, OK/Cancel, Enter/Esc, Backspace/Delete/Left/Right/Home/End) | `main_window.cpp:2424-2813` | no cubrible | modal HWND + CreateWindowEx; fused into main window TU (`UX_NOT_COVERED toolbar/compress_button_with_staged_items`) |
| Shell-launched job progress (`IProgressDialog`, Cancel) | `main.cpp run_shell_job_progress`, `ui/progress_dialog.h`, `main_window.cpp run_job` | probado (seam) / no cubrible (real OS dialog) | `extract` flow s01-s05 fake seam (SetTitle/SetLine/SetProgress64(0 total)/HasUserCancelled/Stop success/failure/cancel + MainWindow extract success/failure); real installed shell extract/compress validated live (progress moves, Cancel stops, closes) |
| DEV identity + write walls (compress/extract/temp/drag/options apply) | `app_identity.h`, `main.cpp`, `main_window.cpp:3001` | probado | `devwall 01-07`, pure tests (identity + sandbox wall, 64 checks) |
| DEV config isolation, staging add/dup/remove/clear, config roundtrip | `main_window.cpp:2383-2415,1003-1086` | probado | `devconfig 01-08` (prod config byte-identical) |
| CLI write-verb refusal in DEV | `main.cpp` | no cubrible | needs launched exe (`UX_NOT_COVERED devwall/cli_write_verbs_in_dev`) |
| CLI (`compress/extract/list/test/bench/batch/help/version`) | `src\core\cli.cpp`, `cli_main.cpp` | pendiente | core covered by `SELFTEST_OK 75`; CLI process not exercised by flows |
| Installer UI (`LightCompressorSetup.exe`) | `src\setup\setup.cpp` | pendiente | not rendered/driven by harness (`scripts\test_installer.ps1` is the phase-2 suite) |
| Shell extension DLL (`lcshellext.dll`) | `src\shell\lcshellext.cpp` | pendiente | COM suite `test_shell.ps1` not in harness |

## UX review notes (2026-12-27)

- Contradiction fixed (docs): `docs\ux-winrar-basics.md` still described the superseded click model ("single-click toggles staging", "double-click regular file stages it (never launches it)", "Delete ... staging only") while code + harness implement the verified Explorer model (click = select only, checkbox/Space/Add-stage, double-click folder/archive/regular file activates, Delete unstages rows). Checklist updated to match implemented + verified behavior.
- Harness text fixed: `profile` flow step `s01` renamed `profile_index_state` and now asserts the removed main-window profile/format segments are not registered (`profile_seg/fmt_seg` right == 0); old step wording implied a segment control that no longer exists.
- Design decisions NOT changed (for user):
  - Dead profile/format segment branches remain in `handle_message` (`main_window.cpp:3477-3498`); `Layout::profile_btn/btn_fmt_*` are never laid out.
  - Add-to-archive dialog uses `hbrBackground = COLOR_WINDOW + 1` (`main_window.cpp:2766`), which contradicts the doc rule "no cream/default class-brush backgrounds", and the name field has caret only (no selection/Ctrl+A/clipboard) while the checklist says "caret/selection intact". Not changed (dialog is modal/undrivable windowless; needs a visual live pass).
  - Double-click on a regular file opens it with its associated app (previously documented as "stages it, never launches it").
- Pending gaps: browse-mode Test, breadcrumb clicks, Shift+Arrow, Ctrl+A/C, Alt+A/V, WM_DROPFILES, context-menu handlers, Options Apply prod path, taskbar/shell/CLI/installer suites.
