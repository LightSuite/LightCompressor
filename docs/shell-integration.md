# Shell integration and installer

Living spec; current code and tests are normative where this differs.

## Invariants

- One modern path only: sparse identity package + in-proc `IExplorerCommand` DLL (`lcshellext.dll`, launcher only — no codec/core code in Explorer). Never legacy `HKCR\*\shell\<verb>` menus; cascade-only menu, `Cascade` value always 1 and ignored by the DLL.
- Associations: save previous ProgID per extension, restore on uninstall; effective defaults only via self-checked `src\platform\assoc_hash.*` (refuses unknown schemes; never raw UserChoice). Only extensions the core really opens may be listed, from the single source `src\assoc_support.h` shared by setup, runtime shell settings, the Explorer extension and the browse fallback (`kInstallAssocExts` = 19 read+write formats + read-only `.rar`, `.lzma`, `.iso`; `.001` shell-only). Unsupported `.tz/.z/.lzh/.lz` are never offered. ISO association is a setup choice — the probe reads effective state.

## Installer (`src\setup\setup.cpp`)

- Self-contained `LightCompressorSetup.exe`: elevates on Install, payload embedded, installs to `%ProgramFiles%\LightCompressor`, copies itself as `Uninstall.exe`, writes HKLM `Uninstall\LightCompressor` (Add/Remove Programs), Desktop/Start Menu shortcuts + program group, capabilities + `RegisteredApplications`, sparse-package register/deregister.
- Options page: Associate (extension checkboxes + Toggle all), Interface (Desktop, Start Menu, program group), Shell integration (Integrate, Icons in context menus).
- Sandbox contract: `--unattended [--dir <path>] [--no-system] [--no-shortcuts] [--no-shell] [--no-associations] [--no-launch] [--remove-data]`, `--uninstall` (verified by `scripts\test_installer.ps1`).
- Identity package (`resources\shellext\AppxManifest.xml`): its single-extension `SupportedFileTypes` and context-menu `ItemType` lists mirror `src\assoc_support.h` (no `.z/.lzh/.lz`; `.tgz/.br/.lzma` included; multi-dot `.tar.*` associations are written explicitly by setup/shell settings because the package schema only accepts single-dot FileType values). `scripts\make-identity.ps1` builds + signs `build\LightCompressor.identity.msix` (self-signed dev certificate, publisher must match manifest); production releases replace it with Azure Artifact Signing. Unsigned/self-signed registration needs Developer Mode/sideloading or a trusted signer; failures are logged (`shell-package.log`) and never fail the rest of the install.

## Runtime Options (per-user, `src\platform\shell_settings.*`)

- HKCU ProgID/capabilities shadow writes, shortcuts via `IShellLinkW`, `Cascade`/`Icons`/`Integrate` under `HKCU\Software\LightCompressor\Shell`; DLL reads HKCU first, then HKLM. Association defaults apply in one `assoc_hash::apply_defaults_batch` pass (one SID/scheme/machine-id/UCL self-check, one `SHChangeNotify`); Options runs `apply_state` on a worker thread with an `Applying…` status so the UI stays responsive, and the sparse package presence probe in the HKCU AppModel package repo skips redundant PowerShell registration on repeated Apply calls.
- Previous ProgIDs backed up once (merge, never overwrite) to `%APPDATA%\LightCompressor\assoc-backup.ini`, restored on uncheck; HKCU writes cannot remove an HKLM-wide association.
- Sparse register/deregister only behind the Developer Mode check; partial failures return a note, hard registry/shortcut failures return an error.

## Cascade and CLI contract

Menu: Open with LightCompressor / Add to archive… / Compress to `"<name>.lcp"` / `"<name>.zip"` / Extract files… / Extract to `"<name>\"` / Extract Here (extract group only for recognized archives by extension + magic sniff). Stable verbs the shell calls: `open`, `add`, `c2lcp`, `c2zip`, `extract [--to <dir>] [--here]`, dispatched through shared `src\core\cli.*`.

## Uninstall (complete reversal)

Deregister sparse package → restore associations → remove ProgID/capabilities/RegisteredApplications, CLSID/Approved entries, shortcuts, installed files + `Uninstall.exe`, HKLM entry. `%APPDATA%` data kept unless `--remove-data`; portable zip stays usable with zero registration.
