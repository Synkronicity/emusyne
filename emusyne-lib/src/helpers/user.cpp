#include "user.h"

#if defined(_WIN32)
#include <windows.h>
#include <cstdlib>
#else
#include <cstdio>
#include <unistd.h>
#include <pwd.h>
#include <cstdlib>
#endif

const char* get_user_dir()
{
#if defined(_WIN32)
    const char *home_dir = getenv("USERPROFILE");
    if (!home_dir)
        home_dir = getenv("HOME");
#elif !defined (FOR_DREAMCAST)
    const char *home_dir = getenv("HOME");

    if (!home_dir) {
        passwd* pwd = getpwuid(getuid());
        if (pwd)
            home_dir = pwd->pw_dir;
    }
#else
    const char *home_dir = "/";
    printf("\nSOMEHOW GOT HERE...\n");
#endif
    return home_dir ? home_dir : "";
}
