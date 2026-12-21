#include "host_language.h"
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace {
// A two-letter code at the start of text, ended by its end or a non-letter.
bool from_text(const char *text, char (&code)[3]) {
    const auto letter = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; };
    if (!text || !letter(text[0]) || !letter(text[1]) || letter(text[2])) return false;
    code[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
    code[1] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[1])));
    code[2] = 0;
    return true;
}
}

bool query_host_language(char (&code)[3]) {
#if defined(_WIN32)
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 2) {
        const char text[4]{static_cast<char>(name[0]), static_cast<char>(name[1]), static_cast<char>(name[2]), 0};
        if (from_text(text, code)) return true;
    }
#elif defined(__APPLE__)
    if (CFArrayRef preferred = CFLocaleCopyPreferredLanguages()) {
        bool found = false;
        if (CFArrayGetCount(preferred) > 0) {
            char text[32]{};
            const auto first = static_cast<CFStringRef>(CFArrayGetValueAtIndex(preferred, 0));
            if (CFStringGetCString(first, text, sizeof text, kCFStringEncodingUTF8)) found = from_text(text, code);
        }
        CFRelease(preferred);
        if (found) return true;
    }
#endif
    for (const char *name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char *value = std::getenv(name);
        if (value && std::strlen(value) >= 2 && std::strcmp(value, "POSIX") && from_text(value, code)) return true;
    }
    return false;
}
