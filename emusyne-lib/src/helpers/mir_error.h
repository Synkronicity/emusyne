#pragma once
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include "mir.h"

namespace jsm::mir_code {
// An error of MIR's in a compiler that has no other way to go: its text, then the program ends. MIR's own handler calls exit(1),
// whose handlers waited for good on what the machine's other threads held: no picture, and nothing said but on stderr.
// (The PowerPC tier has its own: it declines the compile.)
__attribute__((noreturn)) inline void end_on_error(MIR_error_type_t type, const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::fprintf(stderr, "[mir] the code generator refused what a recompiler gave it (error %d): %s. Emusyne ends here.\n",
                 static_cast<int>(type), text);
    std::fflush(stderr);
    std::abort();
}
} // namespace jsm::mir_code
