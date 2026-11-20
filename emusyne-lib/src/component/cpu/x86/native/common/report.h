#pragma once
#include <cstdio>
#include <mutex>
#include <string>
#include "helpers/console_diagnostics.h"
#include "helpers/int.h"

namespace X86 {
inline std::mutex native_report_mutex;
inline std::string native_report_last;
inline void native_report_enable(u32 threshold, bool requested_zero, bool async, bool tiered,
                                 const char *source) {
    char line[200];
    snprintf(line, sizeof line, "by %s: threshold=%u%s, pipeline=%s%s", source, threshold,
             requested_zero ? " (requested 0: compile on first entry)" : "",
             async ? "async" : "synchronous", tiered ? ", tiered" : "");
    std::lock_guard lock(native_report_mutex);
    if (native_report_last == line) return;
    if (console_diagnostics)
        fprintf(stderr, "[x86-native] %s %s\n", native_report_last.empty() ? "enabled" : "reconfigured", line);
    native_report_last = line;
}

inline void native_report_disable() {
    std::lock_guard lock(native_report_mutex);
    if (native_report_last.empty() || native_report_last == "disabled") return;
    if (console_diagnostics) fprintf(stderr, "[x86-native] disabled\n");
    native_report_last = "disabled";
}
} // namespace X86
