# LightCompressor — Repo Agent Rules

Extends global (`~/.config/opencode/AGENTS.md`) and workspace (`windows_tools/AGENTS.md`).
Read `docs/agents/memory.md` first and update it at task close.

## UI look (mandatory)

**UI look**: read `windows_tools/UI-STANDARD.md` before any UI edit; it overrides older style wording.
Known visual gaps (seen in screenshots; some captures were mid-edit: confirm in code, delete the line if already fixed, fix only when that view is in scope):
- Options: interface and shell-integration on/off items use toggles; file associations stay checkboxes.
- `progress_dialog.h` is custom: a modal job uses `IProgressDialog`.
- File list follows the Shell profile.

## UI layout & columns contract (mandatory)

This repo has a file-list with columns, so the workspace `windows_tools/AGENTS.md`
("UI layout & columns contract") applies to every layout/column change here:
- Single pure layout source computes header/cell/divider/scrollbar rects; paint/hit/menu/tests only
  read them (metrics from `metrics.h`, DPI-scaled; no loose offsets).
- One ordered persisted list `{id, width_logical, visible}` used by id (never index); order, widths
  and visibility survive refresh/view/DPI/window or splitter resize and restart (validated load).
- **No auto-fill**: last column keeps its own width, leftover space to the right is allowed,
  horizontal scroll if columns overflow (header+rows scroll together). Dragging a divider changes
  only the left column (min clamp); window/splitter resize never changes stored widths.
  `Size Column to Fit` = widest header/cell text + margins; `Size All Columns to Fit` fits all
  visible columns including the last; `Default (fit all columns)` resets order/visibility + fit all.
- Native-first: `IFileOperation`, `IProgressDialog`, `IFileOpenDialog`/`IFileSaveDialog`,
  `TaskDialogIndirect`, `IContextMenu` (real shell verbs/actions; classic 24px rows, ~36px text
  start, subtle 1px dividers, no "Show more options" wrapper), `IShellItemImageFactory`, Segoe
  Fluent Icons (+ MDL2 fallback), system font.
- Before saying done: run/extend harness tests for move/resize/autofit columns at 100/150/200% DPI
  (header/cell same x/width, persistence, fit-all includes last, stable after relayout/restart) and
  show the actual test output; report any failure or test not run.

## Purpose and architecture

- Portable Win32 C++17 compressor with GUI, CLI, shell extension, and installer; MinGW-w64
  build via PowerShell scripts (no CMake/MSBuild).
- `src/main.cpp`: GUI entry, CLI console attach/verb dispatch, shell job mini-window.
- `src/core/`: pure API/core (`lc_api.h`, `container.cpp` `.lcp` v3 container, `cli.cpp`,
  `profile.h`, `block_choose.h`, `chunk_plan.h`, `selftest_main.cpp`). Never include Win32 UI
  headers here; GUI/CLI call core, never the reverse.
- `src/formats/`: `formats.cpp` + `rar_reader.cpp`; format sniff/codecs (ZIP/TAR/CAB/7z/ISO/
  RAR read-only). Third-party code in `third_party/`.
- `src/platform/`: `fileio.h`, `thread_pool.h`, `shell_settings.*`, `assoc_registry.*`
  (supported per-user association claims; never writes protected UserChoice hashes).
- `src/ui/`: `main_window.cpp`, `options_window.cpp`, `gfx`/`text`/`theme` owner-drawn UI.
- `src/shell/lcshellext.cpp`: `IExplorerCommand` launcher only, CLSID fixed
  `{969644E8-1059-40CD-AB05-3AFE777D855D}`.
- `src/setup/`: self-contained installer/uninstaller with embedded payloads.
- `src/app_identity.h` (DEV sandbox), `src/app_version.h`.
- Normative docs: `docs\formats-support.md` (format matrix), `docs\formats-and-virtual-drive.md`
  (container/profile law), `docs\progress.md` (dated harness measurements only),
  `docs\pending.md` (not implemented), `docs\qa-coverage.md`.

## Build, tests, and harness

- Build: `scripts\build.bat [full|skip-tests|clean-objects]` (default full; `skip-tests`
  compiles without running tests; `clean-objects` forces cold object rebuild).
- Outputs: `build\LightCompressor.exe`, `LightCompressor-DEV.exe`, `LightCompressor-cli.exe`,
  `LightCompressorSetup.exe`, `lcshellext.dll`, MSIX identity, and on full builds
  `LightCompressor-tests.exe`, `LightCompressor-selftest.exe`, `LightCompressor-render.exe`.
  Tests print `TEST_OK <n> checks` and `SELFTEST_OK <n> checks`.
- Adding any `.cpp` outside `src\core\` requires updating `scripts\build-objects.ps1`
  (TU list) and link lists in `scripts\build-incremental.ps1`. New vendored source also
  updates `third_party\BUILD-NOTES.md`.
- CLI verbs: `compress`, `extract`, `extract-one`, `list`, `test`, `bench`, `batch`,
  `c2lcp`, `c2zip`, `--version`, `--help` (exit 0 ok / 1 failure / 2 usage).
- Harness (build without `skip-tests`): `build\LightCompressor-render.exe`
  - `--render <out_dir> [screen|all]` (default lean light-96; `all` = full light/dark × 96/144).
  - `--flows <out_dir> [flow|all]` (alias `--ux`; 13 flows; default 13 runs, `all` = 26).
  - Outputs `UX_STEP`, `UX_DONE`, `UX_ALL_DONE`, `RENDER_DONE`; `UX_NOT_COVERED` is not PASS;
    there is no `--qa` flag.
- Scripts: `test_installer.ps1` (`--unattended --no-system --dir <temp>`),
  `test_roundtrip/pipeline/formats/edges/edges2/nested/shell/corpus_matrix/zip_chain.ps1`,
  `bench*.ps1`. `test_ui.ps1` targets the installed copy in `%ProgramFiles%\LightCompressor`;
  do not run in read-only/agent phases. `scripts\release-local.ps1` packages `dist\` locally
  only (no tag/push/upload); local release/install/relaunch is part of the global delivery rule.

## DEV sandbox and safety

- `src\app_identity.h` resolves DEV from `-DEV.` in exe name or `--dev` token (removed from
  argv) before any data/AUMID/mutex/class path.
- DEV isolates `%APPDATA%\LightCompressor-DEV`, mutex `Local\LightCompressor-DEV.SingleInstance`,
  AUMID/classes `LightCompressor-DEV.*`, title ` (DEV)`. Fail-closed if isolated config folder
  does not end in `-DEV`, mutex fails, or sandbox root is empty/relative.
- All GUI writes must pass `lc_dev_write_allowed(path)`: `LC_DEV_SANDBOX` absolute, lexical +
  real-path containment, reject reparse points/junctions. CLI write verbs (`compress`,
  `extract`, `extract-one`, `batch`, `c2lcp`, `c2zip`) are rejected in DEV; read-only verbs
  allowed. `shell_settings::apply_state` stays no-op in DEV.
- Never relax DEV walls or run production app/installer/UI tests against the user's session;
  if a binary is locked, report the lock; never kill a running process.

## Invariants

- Core/GUI separation: no Win32 UI in `src\core\`; `profile.h` is profile law; `.lcp` layout
  comment is law (writes v3, reads v2, rejects v1 cleanly); XXH64 per chunk/file/index for
  corruption detection (no encryption/passwords).
- Formats are always in-process (never shell out to `7z`/external archivers); RAR read-only,
  never written. Every extraction validates `safe_relative` (no absolute/UNC/drive/`:`/`..`)
  before writing and deletes partial output on error; progress callback `false` aborts.
- Associations only through `assoc_registry::apply_claims` (HKCU, no UAC; reject unsafe
  extensions/ProgIDs): register HKCU Classes default + `OpenWithProgids` + capabilities
  mirror, never write hash-protected `UserChoice`/`UserChoiceLatest` keys (only delete stale
  keys pointing at our ProgID on uncheck/uninstall); Windows confirmation goes through the
  Default apps UI. Keep `kAssocExts` synchronized between `src\setup\setup.cpp` and
  `src\platform\shell_settings.cpp`, listing only formats core really opens. Never legacy
  `HKCR` menus; shell integration only via sparse MSIX + `IExplorerCommand`.
- Version: `src\app_version.h` plus version asserts hardcoded in `src\tests\test_main.cpp`
  (bump both; `docs\formats-support.md`/progress rules apply). Never commit `build\*`/`dist\*`
  or development certs (e.g. `lc-sign.pfx`/`.cer`); never edit `.ico` by hand (`scripts\make-icon.py`).
