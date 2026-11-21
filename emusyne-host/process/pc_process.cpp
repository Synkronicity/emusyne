#include "pc_process.h"
#include "process_host.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/mir_code_allocator.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "system/xbox/xbox_bus.h"
#include "helpers/test_env.h"

namespace process_host {
namespace {
XBOX::core *dynamic_xbox{};
uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    return static_cast<XBOX::core *>(opaque)->dynamic_timer_interrupt(pc, counter, false, registers);
}

uint64_t xbox_renderer_wake(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    if (!static_cast<XBOX::core *>(opaque)->dynamic_renderer_woke(false)) return 0;
    return xbox_dynamic_timer(opaque, pc, counter, registers);
}

bool xbox_dynamic_checkpoint(void *opaque, u64 address, u64 *gprs, u64 &pc) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const auto offset = static_cast<u32>(address - reinterpret_cast<u64>(xbox->checkpoint_page()));
    xbox->dynamic.checkpoints++;
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        const u64 exit = xbox->cpu.native_checkpoint_exit(pc);
        if (!exit) return false;
        pc = exit;
    } else xbox->cpu.dynamic_checkpoint(offset, pc, gprs);
    unprotect_checkpoint();
    return true;
}

// The APU thread's wait. The CPU publishes with a plain store, which clears this core's exclusive
// monitor and so ends the WFE; the event stream and the bound cover a wake lost between the load and
// the WFE.
void apu_thread_wait(const volatile u64 *word, u64 seen, u32 us) {
    const u64 deadline = guest_counter() + guest_counter_frequency() * us / 1'000'000;
    for (;;) {
        u64 value;
        __asm__ __volatile__("ldaxr %0, [%1]" : "=r"(value) : "r"(word) : "memory");
        if (value != seen) break;
        __asm__ __volatile__("wfe" ::: "memory");
        if (guest_counter() >= deadline) break;
    }
    __asm__ __volatile__("clrex" ::: "memory");
}

int xbox_host_call(int (*fn)(void *), void *context) { return fn(context); }

void release_xbox(void *board) {
    if (board != dynamic_xbox) return;
    set_timer_handlers(nullptr, nullptr, nullptr);
    unschedule_service_timer();
    X86::host_mmu::set_checkpoint_handler(nullptr, nullptr, nullptr);
    set_checkpoint_page(nullptr);
    dynamic_xbox = nullptr;
}
} // namespace

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    const uint64_t hz = guest_counter_frequency();
    u8 *const page = xbox->checkpoint_page();
    const char *failed = !hz                                                  ? "no counter frequency"
        : !page                                                               ? "the CPU has no adjacent checkpoint page"
        : !set_timer_handlers(&xbox_dynamic_timer, &xbox_renderer_wake, xbox) ? "no service signal" : nullptr;
    if (failed) {
        std::fprintf(stderr, "[process-host] cannot install the Xbox's dynamic timing: %s\n", failed);
        return false;
    }
    set_checkpoint_page(page);
    X86::host_mmu::set_checkpoint_handler(page, &xbox_dynamic_checkpoint, xbox);
    dynamic_xbox = xbox;
    auto &host = xbox->dynamic.host;
    host.counter = &guest_counter;
    host.counter_hz = hz;
    host.arm = &schedule_service_timer;
    host.disarm = &unschedule_service_timer;
    host.wait_until = &wait_until;
    host.halt_until_event = &halt_until_event;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.release = &release_xbox;
    host.watchdog_ticks = service_watchdog_ticks();
    host.hold_spin_ticks = hz * 100 / 1'000'000;
    const char *wake = test_env("XBOX_RENDERER_WAKE");
    host.wake = wake && !std::strcmp(wake, "0") ? nullptr : &request_wake;
    xbox->set_apu_thread_host(&apu_thread_wait, &use_every_core, &nap);
#if defined(__ANDROID__)
    jsm::mir_code::prepare_compiler_thread = [] { use_every_core(); return true; };
#endif
    xbox->host_call = &xbox_host_call;
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    std::fprintf(stderr, "[process-host] Xbox dynamic timing: counter %llu Hz, clock thread, service signal\n",
                 static_cast<unsigned long long>(hz));
    return true;
}
} // namespace process_host
