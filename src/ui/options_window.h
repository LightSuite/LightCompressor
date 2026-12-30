// SPDX-License-Identifier: MIT
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Opens the modal-ish Options dialog (file associations, shortcuts, Explorer
// shell integration and About & credits) owned by the main window. All state
// goes through lc::shellcfg::read_state/apply_state; nothing is persisted by
// this dialog itself. `focus_about` puts initial keyboard focus on the About
// GitHub button (used by the About menu entry). Returns true when Apply succeeded.
bool show_options_dialog(HWND owner, bool focus_about = false);
