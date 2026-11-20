#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <setjmp.h>
#include <cstddef>
#include "whp_runtime.h"
static_assert(sizeof(_JUMP_BUFFER) == 256);
static_assert(offsetof(_JUMP_BUFFER, Rip) == 80);
static_assert(offsetof(_JUMP_BUFFER, MxCsr) == 88);
static_assert(offsetof(_JUMP_BUFFER, Xmm6) == 96);

extern "C" [[noreturn]] void whp_raw_longjmp(void *, int);
extern "C" [[noreturn]] void whp_longjmp(void *buffer, int value) {
    if (whp::resident()) whp_raw_longjmp(buffer, value);
    using function = void (*)(void *, int);
    const auto host = reinterpret_cast<function>(GetProcAddress(GetModuleHandleW(L"ucrtbase.dll"), "longjmp"));
    host(buffer, value);
    __builtin_unreachable();
}

// MinGW translation units import this pointer; the Windows CRT and other DLLs retain their own.
extern "C" { void (*__imp_longjmp)(void *, int) = &whp_longjmp; }
