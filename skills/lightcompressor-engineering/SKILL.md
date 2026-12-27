---
name: lightcompressor-engineering
description: LightCompressor implementation invariants and shared-state detail. Load before editing core, formats, shell, setup, platform or UI code.
---

# LightCompressor Engineering

Invariants live in `AGENTS.md` (canonical home). This skill carries only detail an editor needs beyond it.

- **Core/GUI separation**: `src\core\` is pure logic with no Win32 UI dependency; GUI (`src\ui\`, `src\main.cpp`) and `src\cli_main.cpp` call `src\core\cli.*` / `lc_api.h`; never the reverse. Profiles: `src\core\profile.h` is law (chunk/codec/filter/thread parameters); `.lcp` v3 layout: `src\core\container.cpp` header comment (v2 readable, v1 rejected cleanly).
- **Foreign formats**: dispatch by magic sniff in `src\formats\`, own code + vendored codecs, never shell out to `7z.exe`/external tools; support truth is `docs\formats-support.md` (reaudit it after any format change, with corpus matrix). Extract must reject absolute/drive/`..` paths before writing and remove partial output on error.
- **Shell extension is a launcher only**: `lcshellext.dll` implements `IExplorerCommand`/`IInitializeCommand`, passes selection paths as CLI args to `LightCompressor.exe`, and does no codec work in Explorer; sparse package (`LightCompressor.ShellExtension`) + signed identity `.msix` from `scripts\make-identity.ps1` is the only registration path.
- **Associations**: save previous ProgID per extension, restore on uninstall/uncheck; write effective defaults only through `src\platform\assoc_hash.*` (`set_default`/`clear_default`), which self-checks and refuses unknown hash schemes — never write `UserChoice`/`UserChoiceLatest` raw. Setup (`src\setup\setup.cpp`, `kAssocExts`) and Options (`src\platform\shell_settings.cpp`) mirror the same extension list; keep them in sync, and only list extensions the core really opens.
- **Single instance**: plain launches restore the existing window via `Local\LightCompressor.SingleInstance`; launches with paths (associations, shell Open/Add) open a new seeded window — preserve both behaviors.
- **Icons**: regenerate with `python scripts\make-icon.py`; never hand-edit the `.ico`.

## Shared state (enumerate every consumer/writer before editing)

- Reused `Canvas` 32-bit DIB (`src\ui\gfx.*`): reused across repaints, recreated only when pixel size changes; `src\ui\text.*` DirectWrite render target is seeded from the canvas so overlapping text never erases.
- Theme: system light/dark (`AppsUseLightTheme`) + accent (`AccentPalette`), reloaded on `WM_SETTINGCHANGE`/`ImmersiveColorSet` — no cached palette across that message.
- Format registry/sniff dispatch shared by GUI, CLI, setup and shell settings; profile/settings state consumed by both GUI and CLI must stay consistent.

## QA

Follow `skills\lightcompressor-qa\SKILL.md`, which cites the canonical QA contract in `windows_tools\AGENTS.md`.
