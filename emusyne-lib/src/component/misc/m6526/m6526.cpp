//
// Created by . on 11/29/25.
//

#include <cstdio>
#include <cstdlib>

#include "m6526.h"

namespace M6526 {

// A flag qualified at clock N raises the pin and sets ICR bit 7 at N. A read one clock earlier:
// the assertion survives the acknowledgement and fires at N+1.
enum : u32 {
    IFR_ACK1 = 0x0001, IFR_ACK0 = 0x0002, IFR_ACK_1 = 0x0004, IFR_ACK_2 = 0x0008,
    IFR_D7SET1 = 0x0010, IFR_D7SET0 = 0x0020, IFR_D7SET_1 = 0x0040,
    IFR_RAISE1 = 0x0100, IFR_RAISE0 = 0x0200, IFR_RAISE_1 = 0x0400,
    IFR_READ0 = 0x1000, IFR_READ1 = 0x2000, IFR_READ2 = 0x4000,
    IFR_CLEAR = IFR_ACK_2 | IFR_D7SET_1 | IFR_RAISE_1 | IFR_READ2,
};
static constexpr u8 IFR_SOURCES = 0x1F;
static constexpr u8 IFR_IR = 0x80;

bool timer::clock_timer(bool phi2, bool step, bool oneshot) {
    const bool count_now = count_pipe & 2;
    // Phi2 count-enable has two stages; an external step enters the
    // second stage. Stopping does not discard clocks already in flight.
    count_pipe = ((count_pipe << 1) | (phi2 ? 1 : 0) | (step ? 2 : 0)) & 3;
    oneshot_pipe = ((oneshot_pipe << 1) | oneshot) & 3;
    if (count_now && count) --count;
    // Zero is detected against the next count-enable stage. Reload suppresses
    // the following decrement, but a zero latch can underflow again next clock.
    const bool underflow = count == 0 && (count_pipe & 2);
    // Force load does not erase an underflow in the same clock. The pulse
    // still reaches PB6/PB7 and Timer B's cascade input before reload wins.
    if (load_block) {
        count = latch;
        count_pipe &= 1;
    }
    return underflow;
}

void timer::clock_load() {
    load_block = false;
    // Force-load travels through two stages. Reload wins over counting,
    // then the count enable takes one more clock to resume.
    if (load_delay && --load_delay == 0) {
        load_block = true;
    }
}

u8 chip::read(u8 addr, u8 old, bool has_effect) {
    addr &= 15;
    switch (addr) {
        case 0b0000: return read_PRA();
        case 0b0001: return read_PRB(has_effect);
        case 0b0010: return regs.DDRA;
        case 0b0011: return regs.DDRB;
        case 0b0100: return timerA.count & 0xFF;
        case 0b0101: return (timerA.count >> 8) & 0xFF;
        case 0b0110: return timerB.count & 0xFF;
        case 0b0111: return (timerB.count >> 8) & 0xFF;
        case 0b1000: case 0b1001: case 0b1010: case 0b1011:
            return read_tod(addr, has_effect);
        case 0b1100: return regs.SDR;
        case 0b1101: return read_ICR(has_effect);
        case 0b1110: return regs.CRA.u;
        case 0b1111: return regs.CRB.u;
    }
    return old;
}

u8 chip::read_PRA() {
    const u8 out = (pins.PRA_out & regs.DDRA);
    const u8 in = (pins.PRA_in & ~regs.DDRA);
    return out | in;
}

u8 chip::read_PRB(bool has_effect) {
    const u8 out = (pins.PRB_out & regs.DDRB);
    const u8 in = (pins.PRB_in & ~regs.DDRB);
    if (has_effect) {
        pins.PC = 1;
        PC_count = 1;
    }
    u8 v = out | in;
    if (regs.CRA.PBON) {
        v &= 0xBF;
        v |= (regs.CRA.OUTMODE ? timerA.toggle : timerA.out) << 6;
    }
    if (regs.CRB.PBON) {
        v &= 0x7F;
        v |= (regs.CRB.OUTMODE ? timerB.toggle : timerB.out) << 7;
    }
    return v;
}


void chip::write(u8 addr, u8 val) {
    addr &= 15;
    switch (addr) {
        case 0b0000: write_PRA(val); return;
        case 0b0001: write_PRB(val); return;
        case 0b0010: write_DDRA(val); return;
        case 0b0011: write_DDRB(val); return;
        case 0b0100:
            timerA.latch = (timerA.latch & 0xFF00) | val;
            if (timerA.load_block) timerA.count = (timerA.count & 0xff00) | val;
            return;
        case 0b0101:
            timerA.latch = (timerA.latch & 0xFF) | (val << 8);
            if (!regs.CRA.START || timerA.load_block) timerA.count = timerA.latch;
            return;
        case 0b0110:
            timerB.latch = (timerB.latch & 0xFF00) | val;
            if (timerB.load_block) timerB.count = (timerB.count & 0xff00) | val;
            return;
        case 0b0111:
            timerB.latch = (timerB.latch & 0xFF) | (val << 8);
            if (!regs.CRB.START || timerB.load_block) timerB.count = timerB.latch;
            return;
        case 0b1000: case 0b1001: case 0b1010: case 0b1011:
            write_tod(addr, val); return;
        case 0b1100: write_SDR(val); return;
        case 0b1101: write_ICR(val); return;
        case 0b1110: write_CRA(val); return;
        case 0b1111: write_CRB(val); return;
    }
}

void chip::write_CRA(u8 val) {
    if ((val ^ regs.CRA.u) & 0x40) {
        serial_edges = serial_input_bits = serial_load_delay = 0;
        serial_clock_pipe = serial_activity_pipe = 0;
        serial_buffered = false;
        pins.CNT = pins.SP = 1;
        old_CNT = pins.CNT;
    }
    if ((val & 1) && !regs.CRA.START) timerA.toggle = 1;
    regs.CRA.u = val;
    if (regs.CRA.LOAD) {
        timerA.load_delay = 2;
    }
    regs.CRA.LOAD = 0;
}

void chip::write_CRB(u8 val) {
    if ((val & 1) && !regs.CRB.START) timerB.toggle = 1;
    regs.CRB.u = val;
    if (regs.CRB.LOAD) {
        timerB.load_delay = 2;
    }
    regs.CRB.LOAD = 0;
}

u8 chip::read_ICR(bool has_effect) {
    if (!has_effect) return regs.ICR_DATA.u;
    const u64 rclk = bus_clock();
    ifr_catchup(rclk);
    rdi = rclk;
    // An assertion qualified earlier this clock still shows up in the
    // returned value even though this read acknowledges it.
    if ((ifr_delay & IFR_RAISE0) && (regs.ICR_DATA.u & IFR_SOURCES))
        regs.ICR_DATA.IR = 1;
    if (regs.ICR_DATA.u & (IFR_SOURCES | IFR_IR))
        ack_irqflags |= (regs.ICR_DATA.u & (IFR_SOURCES | IFR_IR)) | IFR_IR;
    ifr_delay |= IFR_ACK1;
    ifr_delay &= ~(IFR_RAISE0 | IFR_D7SET0);
    const u8 v = regs.ICR_DATA.u;
    ifr_delay |= IFR_READ0;
    // The 6502 polls at the penultimate cycle of the acknowledging instruction and must still
    // observe the assertion.
    irq_lower_pending = true;
    return v;
}

void chip::write_SDR(u8 val) {
    regs.SDR = val;
    if (regs.CRA.SPMODE) serial_load_delay = 2;
}

void chip::clock_serial() {
    if (serial_irq_delay && --serial_irq_delay == 0) {
        set_irq_flag(0x08);
    }
    if (serial_load_delay && --serial_load_delay == 0) {
        if (serial_edges <= 1) {
            serial_edges = serial_edges ? 17 : 16;
            serial_shift = regs.SDR;
        } else serial_buffered = true;
    }
    // Back-to-back underflows cannot produce distinct clock edges.
    const bool edge = serial_clock_pipe & 1;
    serial_clock_pipe = serial_underflow && !(serial_activity_pipe & 1);
    serial_activity_pipe = serial_underflow;
    serial_underflow = false;
    if (!edge || !serial_edges || !regs.CRA.SPMODE) return;
    --serial_edges;
    pins.CNT = !(serial_edges & 1);
    if (!pins.CNT) {
        pins.SP = serial_shift >> 7;
        if (serial_edges == 1) {
            // Completion crosses two serial stages and the IFR visibility
            // stage before a following CPU read may observe the flag.
            serial_irq_delay = 3;
            if (serial_buffered) {
                serial_shift = regs.SDR;
                serial_buffered = false;
                serial_edges = 17;
            }
        }
    } else if (serial_edges != 16) serial_shift <<= 1;
}

u8 chip::read_tod(u8 addr, bool has_effect) {
    const u8 current[4]{regs.TOD10, regs.TODSEC, regs.TODMIN, regs.TODHR};
    const u8 value = tod_latched ? tod_latch[addr - 8] : current[addr - 8];
    if (has_effect) {
        if (addr == 11 && !tod_latched) {
            for (i32 i = 0; i < 4; ++i) tod_latch[i] = current[i];
            tod_latched = true;
        }
        if (addr == 8) tod_latched = false;
    }
    return value;
}

void chip::check_alarm() {
    if (regs.TOD10 == regs.ALARM10 && regs.TODSEC == regs.ALARMSEC &&
        regs.TODMIN == regs.ALARMMIN && regs.TODHR == regs.ALARMHR) {
        set_irq_flag(0x04);
    }
}

void chip::write_tod(u8 addr, u8 val) {
    val &= addr == 8 ? 0x0f : addr == 11 ? 0x9f : 0x7f;
    if (addr == 11 && !regs.CRB.ALARM && (val & 0x1f) == 0x12) val ^= 0x80;
    u8 *clock[4]{&regs.TOD10, &regs.TODSEC, &regs.TODMIN, &regs.TODHR};
    u8 *alarm[4]{&regs.ALARM10, &regs.ALARMSEC, &regs.ALARMMIN, &regs.ALARMHR};
    auto &target = *(regs.CRB.ALARM ? alarm[addr - 8] : clock[addr - 8]);
    if (!regs.CRB.ALARM) {
        if (addr == 11) tod_stopped = true;
        if (addr == 8 && tod_stopped) {
            tod_stopped = false;
            tod_divider = 0;
        }
    }
    if (target != val) {
        target = val;
        check_alarm(); // writes to either time or alarm can create a match
    }
}

void chip::tod_pulse() {
    if (tod_stopped) return;
    // Six-state ring divider; changing CRA7 does not reset its phase.
    if (tod_divider != (regs.CRA.TODIN ? 4 : 5)) {
        tod_divider = (tod_divider + 1) % 6;
        return;
    }
    tod_divider = 0;
    regs.TOD10 = (regs.TOD10 + 1) & 15;
    if (regs.TOD10 == 10) {
        regs.TOD10 = 0;
        // Preserve the individual counter widths, including non-BCD writes.
        auto increment60 = [](u8 &value) {
            u8 lo = (value + 1) & 15, hi = value >> 4;
            bool carry = false;
            if (lo == 10) {
                lo = 0;
                hi = (hi + 1) & 7;
                if (hi == 6) { hi = 0; carry = true; }
            }
            value = (hi << 4) | lo;
            return carry;
        };
        if (increment60(regs.TODSEC) && increment60(regs.TODMIN)) {
            u8 lo = regs.TODHR & 15, hi = (regs.TODHR >> 4) & 1;
            u8 pm = regs.TODHR & 0x80;
            if ((hi && lo == 2) || (!hi && lo == 9)) {
                lo = hi;
                hi ^= 1;
            } else {
                lo = (lo + 1) & 15;
                if (hi && lo == 2) pm ^= 0x80;
            }
            regs.TODHR = pm | (hi << 4) | lo;
        }
    }
    check_alarm();
}

void chip::write_ICR(u8 val) {
    const u64 rclk = bus_clock();
    ifr_catchup(rclk);
    // write MASK
    if (!(val & 0x80)) {
        // if bit7 = 0, clear any written with 1
        regs.ICR_MASK.u &= ~(val & 0x7f);
    }
    else {
        // if bit7 = 1, set any written with 1
        regs.ICR_MASK.u |= val & 0x7f;
    }
    // Enabling a mask while a matching flag is already pending must still
    // raise the pin, unless a read one clock ago is still in the pipeline.
    if ((regs.ICR_DATA.u & regs.ICR_MASK.u & 0x7f) != 0 && !pins.IRQ) {
        if (!(ifr_delay & IFR_READ1))
            ifr_delay |= IFR_RAISE0 | IFR_D7SET0;
    }
}

void chip::write_PRA(u8 val) {
    pins.PRA_out = val;
}

void chip::write_PRB(u8 val) {
    pins.PRB_out = val;
    pins.PC = 1;
    PC_count = 1;
}

void chip::write_DDRA(u8 val) {
    regs.DDRA = val;
}

void chip::write_DDRB(u8 val) {
    regs.DDRB = val;
}


void chip::reset() {
    set_IRQ_pin(0);
    regs = {};
    regs.TODHR = 1;
    timerA = {};
    timerB = {};
    timerA.count = timerA.latch = timerB.count = timerB.latch = 0xffff;
    pins.PRA_out = pins.PRB_out = 0;
    pins.SP = 1;
    pins.PC = 1;
    PC_count = 0;
    old_FLAG = pins.FLAG;
    old_CNT = pins.CNT;
    tod_stopped = true;
    tod_latched = false;
    tod_divider = 0;
    tod_latch[0] = tod_latch[1] = tod_latch[2] = 0; tod_latch[3] = 1;
    serial_load_delay = serial_irq_delay = serial_edges = 0;
    new_irqflags = ack_irqflags = 0;
    ifr_delay = 0;
    ifr_clock = 0;
    rdi = 0;
    cycle_count = 0;
    irq_lower_pending = false;
    pin_released_this_clock = false;
    serial_clock_pipe = serial_activity_pipe = serial_shift = serial_input_bits = 0;
    serial_underflow = serial_buffered = false;
}

void chip::underflow_A() {
    timerA.count = timerA.latch;
    timerA.load_block = true;
    timerA.count_pipe &= 1;
    timerA.toggle ^= 1;
    timerA.out = 1;
    timerA.out_count = 1;
    serial_underflow = regs.CRA.SPMODE && serial_edges;
    set_irq_flag(0x01);
    if (timerA.oneshot_pipe) {
        regs.CRA.START = 0;
        timerA.count_pipe = 0;
    }
    if (regs.CRB.START && regs.CRB.INMODE > 1) {
        bool do_tick = regs.CRB.INMODE == 2 ? true : pins.CNT;
        if (do_tick) timerB.step_pending = true;
    }
}

void chip::underflow_B() {
    timerB.count = timerB.latch;
    timerB.load_block = true;
    timerB.count_pipe &= 1;
    timerB.toggle ^= 1;
    timerB.out = 1;
    timerB.out_count = 1;
    set_irq_flag(0x02);
    if (timerB.oneshot_pipe) {
        regs.CRB.START = 0;
        timerB.count_pipe = 0;
    }
}

void chip::set_irq_flag(u8 bits) {
    ifr_catchup(cycle_count);
    regs.ICR_DATA.u |= bits;
    new_irqflags |= bits;
    ack_irqflags &= ~bits;
}

void chip::ifr_run_cycle() {
    u32 delay = ifr_delay;
    const u64 rclk = ifr_clock;
    if (delay & IFR_ACK0) {
        regs.ICR_DATA.u &= ~ack_irqflags;
        ack_irqflags = 0;
    }
    if (new_irqflags & regs.ICR_MASK.u & IFR_SOURCES) {
        // A read one clock earlier must not swallow the assertion: the CPU samples the low level
        // first and then sees a fresh edge.
        if (rdi + 1 == rclk || pin_released_this_clock) {
            delay |= IFR_RAISE1 | IFR_D7SET1;
        } else {
            delay |= IFR_RAISE0 | IFR_D7SET0;
        }
    }
    if (delay & IFR_D7SET0) regs.ICR_DATA.IR = 1;
    if (delay & IFR_RAISE0) set_IRQ_pin(1);
    new_irqflags = 0;
    delay <<= 1;
    delay &= ~IFR_CLEAR;
    ifr_delay = delay;
    ifr_clock++;
}

void chip::ifr_catchup(u64 rclk) {
    while ((ifr_delay || new_irqflags || ack_irqflags) && ifr_clock < rclk)
        ifr_run_cycle();
    if (ifr_clock < rclk) ifr_clock = rclk;
}

void chip::ifr_current(u64 rclk) {
    if (ifr_clock == rclk) ifr_run_cycle();
}

void chip::set_IRQ_pin(u8 val) {
    u8 old = pins.IRQ;
    if (old != val && std::getenv("EMU_IRQ_TRACE"))
        std::fprintf(stderr, "[cia%llx] pin=%u cc=%llu\n",
            reinterpret_cast<unsigned long long>(this) & 0xff, val,
            static_cast<unsigned long long>(cycle_count));
    pins.IRQ = val;
    if (old != val && update_irq.func) update_irq.func(update_irq.ptr, update_irq.device_num, val);
}

void chip::cycle() {
    ++cycle_count;
    pin_released_this_clock = false;
    if (irq_lower_pending) {
        irq_lower_pending = false;
        set_IRQ_pin(0);
        pin_released_this_clock = true;
    }
    timerA.clock_load();
    timerB.clock_load();
    // update PC pin which pulses for 1 clock
    if (PC_count) --PC_count;
    else pins.PC = 0;

    // Update FLAG bit
    if (old_FLAG && !pins.FLAG) {
        set_irq_flag(0x10);
    }
    old_FLAG = pins.FLAG;

    bool cnt_happened = pins.CNT && !old_CNT;
    old_CNT = pins.CNT;
    if (cnt_happened && !regs.CRA.SPMODE) { // clock in a bit to SDR
        serial_shift = (serial_shift << 1) | pins.SP;
        if (++serial_input_bits == 8) {
            serial_input_bits = 0;
            regs.SDR = serial_shift;
            set_irq_flag(0x08);
        }
    }

    // A's underflow enters B's synchronizer on the following clock.
    const bool step_b = timerB.step_pending || (regs.CRB.INMODE == 1 && cnt_happened);
    timerB.step_pending = false;
    if (timerA.clock_timer(regs.CRA.START && !regs.CRA.INMODE,
                          regs.CRA.START && regs.CRA.INMODE && cnt_happened, regs.CRA.RUNMODE)) underflow_A();
    if (timerB.clock_timer(regs.CRB.START && regs.CRB.INMODE == 0,
                          regs.CRB.START && step_b, regs.CRB.RUNMODE)) underflow_B();
    clock_serial();

    if (timerA.out_count) --timerA.out_count;
    else timerA.out = 0;
    if (timerB.out_count) --timerB.out_count;
    else timerB.out = 0;

    ifr_catchup(cycle_count);
    ifr_current(cycle_count);
}

}
