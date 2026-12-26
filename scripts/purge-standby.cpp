// Purge the Windows standby list (clean cached pages) via
// NtSetSystemInformation(SystemMemoryListInformation=80, command=1).
// Needs elevation. Usage: purge-standby.exe [1=standby 2=low-prio-standby]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>

typedef LONG NTSTATUS;
extern "C" NTSTATUS NTAPI NtSetSystemInformation(int cls, void* info, ULONG len);

struct MemListInfo {
    ULONG Command;
    ULONG Flags;
};

int main(int argc, char** argv) {
    ULONG cmd = argc > 1 ? (ULONG)atoi(argv[1]) : 1;
    // Enable SeProfileSingleProcessPrivilege (required for memory list ops).
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        LUID luid{};
        if (LookupPrivilegeValueW(nullptr, L"SeProfileSingleProcessPrivilege", &luid)) {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Luid = luid;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
        CloseHandle(tok);
    }
    // Flush modified pages first (cmd 0), then purge standby (cmd 1),
    // unless the caller asked for one specific command.
    ULONG cmds[2] = {0, 1};
    int n = 2;
    if (argc > 1) {
        cmds[0] = cmd;
        n = 1;
    }
    NTSTATUS st = 0;
    for (int i = 0; i < n; ++i) {
        MemListInfo info{cmds[i], 0};
        st = NtSetSystemInformation(80, &info, sizeof(info));
        printf("NtSetSystemInformation(cmd=%lu) -> 0x%08lx\n", cmds[i], (unsigned long)st);
        if (st != 0) return 1;
    }
    return 0;
}
