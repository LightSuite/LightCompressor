# LightCompressor

LightCompressor is a tiny portable Win32 file compressor for the Light suite.
Native C++17 with MinGW-w64, no installer, service, driver or admin rights for
core features.

## Status

MVP scaffold (0.1.0): application shell and custom-painted UI only.
Compression, extraction, integrity testing and batch operations are CLI
placeholders that report `NOT_IMPLEMENTED`; no compression logic yet.

## Build

```bat
scripts\build.bat
```

Outputs `build\LightCompressor.exe` and `build\LightCompressor-tests.exe`,
runs the pure tests, and ends with `BUILD_OK`. Use `scripts\build.bat
skip-tests` for the app-only iteration fast path.

## Versioning

Single source of truth: `src\app_version.h`. Bump only that header.
