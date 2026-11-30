#include <cstdlib>
#include <cassert>

#include "ps1_bus.h"
#include "ps1_timers.h"

#define ADDBUS 0

namespace PS1 {
void TIMER::deschedule()
{
    if (overflow.still_sched) {
        bus->scheduler.delete_if_exist(overflow.sched_id);
    }
}

void TIMER::reset()
{
    on_system_clock = 1;
    mode.u = 0;
    deschedule();
    start.cycle = 0;
    start.value = 0;
    running = 1;
}

void TIMER::vblank(u64 key) {
    if (!mode.sync_enable) return;
    if (key == 0) { // vblank ends
        switch (mode.sync_mode) {
            case 0: // 0 = Pause counter during Vblank(s)
                enable();
                break;
            case 2: // 2 = Reset counter to 0000h at Vblank(s) and pause outside of Vblank
                disable();
                break;
            default:
                break;
        }
    }
    else { // vblank begins
        switch (mode.sync_mode) {
            case 0: // 0 = Pause counter during Vblank(s)
                disable();
                break;
            case 1: // 1 = Reset counter to 0000h at Vblank(s)
                restart(0);
                break;
            case 2: // 2 = Reset counter to 0000h at Vblank(s) and pause outside of Vblank
                restart(0);
                enable();
                break;
            case 3: // 3 = Pause until Vblank occurs once, then switch to Free Run
                enable();
                mode.sync_enable = 0;
                break;
        }
    }
}

void TIMER::hblank(u64 key)
{
    if (key == 0) { // hblank off
        if (mode.sync_enable) {
            switch (mode.sync_mode) {
                case 0: // 0 = Pause counter during Hblank(s)
                    enable();
                    break;
                case 1: // 1 = Reset counter to 0000h at Hblank(s)
                    break;
                case 2: // 2 = Reset counter to 0000h at Hblank(s) and pause outside of Hblank
                    disable();
                    break;
                case 3: // 3 = Pause until Hblank occurs once, then switch to Free Run
                    break; }
        }
    }
    else { // hblank on
        if (mode.sync_enable) {
            switch (mode.sync_mode) {
                case 0: // 0 = Pause counter during Hblank(s)
                    disable();
                    break;
                case 1: // 1 = Reset counter to 0000h at Hblank(s)
                    restart(0);
                    break;
                case 2: // 2 = Reset counter to 0000h at Hblank(s) and pause outside of Hblank
                    restart(0);
                    enable();
                    break;
                case 3: // 3 = Pause until Hblank occurs once, then switch to Free Run
                    enable();
                    mode.sync_enable = 0;
                    break;

            }
        }
    }
}

u64 core::dotclock()
{
    return (u64)(static_cast<float>(clock.master_cycle_count) * clock.dot.ratio.cpu_to_dotclock);
}

// Ticks between two arrivals at the target with ZRET set. The counter reaches the target by counting into
// it, and reaching it holds 0000h for two cycles on the system clock (a target of T repeats every T+2
// cycles); Timer 2 on System Clock/8 repeats every T ticks. A target of 0000h is only reached by wrapping
// from FFFFh, so the counter runs the full range.
u64 TIMER::target_period() const
{
    if (target == 0) return on_system_clock ? 0x10001 : 0x10000;
    if (on_system_clock) return static_cast<u64>(target) + 2;
    if (num == 2) return target;
    return static_cast<u64>(target) + 1;
}

// Ticks from counting up from s until it first reaches the target: a counter at or above the target
// runs to FFFFh and wraps first.
u64 TIMER::first_reach(u64 s) const
{
    return s < target ? target - s : 0x10000 - s + target;
}

// The counter e ticks after counting up from s, with ZRET.
u32 TIMER::zret_value(u64 s, u64 e) const
{
    const u64 d = first_reach(s);
    if (e <= d) return static_cast<u32>((s + e) & 0xFFFF);
    const u64 p = (e - d - 1) % target_period();
    if (on_system_clock) return p < 2 ? 0 : static_cast<u32>(p - 1);
    return static_cast<u32>(p);
}

// The counter e ticks after it started counting from start.value.
u32 TIMER::value_after(u64 e) const
{
    const u64 s = start.value & 0xFFFF;
    if (!mode.reset_when) return static_cast<u32>((s + e) & 0xFFFF);
    return zret_value(s, e);
}

u32 TIMER::read_clk(u64 clk) const
{
    if (!running || clk <= start.cycle) return static_cast<u32>(start.value & 0xFFFF);
    return value_after(clk - start.cycle);
}

// Ticks after start.cycle at which the counter next reaches the target and FFFFh, later than e_after
// (~0 when it never does).
void TIMER::reach_times(u64 e_after, u64 &at_target, u64 &at_ffff) const
{
    const u64 s = start.value & 0xFFFF;
    const u64 T = target;
    if (mode.reset_when) {
        const u64 first = first_reach(s);
        const u64 P = target_period();
        at_target = first;
        if (at_target <= e_after) at_target = first + ((e_after - first) / P + 1) * P;
        if (T == 0xFFFF) at_ffff = at_target;
        else if (T == 0) at_ffff = at_target - 1 > e_after ? at_target - 1 : at_target - 1 + P; // just before each wrap
        else if (s > T && 0xFFFF - s > e_after) at_ffff = 0xFFFF - s; // once, on the way to the first wrap
        else at_ffff = ~0ull;
    }
    else {
        at_ffff = 0xFFFF - s;
        at_target = (T > s) ? (T - s) : (T + 0x10000 - s);
        if (at_ffff <= e_after) at_ffff += ((e_after - at_ffff) / 0x10000 + 1) * 0x10000;
        if (at_target <= e_after) at_target += ((e_after - at_target) / 0x10000 + 1) * 0x10000;
    }
}

// Sets the reached-target and reached-FFFFh flags for every arrival since they were last brought up to date.
void TIMER::update_flags()
{
    const u64 now = get_clock_source();
    if (running && now > start.cycle) {
        const u64 e_from = flags_clk > start.cycle ? flags_clk - start.cycle : 0;
        const u64 e_now = now - start.cycle;
        if (e_now > e_from) {
            u64 at_target, at_ffff;
            reach_times(e_from, at_target, at_ffff);
            if (at_target <= e_now) mode.reached_target = 1;
            if (at_ffff <= e_now) mode.reached_ffff = 1;
        }
    }
    flags_clk = now;
}

// Reading the mode register returns the reached flags and clears them.
u32 TIMER::read_mode()
{
    update_flags();
    const u32 v = mode.u;
    mode.reached_target = 0;
    mode.reached_ffff = 0;
    return v;
}

u64 TIMER::get_clock_source()
{
    //if (num == 1) printf("\nTimer %d on system clock: %d. master count:%lld", num, on_system_clock, bus->clock.master_cycle_count);
    if (on_system_clock) return bus->clock_current();
    switch(num) {
        case 0:
            return bus->dotclock();
        case 1:
            return bus->clock.hblank_clock;
        case 2:
            //printf("\nRETURN BUS CLOCK/8 bus->clock.master_cycle_count >> 3 %d", static_cast<u32>(bus->clock.master_cycle_count >> 3));
            return bus->clock_current() >> 3;
        default:
            NOGOHERE;
    }
    return 0;
}

u32 TIMER::read() {
    u32 v = read_clk(get_clock_source());
    static u32 last=0;
    //printf("\nReading timer num %d: %d diff:%d diffhex:%x @%lld", num, v, v - last, v - last, bus->clock.master_cycle_count);
    last = v;
    return v;
}

void timer_irq_down(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    auto *t = &th->timers[key];
    t->mode.irq_request = 1; // 1 = no
    th->set_irq(static_cast<IRQ>(IRQ_TMR0+key), 0);
}


// Determine ticks until overflow
// Schedule if it's not at the same time
void TIMER::disable()
{
    update_flags();
    if (!running) return;
    start.value = read_clk(get_clock_source());
    running = 0;
    if (overflow.still_sched) {
        bus->scheduler.delete_if_exist(overflow.sched_id);
    }
}

u64 core::time_til_next_hblank(u64 clk)
{

    // Determine which cycle of current line
    u64 line_cycle = (clk - clock.frame_cycle_start) % clock.timing.scanline.cycles;

    if (line_cycle >= clock.timing.scanline.hblank.start_on_cycle) { // We're in the hblank portion of a line,
        // Account for rest of scanline
        return (clock.timing.scanline.cycles - line_cycle) + clock.timing.scanline.hblank.start_on_cycle;
    }
    else { // We're not in the hblank portion of a line.
        return clock.timing.scanline.hblank.start_on_cycle - line_cycle;
    }
}

u64 core::calculate_timer1_hblank(u32 diff)
{
    // This routine answers one question:
    // How many CPU cycles until x hblanks have happened?

    u64 clk = clock_current();
    // First, determine time til next hblank
    u64 nd = time_til_next_hblank(clk);
    assert(diff!=0);
    diff--;
    nd += clock.timing.scanline.cycles * diff;
    return nd;
}

void TIMER::do_irq() {
    if (did_irq && !mode.irq_repeat) return; // One-shot mode
    if (mode.irq_toggle) { // 1 = toggle
        mode.irq_request ^= 1;
        // 0 = short 1-bit pulse. 1 = toggle
    }
    else {
        mode.irq_request = 0;
    }
    bus->set_irq(static_cast<IRQ>(IRQ_TMR0+num), mode.irq_request ^ 1);
    if (mode.irq_request == 0 && !mode.irq_toggle) {
        // Schedule pulse-down
        bus->scheduler.only_add_abs(bus->clock_current() + 20, num, bus, &timer_irq_down, nullptr,
            scheduler_identity(*bus, PSCB_timer_irq_down));
    }
    did_irq = true;
}

void timer_overflow(void *ptr, u64 timer_num, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<TIMER *>(ptr);
    auto *t = &th->bus->timers[timer_num];
    t->update_flags();
    if ((t->overflow.at & 1) && t->mode.irq_on_target) t->do_irq();
    if ((t->overflow.at & 2) && t->mode.irq_on_ffff) t->do_irq();
    t->reschedule();
}

// Schedules the next IRQ: the next time the counter reaches its target or FFFFh with that IRQ enabled. The
// count is worked out from start, mode and target when read, and the reached flags when the mode is read.
void TIMER::reschedule()
{
    if (!running || !(mode.irq_on_target || mode.irq_on_ffff)) {
        deschedule();
        return;
    }

    const u64 clk = get_clock_source();
    const u64 e_now = clk > start.cycle ? clk - start.cycle : 0;
    u64 at_target, at_ffff;
    reach_times(e_now, at_target, at_ffff);
    if (!mode.irq_on_target) at_target = ~0ull;
    if (!mode.irq_on_ffff) at_ffff = ~0ull;
    const u64 reach = at_target < at_ffff ? at_target : at_ffff;
    overflow.at = (at_target == reach ? 1u : 0u) | (at_ffff == reach ? 2u : 0u);
    u64 diff = start.cycle + reach - clk;

    // Now convert to our clock cycles...
    if (!on_system_clock) {
        switch(num) {
            case 0: // dot clock ticks to CPU cycles (dotclock() is CPU cycles times cpu_to_dotclock)
                diff = static_cast<u64>(static_cast<float>(diff) / bus->clock.dot.ratio.cpu_to_dotclock) + 1;
                break;
            case 1: // on hblank
                diff = bus->calculate_timer1_hblank(static_cast<u32>(diff > 0xFFFFFFFF ? 0xFFFFFFFF : diff));
                break;
            case 2: // System Clock/8: the tick boundary in CPU cycles
                diff = ((clk + diff) << 3) - bus->clock_current();
                break;
            default:
                NOGOHERE;
        }
    }

    u64 on_cycle = bus->clock_current() + (diff ? diff : 1);

    bool do_sched = true;
    if (overflow.still_sched) {
        if (overflow.sch_cycle != on_cycle) {
            deschedule();
        }
        else { // it's already scheduled for the proper time
            do_sched = false;
        }
    }
    if (do_sched) {
        overflow.sch_cycle = on_cycle;
        overflow.sched_id = bus->scheduler.only_add_abs(on_cycle, num, this, &timer_overflow, &overflow.still_sched,
            scheduler_identity(*bus, PSCB_timer_overflow_0 + num));
    }
}

void TIMER::enable()
{
    update_flags();
    if (running) return;

    running = 1;

    start.cycle = get_clock_source();
    reschedule();
}

// Whether a Timer 0 or 1 counts right after its mode is set, given whether its blank is active: mode 0
// pauses during the blank, mode 2 counts only during it, mode 3 waits for the next one.
bool TIMER::sync_running(u32 in_blank) const
{
    if (!mode.sync_enable) return true;
    switch (mode.sync_mode) {
        case 0: return !in_blank;
        case 2: return in_blank != 0;
        case 3: return false;
        default: return true;
    }
}

void TIMER::setup() {
    switch (num) {
        case 0:
            // Need to determine if this timer is on sysclk or not,
            on_system_clock = (mode.clock_source & 1) ^ 1;

            running = sync_running(bus->clock.in_hblank);
            // A mode write holds the counter at 0000h for two system clock cycles.
            start.cycle = get_clock_source() + (on_system_clock ? 1 : 0);

            // Determine overflow timing
            reschedule();
            break;
        case 1:
            // Need to determine if this timer is on sysclk or not,
            on_system_clock = (mode.clock_source & 1) ^ 1;

            running = sync_running(bus->clock.in_vblank);
            // A mode write holds the counter at 0000h for two system clock cycles.
            start.cycle = get_clock_source() + (on_system_clock ? 1 : 0);

            // Determine overflow timing
            reschedule();
            break;
        case 2:
            // Need to determine if this timer is on sysclk or not,
            on_system_clock = mode.clock_source < 2;

            // If it is running or not currently,
            if (mode.sync_enable) {
                running = (mode.sync_mode == 1) || (mode.sync_mode == 2);
            }
            else running = 1;

            // A mode write holds the counter at 0000h for two system clock cycles.
            start.cycle = get_clock_source() + (on_system_clock ? 1 : 0);

            // Determine overflow timing
            reschedule();
            break;
    }
}


void TIMER::reset(u32 reset_to)
{
    start.cycle = bus->clock_current() + ADDBUS;
    start.value = reset_to;
    mode.irq_request = 1; // 1 = no!
}

// A sync event restarts the count from a value at once.
void TIMER::restart(u32 val)
{
    update_flags();
    start.value = val & 0xFFFF;
    start.cycle = get_clock_source();
    reschedule();
}

// A written value holds for two system clock cycles before counting on.
void TIMER::write(u32 val, u8 sz)
{
    update_flags();
    start.value = val & 0xFFFF;
    start.cycle = get_clock_source() + (on_system_clock ? 1 : 0);
    reschedule();
}

void TIMER::write_target(u32 val, u8 sz)
{
    update_flags();
    //printf("\nWR TARGET%d:%04x", num, val);
    target = val & 0xFFFF;
    reschedule();
}

void TIMER::write_mode(u32 val, u8 sz)
{
    update_flags();
    val &= 0b1111111111;
    u32 old_mode = mode.u;
    mode.u = (mode.u & 0b1111110000000000) | val;
    did_irq = false;
    start.value = 0;

    if (old_mode != mode.u) setup();
    else {
        start.cycle = get_clock_source() + (on_system_clock ? 1 : 0);
        reschedule();
    }

    mode.irq_request = 1;
    bus->set_irq(static_cast<IRQ>(IRQ_TMR0+num), 0);
}

void reg_timer_cbs(core *bus, scheduler_t &s) {
    s.register_callback(scheduler_identity(*bus, PSCB_timer_irq_down), bus, &timer_irq_down, &timer_irq_down, nullptr);
    for (auto &timer : bus->timers) {
        s.register_callback(scheduler_identity(*bus, PSCB_timer_overflow_0 + timer.num), &timer, &timer_overflow,
            &timer_overflow, &timer.overflow.still_sched);
        s.register_cancellation_pointer(&timer.overflow.sched_id, &bus->scheduler_device_id, PSCP_timer_0 + timer.num);
    }
}

}
