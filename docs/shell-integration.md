# Windows shell integration + installer — design spec

Status: design (M0 research, 2026-12-26). Reference behavior: WinRAR's setup
options page and its cascaded Explorer context menu, verified locally
(registry read-only inspection, 2026-12-26).

## Reference findings (this machine)

- WinRAR is **not** registered with legacy `HKCR\*\shell\<verb>` keys.
- It ships a **sparse MSIX package** `WinRAR.ShellExtension`
  (`Get-AppxPackage *WinRAR*` → `WinRAR.ShellExtension_1.0.0.2_x64__…`).
- The handler is a small in-process COM DLL (`rarext.dll`, CLSID
  `{B41DB860-64E4-11D2-9906-E49FADC173CA}`, `ThreadingModel=Apartment`),
  approved under
  `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Shell Extensions\Approved`.
- That package registration is exactly what puts the cascaded
  `WinRAR ▸ …` submenu into the **Windows 11 top-level context menu**
  (not only under "Show more options").
- File association itself is a plain ProgID (`HKCR\WinRAR` =
  "WinRAR archive", `shell\open\command`, `DefaultIcon`, drop handler).

Conclusion: one modern path only. No legacy-mode checkbox, no registry-verb
fallback shipped as a feature (a degraded fallback may exist internally if
the sparse registration fails, but it is not user-facing).

## Installer (family pattern)

Self-contained `LightCompressorSetup.exe`, cloned from the sibling setups
(LightAPM/LightMonitor/LightSuite): `asInvoker` manifest, elevates with
`runas` and auto-continues, payload embedded as RCDATA 501, installs to
`%ProgramFiles%\LightCompressor`, copies itself as `Uninstall.exe`, writes
`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LightCompressor`
(again: **Add/Remove Programs** entry — DisplayName, DisplayVersion from
`app_version.h`, Publisher, DisplayIcon, InstallLocation, EstimatedSize,
NoModify=1, NoRepair=1, UninstallString, QuietUninstallString).

Automation/sandbox modes (same contract as siblings):
`--unattended [--dir <path>] [--no-system] [--no-shortcuts] [--no-shell]
[--no-associations] [--no-launch] [--remove-data]`, `--uninstall`,
`--auto-install` / `--auto-uninstall` (internal, post-elevation).

Options page (third step, after SYSTEM CHECK and install path — modeled on
the WinRAR reference screenshot):

### Associate LightCompressor with

Checkboxes (defaults on unless noted):

- `LCP` — our native format. Always offered; default on.
- Read formats: `ZIP`, `7Z`, `RAR`, `TAR`, `GZ`, `BZ2`, `XZ`, `ZST`, `LZ4`,
  `CAB`, `Z`, `LZH`, `LZ`, `ZIPX`, `001` (WinRAR's list, adapted).
- `ISO` — default **off** (Windows has a native ISO mount; don't steal it).
- `Toggle all` button.

Association rules:

- Register ProgID `LightCompressor.Archive` (and
  `LightCompressor.Archive.<ext>` per-extension view if needed) in `HKCR`
  via the elevated install: `DefaultIcon`, `shell\open\command =
  "<exe>" "%1"`, drop handler CLSID if we ship one later.
- **Never steal silently**: before overwriting, save the previous ProgID per
  extension to `%ProgramData%\LightCompressor\assoc-backup.ini`; uninstall
  restores exactly those (and removes ours where there was none).
- Register app capabilities:
  `HKLM\SOFTWARE\LightCompressor\Capabilities` (ApplicationName,
  ApplicationDescription, FileAssociations) +
  `HKLM\SOFTWARE\RegisteredApplications\LightCompressor`, so the app shows
  up in Default Programs / Settings → Default apps like any native app.
- Per-user default: the effective default lives behind the hash-protected
  `UserChoice`/`UserChoiceLatest` keys. LightCompressor ports LightMusic's
  self-checked writer (`src/platform/assoc_hash.*`): it computes the hash
  (legacy scheme and Windows 11 24H2+ `UserChoiceLatest` scheme), verifies
  it against existing live choices on the machine, and refuses to write on
  an unknown scheme instead of writing a wrong hash. ProgID + capabilities
  registration stays in place (guarantees "Open with ▸ LightCompressor" and
  a Settings entry if the hash write is refused).

### Interface

- `Add LightCompressor to Desktop` (default on) — Desktop shortcut.
- `Add LightCompressor to Start Menu` (default on) — Start Menu entry.
- Start Menu **program group** `LightCompressor\` (WinRAR's "Create WinRAR
  program group" equivalent): `LightCompressor.lnk`, `Uninstall
  LightCompressor.lnk`, `LightCompressor Website`/`Help` only if a URL
  exists later. Shortcuts via `IShellLinkW`, per-user fallback in portable
  mode (siblings already do this pattern).

### Shell integration

Two checkboxes, both default on — these are WinRAR's shell-group options
with the cascade row removed; "Legacy context menus" is **deliberately
absent** and the menu is cascade-only by design (no single direct entry;
the legacy `Cascade` registry value is always written as 1 and ignored):

1. `Integrate LightCompressor into shell` — master switch.
2. `Icons in context menus` — per-command icons in the cascade.

## Cascaded context menu (target UX)

Appears on files, folders, multi-selects, and folder background, matching
the reference layout:

```
LightCompressor ▸
  [icon] Open with LightCompressor          (archives only)
  ─────────────
  [icon] Add to archive…                     (opens the GUI dialog)
  [icon] Compress to "<name>.lcp"
  [icon] Compress to "<name>.lcp" and email…   (deferred: only if a default
                                                mail flow is wired; not MVP)
  [icon] Compress to "<name>.zip"
  ─────────────
  [icon] Extract files…                      (archives only)
  [icon] Extract to "<name>\"
  [icon] Extract Here
```

Adaptations vs the screenshot: our native extension `.lcp` replaces `.rar`;
"email" variants are post-MVP (they need a mailto/MAPI decision). Everything
else mirrors the reference one-to-one.

Visibility rules:

- Compress group: shown for files/folders (any selection).
- Extract/Open group: shown only when the target is a recognized archive
  (by extension **and** magic sniff through the core — never trust the
  extension alone).
- `<name>` = selection base name; multi-select collapses to
  `Compress to "Archive.lcp"` / disabled extract entries as appropriate.

## Implementation architecture

Two new components, both tiny (the shell must never load the codec core):

1. **`lcshellext.dll`** (x64, in-process COM server)
   - Implements `IExplorerCommand` (+ `IInitializeCommand`) only.
   - `EnumSubCommands` builds the cascade above; `GetIcon` returns our icon
     (resource in the DLL or the exe's icon index) when "Icons" is on;
     `GetFlags` reports subcommand ownership.
   - `Invoke` does **one** thing: launch `LightCompressor.exe` with a
     plain CLI invocation and return. No compression, no codecs, no
     Explorer-blocking work in-process — an Explorer crash here would be
     our bug forever, so the DLL stays a launcher.
   - Selection paths pass via the command line (bounded: very long
     selections fall back to a temp list file under `%LOCALAPPDATA%`).
2. **Sparse package** `LightCompressor.ShellExtension`
   - MSIX manifest (sparse, external location
     `%ProgramFiles%\LightCompressor\ShellExtension\`) declaring the
     `windows.fileExplorerContextMenus` extension for the file types/groups
     (`*`, `Directory`, archive ProgIDs) bound to our CLSID.
   - Setup registers it (`Add-AppxPackage -Register …` semantics via the
     deployment API from the elevated/unelevated continuation as the spike
     dictates); uninstall deregisters it. The spike must confirm:
     registration without Developer Mode, per-user vs all-users behavior
     when setup runs elevated, and clean deregistration on uninstall.
   - Appears in Add/Remove Programs only through our own HKLM entry (sparse
     packages don't add their own ARP entry) — correct and intended.

CLI contract the shell calls (stable, also user-facing):

```
LightCompressor.exe open    <archive>
LightCompressor.exe add     [--archive <path>] [--profile <name>] <paths…>
LightCompressor.exe c2lcp   <paths…>            (Compress to "<name>.lcp")
LightCompressor.exe c2zip   <paths…>
LightCompressor.exe extract [--to <dir>] <archive> [--here]
```

## Uninstall cleanup (complete reversal)

Stop/kill nothing silently (close the app via its single-instance channel
first, sibling pattern). Then: deregister sparse package → restore saved
file associations → remove ProgID/capabilities/RegisteredApplications →
remove CLSID + `Shell Extensions\Approved` entries → remove shortcuts →
remove installed files + `Uninstall.exe` → remove HKLM uninstall entry.
Keep `%APPDATA%\LightCompressor` data unless `--remove-data`.
The portable zip stays fully usable with zero shell registration.

## Phasing

- **Phase-0 spike (before M3)**: minimal `IExplorerCommand` DLL + sparse
  manifest registering on Windows 11 in a sandbox; confirm cascade renders
  in the top-level menu with icons, multi-select works, deregistration is
  clean. Also the UserChoice-hash spike above. If the sparse path fails on
  target builds, stop and decide (documented fallback, not silent legacy).
- **M3b — Shell + setup**: `lcshellext.dll`, sparse package, full setup
  options page (associations / shortcuts / shell), sandbox installer test
  (`scripts\test_installer.ps1`, `--unattended --no-system` in temp dirs)
  mirroring siblings (`TEST_INSTALLER_OK`).
- **Acceptance (phase 2, parent session)**: screenshot of the cascade on a
  file, a folder, and an archive (light + dark); toggle each extension
  checkbox and confirm association + restore-on-uninstall; confirm the
  Add/Remove Programs entry and that "Show more options" also works.

## Live findings (2026-12-26, real install on the dev machine)

- The manifest schema that Windows 11 accepts mirrors WinRAR's own sparse
  package (read locally): `desktop4:Extension` +
  `desktop5:ItemType/Verb`, plus a `com:Extension windows.comServer`
  registration for the DLL class. `desktop:`/`desktop6:` variants are
  rejected with manifest validation errors (0x80080204).
- Deployment (manifest + `Assets\` + DLL + exe) must sit at the package
  root; setup now deploys `AppxManifest.xml` to the install root, not a
  `ShellExtension\` subfolder.
- An **unsigned** sparse package registers only with Developer Mode /
  sideloading enabled (`0x80073CFF` otherwise). Verified live: with
  `AllowDevelopmentWithoutDevLicense=1` the package reaches `Status: Ok`.
- Production answer (post-MVP): sign the sparse package (e.g. Azure
  Trusted Signing or a certificate the installer trusts) so end-user
  machines need no Developer Mode. Until then setup logs
  `register-sparse-skipped-no-devmode` in
  `%ProgramData%\LightCompressor\shell-package.log` and the rest of the
  install (associations, shortcuts, ARP entry) still succeeds.

## Risks / open items

- Sparse-package registration prerequisites (Developer Mode? admin?
  per-user?) — spike decides; setup sequencing (elevated install →
  unelevated registration continuation) follows the sibling auto-continue
  pattern.
- UserChoice hash fragility (see above) — may end at "Open with" +
  Settings entry; acceptable, documented, never faked.
- Explorer process loads our DLL: keep it dependency-free beyond system
  DLLs, x64-only, apartment-threaded, zero work in `Invoke` beyond
  `ShellExecute`/`CreateProcess`; test with Application Verifier in phase 2.
- Multi-select command-line length — temp list-file fallback (above).

## Runtime options + research (2026-12-26)

The in-app gear Options dialog applies the same choices per-user, without
elevation, through `src/platform/shell_settings.cpp`
(`lc::shellcfg::read_state/apply_state`, contract in
`src/platform/shell_settings.h`; parent owns adding the TU to the build):

- **Associations**: `HKCU\Software\Classes\LightCompressor.Archive`
  (`DefaultIcon`, `shell\open\command`) + per-extension `HKCU` values.
  `read_state` probes HKCU first, falling back to the HKCR merged view
  (the HKLM installer registration); `assoc_on` mirrors setup's
  `kAssocExts` order, ISO included (default-off is a setup choice, the
  probe just reads the effective state). Previous ProgIDs are saved once
  (merge, never overwrite) to
  `%APPDATA%\LightCompressor\assoc-backup.ini` (`[Assoc]`, same format as
  setup) and restored on uncheck; HKCU-only writes cannot remove an
  HKLM-wide association, only shadow it per-user — full release of an
  elevated install still belongs to the uninstaller.
- **Shortcuts/shell settings**: per-user Desktop/Start Menu `.lnk` via
  `IShellLinkW` (uninstall entry only when `Uninstall.exe` sits next to
  the exe); `Cascade`/`Icons`/`Integrate` DWORDs under
  `HKCU\Software\LightCompressor\Shell`. `lcshellext.dll` now reads HKCU
  first, then HKLM (setup values still work as fallback/defaults).
- **Sparse package**: `apply_state` checks Developer Mode in the registry
  (`AllowDevelopmentWithoutDevLicense`); without it the Explorer menu
  note says so and the rest still applies. With it,
  `Add-AppxPackage -Register <manifest>` runs hidden via PowerShell
  (setup semantics); uncheck deregisters by name. Hard failures
  (registry/shortcut writes) return `false` with `error`; sparse/devmode
  partials return `true` with `note`.

### What LightMusic does (sibling reference, read-only inspection)

LightMusic has **no Explorer context-menu extension** — no
`IExplorerCommand`, sparse package or manifest anywhere in the repo; its
many "context menus" are in-app popups. What it does share, and what this
runtime service deliberately mirrors, is the per-user association +
shortcut pattern in `src/platform/shell_integration.cpp`:

- HKCU-only, never admin: ProgID, `OpenWithProgids`, capabilities +
  `RegisteredApplications`, shortcuts via `IShellLinkW` in known folders,
  removal only deletes a shortcut that points at us.
- Effective-default probing reads the per-user choice keys **directly**
  (`UserChoiceLatest` subkey-then-parent, then legacy `UserChoice`, then
  the HKCU ProgID) because the shell's association cache lags bulk
  writes and leaves checkboxes stale.
- It writes the actual `UserChoice`/`UserChoiceLatest` hash
  (`src/platform/assoc_hash.*`, algorithms adapted from
  cssxn/UserChoiceLatestHash and PS-SFTA) so the extension really opens
  with LightMusic by default, with a self-check that refuses to write on
  an unknown hash scheme and a system-picker fallback. LightCompressor
  now ports the same module (`src/platform/assoc_hash.*`, same engines and
  test vectors) and calls it from Options apply and from setup's
  association registration/restore; on failure Options reports a note
  pointing at Settings > Default apps instead of a picker.

### Official guidance (web research, 2026-12-26)

- **Sparse/identity package is the documented production path** for
  unpackaged apps: a tiny identity-only package registered against an
  external location, so the app keeps its own installer and file layout
  [Microsoft Learn: grant identity to non-packaged apps](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/grant-identity-to-nonpackaged-apps);
  the same page covers per-user vs per-machine registration
  (PowerShell `Add-AppxPackage -Path … -ExternalLocation …` /
  `Remove-AppxPackage`, or the `PackageManager` APIs) and the
  `uap10:AllowExternalContent` + `runFullTrust` + side-by-side `<msix>`
  manifest requirements. Windows 11 Explorer commands likewise require
  package identity: `IExplorerCommand` + `windows.comServer` +
  `windows.fileExplorerContextMenus` manifest extensions, sparse package
  for unpackaged apps
  [Microsoft Learn: add a context menu command](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/integrate-packaged-app-with-file-explorer).
- **Signing is the gate**: an identity package for end-user machines must
  be signed with a certificate trusted on the target; a self-signed cert
  must be imported into the **Trusted People** store first or
  registration fails with `CERT_E_UNTRUSTEDROOT` (0x800B0109) — the grant
  identity page above documents the export/import flow. Without Developer
  Mode or sideloading, an untrusted/unsigned package fails with
  `0x80073CFF` ("developer license or sideloading-enabled system") per the
  [deployment troubleshooting table](https://learn.microsoft.com/en-us/windows/win32/appxpkg/troubleshooting);
  on Windows 11 sideloading is on by default once the signer is trusted
  [Microsoft Learn: sign your MSIX package](https://learn.microsoft.com/en-us/windows/msix/package/sign-msix-package-guide).
  Loose-file/`-Register` registration without a packaged `.msix` is
  explicitly development-only
  [Microsoft Learn: loose file registration](https://learn.microsoft.com/en-us/windows/apps/develop/testing/loose-file-registration).
- **Recommended long-term signing path: Azure Artifact Signing** (formerly
  Azure Trusted Signing) — Microsoft's recommended production option for
  non-Store MSIX, ~$9.99/month Basic, identity-based reputation, no
  certificate to distribute or trust-anchor locally
  [Microsoft Learn: sign an MSIX package](https://learn.microsoft.com/en-us/windows/msix/package/signing-package-overview) and
  [code signing options comparison](https://learn.microsoft.com/en-us/windows/apps/package-and-deploy/code-signing-options)
  (OV cert ~$150–300/yr is the worldwide alternative; individuals are
  limited to USA/Canada for Artifact Signing, organizations also
  EU/UK). The Store re-signs for free but is a distribution decision,
  not needed just to register a sparse identity package.
- **Per-user defaults are hash-protected and increasingly locked**:
  defaults are per-user by design (HKCU beats HKLM; since Windows 8 the
  effective default is the `UserChoice` key)
  [Microsoft Learn: managing default applications](https://learn.microsoft.com/en-us/windows/win32/shell/vista-managing-defaults)
  and [default programs](https://learn.microsoft.com/en-us/windows/win32/shell/default-programs).
  The `Hash` value must match the ProgId + timestamp or Windows resets
  the choice, and the UserChoice Protection Driver (UCPD.sys) now blocks
  third-party writes/deletes/ACL changes on protected keys (documented
  for http/https/.pdf/Office types, and tightening per release)
  [Firefox set-default docs: UserChoice lockdown](https://firefox-source-docs.mozilla.org/widget/windows/shell/set-default.html),
  [UCPD.sys analysis (2025)](https://kolbi.cz/blog/2025/07/15/ucpd-sys-userchoice-protection-driver-part-2).
  Clean/stable guidance: register ProgID + capabilities (guarantees
  "Open with" and a Settings entry) and treat any direct UserChoice
  write as best-effort with a self-check + Settings/picker fallback —
  exactly the LightMusic pattern — never as a guarantee.

### Recommended path for LightCompressor

1. **Now**: runtime options as implemented (HKCU ProgID shadow writes +
   self-checked `UserChoice`/`UserChoiceLatest` default write via
   `assoc_hash`, backup/restore of the previous default, shortcuts, HKCU
   shell settings, sparse register only behind the Developer Mode check
   with an honest note). The sparse manifest also declares a
   `uap:FileTypeAssociation` for `LightCompressor.Archive` so Settings >
   Default apps lists the app per type.
2. **Next (optional)**: a system-picker fallback when the hash write is
   refused (unknown future scheme), keeping the refusal behaviour.
3. **Production**: build a signed identity-only `.msix`
   (`MakeAppx … /nv`, publisher = signing cert subject, assets deployed
   at the external location) and sign it with **Azure Artifact Signing**;
   register per-user from setup/Options with
   `Add-AppxPackage -Path … -ExternalLocation <exe dir>` and drop the
   Developer Mode requirement. Until then unsigned registration stays a
   dev-machine feature and everything else degrades gracefully.
