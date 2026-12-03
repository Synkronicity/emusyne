#pragma once
// Android: each step of a start and a launch said in the log ([trace]), a beat every few seconds, and the stack
// of the UI thread or the emulation thread when either stops turning for a while ([watchdog]); a fatal
// signal's stack goes there too ([crash]). Elsewhere these do nothing.
#include <chrono>

namespace app_trace {
// Seconds since the log began: each line of an Android log starts with them.
inline double seconds() {
    static const auto origin = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - origin).count();
}
}

#if defined(__ANDROID__)
namespace app_trace {
// The log file's descriptor: reports written straight to it outlive the pipe that carries stdout and stderr.
// A fatal signal's report from here on; the rest once tracing begins ([settings] trace_log = 1).
void start(int log_fd);
void begin_tracing();
bool tracing();
void mark(const char *format, ...) __attribute__((format(printf, 1, 2)));
// The UI loop's turn.
void ui_beat();
// The UI thread waits on purpose (a system picker over the app).
void ui_waiting(bool waiting);
void foreground(bool in_front);
// On the emulation thread: its start, and around each frame's work.
void emu_thread_begin();
void emu_work(bool inside);
void emu_thread_end();
}
#else
namespace app_trace {
inline void start(int) {}
inline void begin_tracing() {}
inline bool tracing() { return false; }
inline void mark(const char *, ...) {}
inline void ui_beat() {}
inline void ui_waiting(bool) {}
inline void foreground(bool) {}
inline void emu_thread_begin() {}
inline void emu_work(bool) {}
inline void emu_thread_end() {}
}
#endif
