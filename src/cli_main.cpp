// SPDX-License-Identifier: MIT
// Console entry point: same lc::run_cli core as the GUI exe's CLI mode,
// but a real console binary so stdout/stderr work in terminals, pipes
// and scripts (the GUI-subsystem exe loses output when there is no
// parent console to attach to).
#include <windows.h>

#include "core/lc_api.h"

int wmain(int argc, wchar_t** argv) {
    return lc::run_cli(argc, argv);
}
