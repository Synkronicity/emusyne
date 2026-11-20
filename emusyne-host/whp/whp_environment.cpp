#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include <cstddef>
#include <cstring>
#include <iterator>
namespace {
char storage[1 << 20];
char *entries[4096];
size_t count{};
bool captured{};
char *(*host_getenv)(const char *);
unsigned fold(unsigned c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
struct change { char name[64]; char value[64]; bool removed; };
change changes[64];
size_t change_count{};
bool same_name(const char *a, const char *b) {
    while (*a && *b && fold(static_cast<unsigned char>(*a)) == fold(static_cast<unsigned char>(*b))) { ++a; ++b; }
    return !*a && !*b;
}
}

namespace whp {
bool set_environment(const char *name, const char *value) {
    if (!name || std::strlen(name) >= sizeof change::name ||
        (value && std::strlen(value) >= sizeof change::value)) return false;
    size_t index = 0;
    while (index < change_count && !same_name(changes[index].name, name)) ++index;
    if (index == std::size(changes)) return false;
    auto &entry = changes[index];
    std::strcpy(entry.name, name);
    entry.removed = !value;
    std::strcpy(entry.value, value ? value : "");
    if (index == change_count) ++change_count;
    return true;
}

bool capture_environment() {
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    host_getenv = reinterpret_cast<decltype(host_getenv)>(GetProcAddress(crt, "getenv"));
    using environ_function = char ***(*)();
    const auto environment = reinterpret_cast<environ_function>(GetProcAddress(crt, "__p__environ"));
    if (!host_getenv || !environment) return false;
    char **source = *environment();
    size_t used = 0;
    count = 0;
    for (; source && *source; ++source) {
        if (count == 4096) return false;
        entries[count++] = storage + used;
        for (const char *p = *source;; ++p) {
            if (used == sizeof(storage)) return false;
            storage[used++] = *p;
            if (!*p) break;
        }
    }
    captured = true;
    return true;
}
}

extern "C" char *getenv(const char *name) {
    for (size_t i = 0; name && i < change_count; ++i)
        if (same_name(changes[i].name, name)) return changes[i].removed ? nullptr : changes[i].value;
    if (!whp::resident()) {
        if (!host_getenv) host_getenv = reinterpret_cast<decltype(host_getenv)>(
            GetProcAddress(GetModuleHandleW(L"ucrtbase.dll"), "getenv"));
        return host_getenv(name);
    }
    if (!captured || !name) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        const char *key = name;
        char *entry = entries[i];
        while (*key && *entry && *entry != '=' && fold(static_cast<unsigned char>(*key)) == fold(static_cast<unsigned char>(*entry))) {
            ++key; ++entry;
        }
        if (!*key && *entry == '=') return entry + 1;
    }
    return nullptr;
}
