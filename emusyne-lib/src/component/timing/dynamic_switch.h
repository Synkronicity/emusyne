#pragma once
#include "component/timing/dynamic_service.h"

namespace DYNAMIC {
inline void restart_pacer(service &s, bool paced) {
    s.paced = paced;
    s.pacer.frames = 0;
    s.in_service = false;
    s.service_until = 0;
    s.pace_check_board = 0;
}

inline u64 board_tsc(u64 board, u64 board_hz, u64 tsc_hz) {
    return static_cast<u64>(static_cast<unsigned __int128>(board) * tsc_hz / board_hz);
}

template<class Cpu>
void enter_dynamic(service &s, clock &c, Cpu &cpu, bool paced, u64 board_tsc) {
    cpu.tsc_offset += cpu.timestamp_cycles(cpu.cpu_clock()) - board_tsc;
    s.tsc_carry = board_tsc;
    c.anchored = false;
    restart_pacer(s, paced);
    cpu.set_dynamic_timing(true, paced);
}

template<class Cpu>
void leave_dynamic(service &s, const host_timer &host, Cpu &cpu, u64 cpu_clock) {
    const u64 shown = cpu.dynamic_timestamp_at(host.counter());
    if (host.disarm) host.disarm();
    if (host.unprotect_checkpoint) host.unprotect_checkpoint();
    restart_pacer(s, false);
    cpu.set_dynamic_timing(false, false);
    cpu.set_cpu_clock(cpu_clock);
    cpu.tsc_offset += shown - cpu.timestamp_cycles(cpu_clock);
}
}
