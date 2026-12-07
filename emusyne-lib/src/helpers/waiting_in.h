#pragma once
// The blocking call a thread is in, named while it waits: a report of where the thread stopped (the Android
// app's watchdog) says it beside the stack.
namespace jsm {
inline thread_local const char *waiting_in = nullptr;

struct waiting {
    const char *outer;
    explicit waiting(const char *what) : outer(waiting_in) { waiting_in = what; }
    ~waiting() { waiting_in = outer; }
    waiting(const waiting &) = delete;
    waiting &operator=(const waiting &) = delete;
};
}
