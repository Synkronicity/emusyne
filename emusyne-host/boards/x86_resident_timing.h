#pragma once
#include <algorithm>
#include <cstdint>
#include "component/timing/dynamic_host.h"

namespace el1::x86_resident {
// The cores' timer on an x86-64 resident host. Host names its timer functions.
// The PC's: a host thread stops the VP at the deadline.
template<class Host>
inline void fill_dynamic_timer(DYNAMIC::host_timer &host, uint64_t hz) {
    host.counter = Host::guest_counter;
    host.counter_hz = hz;
    host.arm = Host::schedule_service_timer;
    host.disarm = Host::unschedule_service_timer;
    host.wait_until = Host::wait_until;
    host.unprotect_checkpoint = Host::unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    host.hold_spin_ticks = hz * 150 / 1'000'000;
}

// The Xbox's: the VM's own local APIC.
template<class Host>
inline void fill_resident_timer(DYNAMIC::host_timer &host, uint64_t hz) {
    host.counter = Host::guest_counter;
    host.counter_hz = hz;
    host.arm = Host::resident_schedule_service_timer;
    host.disarm = Host::resident_unschedule_service_timer;
    host.wait_until = Host::resident_wait_until;
    host.halt_until_event = Host::resident_halt_until_event;
    host.unprotect_checkpoint = Host::unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    // The local APIC's one-shot floor: ~100 us.
    host.hold_spin_ticks = hz * 150 / 1'000'000;
    host.lazy_unschedule = true;
    host.wake = Host::request_resident_wake;
}
} // namespace el1::x86_resident
