#include <stdint.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static char hex_digit(uint32_t value) {
    value &= 15;
    return (char)(value < 10 ? '0' + value : 'A' + value - 10);
}

static char message[] = "LoadLibrary glide2x.dll: error 0x00000000\r\n";

__declspec(noreturn) void __stdcall entry(void) {
    HMODULE module = LoadLibraryA("glide2x.dll");
    const DWORD error = module ? 0 : GetLastError();
    char *digits = message + sizeof("LoadLibrary glide2x.dll: error 0x") - 1;
    for (uint32_t digit = 0; digit < 8; digit++)
        digits[digit] = hex_digit(error >> ((7 - digit) * 4));

    HANDLE file = CreateFileA("C:\\GLIDE.LOG", GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, message, sizeof message - 1, &written, NULL);
        CloseHandle(file);
    }
    ExitProcess(module ? 0 : 1);
}
