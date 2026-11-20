#pragma once
// The counter is the generic timer's virtual count, which EL0 reads directly.
#include <cstdint>

namespace process_host {
uint64_t guest_counter();
uint64_t guest_counter_frequency();
uint64_t service_watchdog_ticks();

struct timer_registers {
    void *context{}; // the signal's ucontext_t
    bool protect_checkpoint() const;
};
using timer_handler = uint64_t (*)(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers);
bool set_timer_handlers(timer_handler timer, timer_handler wake, void *opaque);
// On Android the CPU's thread keeps to the device's fastest cores, and a thread it starts would
// inherit that.
void use_every_core();
void schedule_service_timer(uint64_t compare);
void unschedule_service_timer();
void request_wake();
void wait_until(uint64_t counter);
void halt_until_event(uint64_t counter, const volatile bool *woken);
bool nap(uint64_t ticks);

void set_checkpoint_page(void *page);
void unprotect_checkpoint();
}
