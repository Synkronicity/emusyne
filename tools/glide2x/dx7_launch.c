#include <stdint.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static STARTUPINFOA startup_info;
static PROCESS_INFORMATION process_info;
static char command[] = "C:\\DEUSEX\\DIRECTX7\\DXSETUP.EXE /silent";

__declspec(noreturn) void __stdcall entry(void) {
    startup_info.cb = sizeof startup_info;
    if (!CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL,
                        "C:\\DEUSEX\\DIRECTX7", &startup_info, &process_info))
        ExitProcess(GetLastError());
    CloseHandle(process_info.hThread);
    WaitForSingleObject(process_info.hProcess, INFINITE);
    DWORD result = 1;
    GetExitCodeProcess(process_info.hProcess, &result);
    CloseHandle(process_info.hProcess);
    ExitProcess(result);
}
