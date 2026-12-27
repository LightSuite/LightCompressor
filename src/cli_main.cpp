// SPDX-License-Identifier: MIT
// Console entry point: same lc::run_cli core as the GUI exe's CLI mode,
// but a real console binary so stdout/stderr work in terminals, pipes
// and scripts (the GUI-subsystem exe loses output when there is no
// parent console to attach to).
#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <vector>

#include "app_identity.h"
#include "core/lc_api.h"

int wmain(int argc, wchar_t** argv) {
    // DEV detection mirrors the GUI entry: exe-name (-DEV.) or --dev token
    // (stripped anywhere in argv so `--dev compress ...` parses identically
    // to prod). DEV write verbs are refused: the CLI has no sandbox injection.
    bool dev = false;
    wchar_t module[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(sizeof(module) / sizeof(module[0])));
    if (len > 0 && len < sizeof(module) / sizeof(module[0]))
        dev = lc_name_is_dev(module);
    std::vector<wchar_t*> args;
    if (argv && argc > 0) {
        args.reserve(static_cast<size_t>(argc));
        args.push_back(argv[0]);
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && std::wcscmp(argv[i], L"--dev") == 0) {
                dev = true;
                continue;
            }
            args.push_back(argv[i]);
        }
    }
    if (dev) {
        lc_set_dev_mode(true);
        lc_set_dev_sandbox_root_from_env();  // empty/invalid => all writes refused
        if (args.size() >= 2 && lc_cli_should_refuse(true, args[1])) {
            std::fwprintf(stderr,
                          L"LightCompressor DEV: CLI write verb '%ls' is disabled in DEV mode.\n",
                          args[1]);
            return 1;
        }
    }
    return lc::run_cli(static_cast<int>(args.size()), args.empty() ? nullptr : args.data());
}
