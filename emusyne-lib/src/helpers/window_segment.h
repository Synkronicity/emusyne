#pragma once

// x86-64: a segment whose base is the running thread's window onto a 32-bit guest's memory. Native code's access is then one
// instruction with an address-size prefix, `movbe eax, fs:[ecx + edx + 8]`: the sum wraps at 32 bits as the guest's does, and
// the segment's base takes it into the window. (Through a register, the sum has to be made apart first: an instruction more at
// all but 3% of the accesses.)
//
// The host layer says which segment is free where the machine runs, before it runs: FS inside WHP's VM (Win64 code has no use
// for it). None by default: Windows does not keep a user thread's FS base over a context switch, and Linux's own code uses FS.
#include "helpers/int.h"

enum class window_segment : u8 { none = 0, fs = 0x64, gs = 0x65 }; // (its prefix byte)
inline window_segment g_window_segment = window_segment::none;

inline void set_window_base(const void *window) {
#if defined(__x86_64__)
    if (g_window_segment == window_segment::fs) asm volatile("wrfsbase %0" ::"r"(window));
    else if (g_window_segment == window_segment::gs) asm volatile("wrgsbase %0" ::"r"(window));
#else
    (void)window;
#endif
}
