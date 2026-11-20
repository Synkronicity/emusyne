// C:\xboxdash.xbe, the program the kernel runs when it finds no game disc to boot.
#include <hal/debug.h>
#include <hal/video.h>
#include <hal/xbox.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define DISC_TITLE "\\Device\\CdRom0\\default.xbe"

static BOOL disc_has_title(void)
{
    ANSI_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK status;
    HANDLE file;
    RtlInitAnsiString(&path, DISC_TITLE);
    InitializeObjectAttributes(&attributes, &path, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&file, GENERIC_READ, &attributes, &status, FILE_SHARE_READ, FILE_NON_DIRECTORY_FILE)))
        return FALSE;
    NtClose(file);
    return TRUE;
}

int main(void)
{
    XVideoSetMode(640, 480, 32, REFRESH_DEFAULT);
    for (int line = 0; line < 10; line++) debugPrint("\n");
    debugPrint("            Insert an Xbox game disc to play.\n");
    for (;;) {
        if (disc_has_title()) XLaunchXBE(DISC_TITLE);
        Sleep(500);
    }
    return 0;
}
