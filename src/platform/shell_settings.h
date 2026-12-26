// SPDX-License-Identifier: MIT
// Runtime shell-integration service used by the Options dialog: file
// associations, shortcuts and Explorer cascade registration, applied
// per-user from the running app (the installer does the HKLM/system
// variant). Fixed contract for the M3c push; parent session owns it.
#pragma once

#include <string>
#include <vector>

namespace lc::shellcfg {

struct OptionsState {
    // Extensions offered in the Associate grid (setup order).
    std::vector<std::wstring> extensions;
    std::vector<bool> assoc_on;       // parallel to extensions
    bool desktop_shortcut = true;
    bool start_menu_shortcut = true;
    bool shell_integrate = true;
    bool shell_cascade = true;
    bool shell_icons = true;
    bool shell_available = false;     // manifest+dll present next to exe
};

// Read current state: associations probed from the per-user choice keys
// (UserChoiceLatest, then legacy UserChoice) falling back to
// HKCU\Software\Classes and the HKLM ProgID, settings from
// HKCU\Software\LightCompressor\Shell (falling back to the HKLM values
// the installer wrote), shortcuts by existence.
OptionsState read_state(const std::wstring& exe_path);

// Persist + apply. Returns false with an English, user-facing error on
// failure (partial application is reported, not hidden).
// - Associations: writes HKCU ProgID LightCompressor.Archive and per-ext
//   HKCU\Software\Classes values, plus the hash-protected per-user
//   UserChoice/UserChoiceLatest default (assoc_hash, self-checked; an
//   unknown hash scheme is reported in `note` instead of writing a wrong
//   hash); ANY previous ProgID per extension is saved once to
//   %APPDATA%\LightCompressor\assoc-backup.ini and restored (Classes value
//   and default choice) when the extension is unchecked.
// - Shortcuts: create/remove Desktop + Start Menu (per-user) .lnk files.
// - Shell: writes HKCU shell settings (the DLL reads HKCU first, then
//   HKLM); registers/deregisters the sparse package from files next to
//   the exe when shell_available. Registration needs Developer Mode for
//   the unsigned package: on failure the error says so and the rest of
//   the apply still succeeds (returns true with error note via `note`).
bool apply_state(const OptionsState& state, const std::wstring& exe_path,
                 std::wstring& error, std::wstring& note);

// First launch after installation ONLY: consumes the installer's pending
// association list (HKLM ...\Shell\PendingAssocs, written by setup) and
// applies it as the running user (HKCU ProgID + UserChoice defaults for
// the formats the core opens, sparse package registration). Guarded by
// HKCU ...\Shell\FirstLaunchDone so it runs exactly once per install.
// Returns true when the pending list was applied.
bool apply_pending_associations();

}  // namespace lc::shellcfg
