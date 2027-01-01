// SPDX-License-Identifier: MIT
// Runtime per-user shell-integration service used by the Options dialog: file
// associations, shortcuts and Explorer cascade registration, applied
// per-user from the running app (the installer does the HKLM/system
// variant).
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

// Read current state: associations are "claimed" when this app registered the
// extension per-user or when the effective default already resolves to our
// ProgID; settings from HKCU\Software\LightCompressor\Shell (falling back to
// the installer's HKLM values); shortcuts by existence.
OptionsState read_state(const std::wstring& exe_path);

// Persist + apply. Returns false with an English, user-facing error on
// failure (partial application is reported, not hidden).
// - Associations: writes the HKCU ProgID and per-extension claims (Classes
//   default + OpenWithProgids + HKCU capabilities/RegisteredApplications).
//   Never writes hash-protected UserChoice/UserChoiceLatest keys. Previous
//   owners are saved once per extension to
//   %APPDATA%\LightCompressor\assoc-backup.ini and restored on uncheck;
//   stale choices left by older builds are deleted only when they point at
//   our ProgID. When Windows keeps another app as the user's effective
//   default, `note` explains that confirmation is needed; with
//   `interactive=true` the Windows Default apps page is opened.
// - Shortcuts: create/remove Desktop + Start Menu (per-user) .lnk files.
// - Shell: writes HKCU shell settings (the DLL reads HKCU first, then
//   HKLM); registers/deregisters the sparse package from files next to the
//   exe when shell_available. Registration needs Developer Mode for the
//   unsigned package: on failure the error says so and the rest of the
//   apply still succeeds (returns true with error note via `note`).
bool apply_state(const OptionsState& state, const std::wstring& exe_path,
                 std::wstring& error, std::wstring& note, bool interactive = false);

// First launch after installation ONLY: consumes the installer's pending
// association list (HKLM ...\Shell\PendingAssocs, written by setup) and
// registers it for the running user (HKCU ProgID/claims, sparse package
// registration). Guarded by HKCU ...\Shell\FirstLaunchDone so it runs exactly
// once per install. Returns true when the pending list was applied.
bool apply_pending_associations();

} // namespace lc::shellcfg
