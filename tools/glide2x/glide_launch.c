#include <stdint.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static STARTUPINFOA startup_info;
static PROCESS_INFORMATION process_info;
static HANDLE turok_process;
static const char command_template[] =
    "C:\\PROGRA~1\\ACCLAIM\\TUROKD~1\\TUROK3~1.EXE";
static char command_line[sizeof command_template];
static char message[] = "Launch Turok: status 0x00000000\r\n";
static const char *wanted_caption;
static HWND found_child;
static HANDLE window_log;

static char hex_digit(uint32_t value) {
    value &= 15;
    return (char)(value < 10 ? '0' + value : 'A' + value - 10);
}

static void write_result(DWORD error) {
    char *digits = message + sizeof("Launch Turok: status 0x") - 1;
    for (uint32_t digit = 0; digit < 8; digit++)
        digits[digit] = hex_digit(error >> ((7 - digit) * 4));

    HANDLE file = CreateFileA("C:\\LAUNCH.LOG", GENERIC_WRITE, FILE_SHARE_READ,
                              NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, message, sizeof message - 1, &written, NULL);
        CloseHandle(file);
    }
}

static BOOL CALLBACK find_caption(HWND window, LPARAM unused) {
    (void)unused;
    char caption[64];
    const int length = GetWindowTextA(window, caption, sizeof caption);
    if (length <= 0)
        return TRUE;

    const char *wanted = wanted_caption;
    const char *actual = caption;
    while (*wanted && *wanted == *actual) {
        wanted++;
        actual++;
    }
    if (!*wanted && !*actual) {
        found_child = window;
        return FALSE;
    }
    return TRUE;
}

static HWND find_descendant(HWND parent, const char *caption) {
    wanted_caption = caption;
    found_child = NULL;
    EnumChildWindows(parent, find_caption, 0);
    return found_child;
}

static HWND find_turok_button(const char *caption, HWND *button) {
    HWND after = NULL;
    for (;;) {
        HWND window = FindWindowExA(NULL, after, NULL, "Turok");
        if (!window)
            return NULL;
        *button = find_descendant(window, caption);
        if (*button)
            return window;
        after = window;
    }
}

static void write_text(HANDLE file, const char *text) {
    DWORD written = 0;
    WriteFile(file, text, (DWORD)lstrlenA(text), &written, NULL);
}

static void log_window_line(HWND window, const char *prefix) {
    char class_name[96];
    char caption[192];
    if (!GetClassNameA(window, class_name, sizeof class_name))
        lstrcpyA(class_name, "?");
    GetWindowTextA(window, caption, sizeof caption);
    write_text(window_log, prefix);
    write_text(window_log, class_name);
    write_text(window_log, " | ");
    write_text(window_log, caption);
    write_text(window_log, "\r\n");
}

static BOOL CALLBACK log_child(HWND window, LPARAM unused) {
    (void)unused;
    log_window_line(window, "  ");
    return TRUE;
}

static BOOL CALLBACK log_window(HWND window, LPARAM unused) {
    (void)unused;
    log_window_line(window, "");
    EnumChildWindows(window, log_child, 0);
    return TRUE;
}

static void write_window_log(void) {
    window_log = CreateFileA("C:\\WINDOWS.LOG", GENERIC_WRITE, FILE_SHARE_READ,
                             NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (window_log == INVALID_HANDLE_VALUE)
        return;
    EnumWindows(log_window, 0);
    CloseHandle(window_log);
    window_log = NULL;
}

static BOOL launch_turok(void) {
    lstrcpyA(command_line, command_template);
    startup_info.cb = sizeof startup_info;
    const BOOL launched =
        CreateProcessA(NULL, command_line, NULL, NULL, FALSE, 0, NULL,
                       "C:\\PROGRA~1\\ACCLAIM\\TUROKD~1", &startup_info,
                       &process_info);
    if (launched) {
        CloseHandle(process_info.hThread);
        turok_process = process_info.hProcess;
    }
    return launched;
}

__declspec(noreturn) void __stdcall entry(void) {
    const BOOL cache_prepared =
        GetFileAttributesA("C:\\LAUNCH.LOG") != INVALID_FILE_ATTRIBUTES;
    if (!launch_turok()) {
        write_result(GetLastError());
        ExitProcess(1);
    }

    // The demo executable is a configuration launcher. Its first Start builds a texture cache
    // and ends at an OK button; the second Start enters the game.
    uint32_t phase = cache_prepared ? 3 : 0;
    uint32_t phase_attempt = 0;
    for (uint32_t attempt = 0; attempt < 3600; attempt++) {
        if (phase == 0) {
            HWND button = NULL;
            HWND window = find_turok_button("Start Turok", &button);
            if (window) {
                ShowWindow(window, SW_RESTORE);
                SetForegroundWindow(window);
                SetActiveWindow(window);
                Sleep(100);
                SendMessageA(button, BM_CLICK, 0, 0);
                phase = 1;
                phase_attempt = attempt;
            }
        }
        // The cache-complete OK control is part of the launcher's HTML view and has no child
        // HWND. It occupies the same lower-right location as Start.
        if (phase == 1 && attempt - phase_attempt >= 1800) {
            SetCursorPos(579, 457);
            mouse_event(MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
            phase = 2;
            phase_attempt = attempt;
        } else if (phase == 2 && attempt - phase_attempt >= 30) {
            // The demo sometimes leaves the cache-builder process alive with
            // no visible window. Its singleton then rejects the real launch.
            TerminateProcess(turok_process, 0);
            WaitForSingleObject(turok_process, 5000);
            CloseHandle(turok_process);
            turok_process = NULL;
            if (!launch_turok()) {
                write_result(GetLastError());
                ExitProcess(1);
            }
            phase = 3;
        } else if (phase == 3) {
            HWND button = NULL;
            HWND window = find_turok_button("Start Turok", &button);
            if (window) {
                ShowWindow(window, SW_RESTORE);
                SetForegroundWindow(window);
                SetActiveWindow(window);
                Sleep(100);
                SendMessageA(button, BM_CLICK, 0, 0);
                CloseHandle(turok_process);
                Sleep(30000);
                write_window_log();
                write_result(0);
                ExitProcess(0);
            }
        }
        Sleep(100);
    }

    write_result(0xFFFFFF00 | phase);
    ExitProcess(1);
}
