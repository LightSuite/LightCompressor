# Pipeline checklist — full-matrix verification (2026-12-26)

One-shot matrix, no Explorer interaction. Inputs: a folder with 5 files
(`carpeta\`, first 5 screenshots from `Pictures\Screenshots`) and 5 loose
files (5 smallest MP3s under `$env:LC_MP3_DIR`, synthetic fallback when
unset). Every extracted
file is SHA256-compared against its original.

## How to re-run

| Surface | Command | Covers |
|---|---|---|
| Core pipeline | `powershell -ExecutionPolicy Bypass -File scripts\test_pipeline.ps1` | 44 checks (below) |
| Shell (COM harness, no Explorer) | `powershell -ExecutionPolicy Bypass -File scripts\test_shell.ps1` | cascade titles/states + Invoke of Extract Here / Extract to / Compress to, zip-on-zip via menu |
| Nested archives | `powershell -ExecutionPolicy Bypass -File scripts\test_nested.ps1` | archive-in-archive chains + zip-on-zip regression + rar-in-zip |
| Layout (GUI) | manual/automated run, see "Layout" below | real window, seeded lists, browse, one real Compress click |

The CLI verbs (`c2lcp`, `c2zip`, `extract --to`, `extract --here`) are the
exact contract the shell cascade emits; `run_cli` is linked into both the
GUI exe and `LightCompressor-cli.exe`.

## Core matrix (`test_pipeline.ps1` — 44 PASS, 0 FAIL)

For each set {`carpeta`, `loose`} × format {`.lcp`, `.zip`}:

- [x] Compress via shell verbs (`c2lcp`/`c2zip`) — archive exists
- [x] `list` on the result starts cleanly
- [x] Extract Here (`extract <archive> --here`) — hash round-trip
- [x] Extract in folder (`extract --to <dir>`) — hash round-trip
- [x] Recompress archive inside `.zip` — outer extracts, inner intact, deepest round-trip
- [x] Recompress archive inside `.lcp` — outer extracts, inner intact, deepest round-trip
- [x] RAR (built with WinRAR `rar.exe`) inside `.zip` — outer intact; inner RAR then fails cleanly with "unsupported" (RAR reading is not supported by design; no crash)

Reads of the same sets via system `tar` fixtures:

- [x] `carpeta` as `.tar` — round-trip
- [x] `carpeta` as `.tar.gz` — round-trip
- [x] `loose` as `.tar` — round-trip
- [x] `loose` as `.tar.gz` — round-trip

Single-file `.gz` read is covered by `test_shell.ps1`-adjacent CLI checks
(gzip member extract, hash equal) from the verb test; no `.gz` writer
exists (write formats are `.lcp` and `.zip` only).

## Shell surface (`test_shell.ps1` — `SHELLTEST_OK`)

Drives `lcshellext.dll` directly (Initialize/GetTitle/GetFlags/GetState/
EnumSubCommands/Invoke), zero Explorer involvement:

- [x] Cascade (`ECF_HASSUBCOMMANDS`, root "LightCompressor") on `.zip`, `.lcp`, `.tar`, `.tar.gz`
- [x] `Open with LightCompressor`, `Extract files…`, `Extract to "<stem>\\"`, `Extract Here` present on archives
- [x] `Compress to "<name>.lcp"` / `".zip"` present on plain files; no visible extract verbs there
- [x] Invoke **Extract Here** on a zip copy — files next to archive, hash equal
- [x] Invoke **Extract to "demo\\"** on an lcp copy — folder created, hash equal
- [x] Invoke **Compress to "note.lcp"** on a plain file — archive created next to source
- [x] Invoke **Compress to "demo.zip" on demo.zip** — creates `demo (1).zip`, source unchanged (zip-on-zip regression)

Note: Invoke launches the app through the DLL's `ShellExecute`; from a
non-packaged harness process the identity-bearing GUI exe refuses to
start (`0x80073D54`), so the harness points the DLL at a host folder whose
`LightCompressor.exe` is the console CLI (same `run_cli`). Explorer
itself has identity and launches the installed GUI fine (verified live:
installed `c2zip` on a `.zip` → exit 0, source unchanged, `data (1).zip`).

## Layout surface (GUI exe, real window)

- [x] Launch seeded with the folder path → compress list shows `carpeta`
  (337.7 K, 1 item), profile/format/output prefilled (`carpeta.lcp`)
- [x] Real click on **Compress** (own window, synthetic mouse on the own
  instance only) → `carpeta.lcp` written next to the folder, `cli test` OK
- [x] Launch seeded with the 5 loose MP3s → list shows all 5 MP3 rows
  (plus the pipeline's pre-existing `Archive.lcp/.zip` in that folder,
  7 rows total — expected, same directory)
- [x] Launch with `carpeta.zip` → browse mode lists the 6 inner entries
  with Size/Packed/Type/Modified/CRC32 populated; "Extract all" target
  shown; status `Opened carpeta.zip — 6 entries`
- [x] Opening a second archive while the first window is up opens a
  **second window** with that archive (2 processes enumerated live);
  plain launches without paths still restore the existing window

## Edge cases (`scripts\test_edges.ps1` — 57 PASS, 0 FAIL)

- [x] Empty file, 1-byte file, 18 MiB random file — lcp/zip round-trips
- [x] Deep nesting (`deep/a/b/c/d/e`), empty folder reproduced as a directory
- [x] 200 small files in one archive — all back
- [x] Unicode name, 200-char name, spaces/symbols name in lcp — round-trip
- [x] Foreign zips: bsdtar-made zip, python stored/deflate/ZIP64-forced — hash exact
- [x] Python zip with duplicate entry names — extracts, last wins, no crash
- [x] Single-file `.gz` with FNAME header — inner name honored, hash exact
- [x] Zip methods bzip2 (12) / lzma (14) inside zip — clean "Unsupported ZIP compression method", no fabricated output
- [x] Encrypted zip (7z AES) — clean fail, no output
- [x] Zip-slip (`../evil-outside.txt`) — whole archive rejected ("Unsafe entry path"), nothing written, no escape. Deliberate: a hostile entry fails the archive instead of being silently sanitized per-entry
- [x] Magic over extension: zip bytes named `.lcp` — sniffed by magic, extracts
- [x] Truncated lcp/zip, garbage `.lcp`, nonexistent path — clean failures, no crash/hang

## Association-grid formats (`scripts\test_formats.ps1` — 35 PASS, 0 FAIL)

Every row of the setup Associate grid gets a real fixture and
list/extract/test:

- [x] Read/write round-trip: **LCP, ZIP, TAR, GZ, TGZ**
- [x] **ZIPX** (zip container, bzip2 method): clean unsupported fail. A
  deflate-method `.zipx` reads as a plain zip (PK magic dispatch)
- [x] Clean unsupported fail, no fabricated output: **7Z, RAR, BZ2, XZ,
  ZST, LZ4, CAB, Z, LZH, LZ, 001, ISO** (real fixtures from 7z/WinRAR/
  makecab/python where a creator exists; magic stand-ins for ZST/LZ4/Z/LZ
  and a renamed 7z for 001 — sniff dispatch is identical either way)

**Association-as-default (resolved, live-verified 2026-12-26):** the
Associate grid offers all 18 extensions, but only the formats the core
opens (LCP/ZIP/TAR/GZ/TGZ) ever become the effective default; the other
12 keep their previous default app and only gain the ProgID (Open With).
Mechanism (ported from LightMusic's `assoc_hash`): setup records the
checked list as `PendingAssocs` and writes **no** UserChoice; on the
**first launch only** of the installed app (`FirstLaunchDone` guard) the
running user applies it — ProgID backup, `set_default` with the verified
UserChoice/UserChoiceLatest hash, sparse-package registration.
Live sequence verified: uninstall restored WinRAR defaults → fresh
install changed nothing (`PendingAssocs` recorded) → first launch set
`.zip/.lcp/.tar/.gz` to `LightCompressor.Archive` (`.7z/.rar` untouched)
→ double-click on a `.zip` opened LightCompressor browse.

**Known limitation (verified 2026-12-26, hash-correct but OS-blocked):**
`.tar`, `.gz`, `.tar.gz`, `.tgz` still show the app picker on
double-click even though their UserChoiceLatest hashes validate with the
official cssxn verifier (`match: true` for all six extensions) and
`AssocQueryString` resolves them to LightCompressor. A virgin extension
(`.xyz123`) with the identical mechanism opens LightCompressor
instantly, so the tar/gz family is specifically protected on this
Windows build (native ArchiveFolder handler). Those four must be picked
once in Settings > Default apps; Options now says so explicitly.

## UX (WinRAR layout, Light theme — 2026-12-26)

Main window redesigned: menu bar (File/Commands/Tools/Options/Help with
real popups, screen-positioned), stacked icon toolbar, address bar with
Up chip + breadcrumb, full-height table, slim progress band, status bar.
Compression options moved out of the main window into an "Add to archive"
dialog (name/format/profile), like WinRAR's Add dialog.

- [x] Menu popup opens under its item (verified by popup window rect)
- [x] Browse navigation: folder rows per level, double-click descends,
  Up chip/breadcrumb returns (messages posted to the own window; visual
  pass pending a free foreground — window was occluded during the test)
- [x] Compress dialog: opens from the toolbar, OK creates the archive
  (`mixed.lcp` via dialog, integrity `test` OK)
- [x] Shell jobs from Explorer show the mini progress window
  (Creating/Extracting title, current file, bar, %, elapsed, Cancel;
  failure stays open with the error). Terminal launches keep console output
- [x] Corrupt/truncated archive launched by association now shows the
  error in-window instead of silently seeding the compress list

Not automated in the GUI: clicking every format/profile combination
(Store/Fast/Default/Maximum/Ultra × .lcp/.zip) in the window. Those paths
run the same core verified by the matrix above; the GUI adds only list
seeding, option state, and the Compress/Extract dispatch exercised here.
