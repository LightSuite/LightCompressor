<div align="center">

<img src="docs/screenshots/icon-256.png" alt="LightCompressor icon" width="96">

<h1>LightCompressor</h1>

<p><strong>Make any file smaller, natively</strong></p>

<p>LightCompressor shrinks files and folders into compact archives, browses and extracts the archives you already have, and drops right into Explorer's context menu.</p>

<p>It looks and feels like Windows 11 — Mica title strip, Fluent icons, light, dark and accent following the system — and runs fully in-process with no external archiver or Electron. Portable, native, and admin-free for core features.</p>

<p>
  <a href="https://github.com/LightSuite/LightCompressor/releases/latest"><img src="https://img.shields.io/github/v/release/LightSuite/LightCompressor?style=flat&label=release&color=08C" alt="Latest release"></a>
  <a href="#notes"><img src="https://img.shields.io/badge/Windows%2010%2022H2%20%7C%2011%20x64-4493F8?style=flat-square&logo=windows&logoColor=white" alt="Windows 10 22H2 and Windows 11 x64"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/LightSuite/LightCompressor?style=flat&color=08C" alt="MIT License"></a>
</p>

<p>
  <a href="https://github.com/LightSuite/LightCompressor/releases/latest">Download</a> ·
  <a href="#features">Features</a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#installation">Installation</a> ·
  <a href="#usage">Usage</a> ·
  <a href="#building-from-source">Build from source</a> ·
  <a href="#notes">Notes</a>
</p>

</div>

<p align="center"><img src="docs/screenshots/main-light.png" alt="LightCompressor main window in light theme" width="100%"></p>

## Why LightCompressor

Most archive tools either wrap a separate archiver, install a web runtime, or make you remember command-line switches. LightCompressor keeps the formats in-process, validates every extraction path, and stays a small native Windows 11 window with an optional Explorer integration.

| | LightCompressor | Typical archiver |
|---|---|---|
| Runs an external archiver | No, formats are handled in-process | Often wraps 7-Zip or a similar tool |
| Core features need admin rights | No | Setup usually needs admin |
| Extraction safety | Every entry validated as a safe relative path before writing; partial output deleted on error | Varies |
| Look and feel | Native Windows 11 design following the system theme | Varies |
| Telemetry | None | Often bundled or opt-in |
| Price | Free, MIT | Often freemium or shareware |

<sub>This compares the common pattern for third-party archive tools; every product behaves differently.</sub>

## Table of contents

- [Why LightCompressor](#why-lightcompressor)
- [Features](#features)
- [Screenshots](#screenshots)
- [Installation](#installation)
- [Usage](#usage)
- [Building from source](#building-from-source)
- [Notes](#notes)
- [Contributing](#contributing)
- [License](#license)
- [Acknowledgements](#acknowledgements)

## Features

**Compress**

- **Native `.lcp` archives:** parallel chunks and XXH64 integrity for every chunk, file and the index, so corruption is caught. No encryption or passwords.
- **Standard output presets:** create `.zip`, `.zipx`, `.7z`, `.tar.zst` and `.tar.xz` archives.
- **One pass from selection to archive:** segmented profile and format pills, live progress and a clean summary.
- **Reads older `.lcp` files:** the container writes version 3, reads version 2 and rejects version 1 cleanly.

**Browse & extract**

- **Folder-style archive browser:** open existing archives in a list that looks like a folder.
- **Extract what you need:** extract everything or just the selected entries.
- **Drag entries out:** drag files straight from the archive list into Explorer.
- **Read-only RAR support:** RAR archives can be browsed and extracted, never created.
- **In-process formats:** ZIP, TAR, CAB, 7z and ISO are handled by the bundled engine — it never shells out to `7z` or external archivers.
- **Safe extraction:** every entry is validated as a safe relative path before anything is written; partial output is deleted on error and Cancel aborts cleanly.

**Desktop integration**

- **Explorer shell verbs:** add shell context verbs and file-association claims through **Options**, with no UAC (Windows asks you to confirm defaults in Default apps when it protects another handler).
- **Command-line tool:** `LightCompressor-cli.exe` shares the same engine and supports `compress`, `extract`, `extract-one`, `list`, `test`, `bench`, `batch`, `c2lcp`, `c2zip`, `--version` and `--help`. Exit codes are `0` for success, `1` for failure and `2` for usage.
- **Native Windows 11 look:** Mica-tinted title strip with Windows 11 caption buttons, a Fluent command bar, card layout, editable breadcrumb address bar and overflow menu, following the system light, dark and accent theme live with adaptive DPI.
- **Portable and private:** settings live in `%APPDATA%\LightCompressor`, core features need no admin rights, and there is no telemetry.

<details>
<summary>Full format support</summary>

Output presets include `.lcp`, `.zip`, `.zipx`, `.7z`, `.tar.zst` and `.tar.xz`. The in-process engine reads ZIP, TAR, CAB, 7z, ISO and read-only RAR. See `docs/formats-support.md` for the full matrix.

</details>

## Screenshots

<p align="center"><img src="docs/screenshots/browse-light.png" alt="Archive browser in light theme" width="100%"></p>

<p align="center"><img src="docs/screenshots/progress-light.png" alt="Compression in progress in light theme" width="100%"></p>

## Installation

Download the latest release from [GitHub Releases](https://github.com/LightSuite/LightCompressor/releases/latest).

| Asset | What it is |
|---|---|
| `LightCompressor-v<version>-Setup-win64.exe` | Setup for all users, with Explorer integration. |
| `LightCompressor-v<version>-win64.zip` | Portable build, no install, no admin rights. |

Uninstall from **Settings > Apps**. Data in `%APPDATA%\LightCompressor` is removed only if you tick the option.

<details>
<summary>Explorer integration and elevation</summary>

Core features need no admin rights, and you can use the portable build without installing anything. The setup installs for all users and registers Explorer integration and file associations under `HKCU` only. Shell verbs use a sparse MSIX identity package and an `IExplorerCommand` launcher.

</details>

## Usage

| To… | Do this |
|---|---|
| Compress files or folders | Add files or folders, pick a profile and format, then start compression |
| Watch progress | The main window shows live progress and a summary when done |
| Browse an archive | Switch to **Browse** and open the archive; entries appear in a folder-style list |
| Extract everything | Open the archive in **Browse** and extract all entries |
| Extract a few files | Select entries in **Browse** and extract the selection |
| Copy files out of an archive | Drag the selected entries from **Browse** to Explorer |
| Toggle shell verbs or associations | Open **Options** and apply your changes; no UAC prompt (confirm defaults in Windows Default apps if asked) |
| Check the command-line options | Run `LightCompressor-cli.exe --help` |
| Test or list an archive from a script | Use the `test` or `list` verb with `LightCompressor-cli.exe`; run `--help` for its arguments |
| Print the version | Run `LightCompressor-cli.exe --version` |

## Building from source

Requires MinGW-w64 on `PATH`; no CMake or MSBuild.

```bat
scripts\build.bat            :: full: app + setup + tests (BUILD_OK)
scripts\build.bat skip-tests :: app-only iteration fast path
```

To build, install, verify and launch the current production version locally:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-local-run.ps1
```

This closes the running app, runs the local release build and tests, packages the artifacts, installs the production build (showing UAC when needed), verifies the installed executable's SHA-256, and leaves the installed app running.


Outputs `build\LightCompressor.exe`, `LightCompressor-cli.exe`, `lcshellext.dll`, the MSIX identity package and `LightCompressorSetup.exe` (plus the test and selftest binaries and runs on full builds).

Windowless harness (tests-only, built on full builds):

```powershell
build\LightCompressor-render.exe --render build\qa\renders [main|options|all]
build\LightCompressor-render.exe --flows  build\qa\flows   [flow|all]
```

<details>
<summary>Under the hood</summary>

- Native Win32 C++17, MinGW-w64, owner-drawn UI; pure `src/core/` never includes Win32 UI headers.
- `.lcp` container writes v3, reads v2 and rejects v1 cleanly; every extraction validates `safe_relative` before writing.
- Shell integration uses a sparse MSIX identity package and `IExplorerCommand` launcher; associations live in `HKCU`.
- DEV sandbox (`LightCompressor-DEV.exe` / `--dev`) isolates `%APPDATA%\LightCompressor-DEV` and rejects all write verbs.
- Version single source: `src\app_version.h`. Format matrix: `docs\formats-support.md`.

</details>

## Notes

- **Compatibility:** Windows 10 22H2 and Windows 11, x64.
- **No admin needed for core features:** compression, extraction, browsing and the CLI work without elevation. The all-users setup registers Explorer integration and associations under `HKCU`.
- **No encryption or passwords:** `.lcp` provides integrity checks with XXH64, not encryption. Password-protected archives are not created.
- **Read-only RAR:** RAR archives can be browsed and extracted, never written.
- **Safe writes:** extraction validates every entry as a safe relative path before writing and deletes partial output on error.
- **DEV sandbox:** `LightCompressor-DEV.exe` / `--dev` uses `%APPDATA%\LightCompressor-DEV`, rejects all write verbs and disables shell settings changes.

## Contributing

Found a bug or have an idea? Open an issue on [LightCompressor issues](https://github.com/LightSuite/LightCompressor/issues).

## License

MIT License. Created by Daniel Khadour. See [LICENSE](LICENSE).

## Acknowledgements

Created and maintained by Daniel Khadour. Third-party code is vendored under `third_party/` and documented in `third_party/BUILD-NOTES.md`.
