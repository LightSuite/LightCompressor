---
name: lightcompressor-engineering
description: LightCompressor implementation invariants (core/GUI separation, shell-extension launcher-only rule, association hash writer, single-instance nuance) and where its QA profile lives. Load before editing core, formats, shell, setup or UI code.
---

# LightCompressor Engineering

Invariants live in `AGENTS.md` (canonical home); this skill carries task
detail only. Key points an editor must not break:

- **Core/GUI separation**: `src\core\` is pure compression logic with no Win32
  UI dependencies; GUI and CLI call into the core, never the reverse.
- **Shell extension is a launcher only**: `lcshellext.dll` (`IExplorerCommand`)
  carries CLI args to `LightCompressor.exe`; no codec/core code ever loads
  into Explorer. Modern sparse-package path only — never legacy
  `HKCR\*\shell\<verb>` menus.
- **Associations**: save the previous ProgID per extension and restore it on
  uninstall; write defaults only through the `assoc_hash` writer (refuses
  unknown hash schemes). UserChoice is hash-protected — never write it raw.
- **Single instance nuance**: plain launches are single-instance
  (`Local\LightCompressor.SingleInstance`); a launch WITH paths (associations,
  shell Open/Add) opens a new window seeded with those paths.
- **Versioning**: bump only `src\app_version.h`; window title and resources
  derive from it. Never duplicate version strings in source or scripts.
- **Shared state before editing shared infrastructure**: text/gfx caches and
  format registry, the reused `Canvas` DIB, theme reload on
  `WM_SETTINGCHANGE`, and profile/settings state consumed by both GUI and CLI.
- **Icons**: regenerate via `python scripts\make-icon.py`; never hand-edit
  the `.ico`.

## QA profile

Follow the global canonical method (`Agent-driven Windows UI QA` in the
user-level AGENTS.md). LightCompressor-specifics live in
`skills\lightcompressor-qa\SKILL.md` (sandbox roundtrip asserts, installer
sandbox, PrintWindow/PostMessage driving, elevated-by-default QA integrity).

## External skills (optional, not vendored)

- `microsoft/winappcli@winapp-ui-automation` (installed workspace-wide under
  `windows_tools\.agents\skills\`): use only when the `winapp` CLI is present
  AND real UIA controls exist. LightCompressor surfaces are owner-drawn
  Win32 with no UIA tree, so the PrintWindow/PostMessage path in the QA
  skill stays canonical.
- `find-skills` (`vercel-labs/skills`, same workspace install): discovery
  only — search read-only, verify installs/stars/audits, read the real
  SKILL.md, and never install without explicit user confirmation.

This repo must remain fully workable without the external skills.
