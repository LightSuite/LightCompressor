# LightCompressor

LightCompressor is a tiny portable Win32 file compressor for the Light suite.
Native C++17 with MinGW-w64, no installer, service, driver or admin rights for
core features.

## Status

Compression, extraction, integrity testing, benchmarking and batch operations
run in the shared core through `LightCompressor-cli.exe` and the GUI (CLI
verbs); the Explorer shell extension and the self-contained all-users installer
are also built. See `docs\progress.md` for measured format support, speeds and
ratios.

## Build

```bat
scripts\build.bat
```

Outputs `build\LightCompressor.exe`, `build\LightCompressor-cli.exe`,
`build\lcshellext.dll`, the sparse identity package and
`build\LightCompressorSetup.exe` (plus the tests/selftest build and run unless
`skip-tests`), and ends with `BUILD_OK`. Use `scripts\build.bat skip-tests`
for the app-only iteration fast path.

## Versioning

Single source of truth: `src\app_version.h`. Bump only that header.
