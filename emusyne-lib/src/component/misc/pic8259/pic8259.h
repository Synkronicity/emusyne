#pragma once

#include "helpers/int.h"

namespace PIC8259 {

struct core {
    u8 irr{}, isr{}, imr{};
    u8 icw[4]{};
    u8 icw_step{}, ocw3_read_isr{};
    bool expect_icw4{};
    u8 vector_base{8};
    bool auto_eoi{};
    u8 level{};
    bool initialized{};
    u8 level_mask{}, priority_base{}; // chipset ELCR; highest-priority line
    bool rotate_auto_eoi{}, special_mask{}, poll{};
#if defined(PC_IRQ_CENSUS)
    u64 stat_edges[8]{}, stat_merged[8]{}, stat_acks[8]{};
#endif

    void reset() { *this = core{}; }
    [[nodiscard]] u8 level_inputs() const { return (icw[0] & 8) ? 0xff : level_mask; }
    void sample_levels() {
        const u8 mask = level_inputs();
        irr = (irr & ~mask) | (level & mask);
    }

    void set_level_mask(u8 mask) { level_mask = mask; sample_levels(); }
    void raise(u8 line, bool asserted) {
        const u8 bit = 1 << (line & 7);
#if defined(PC_IRQ_CENSUS)
        if (asserted && !(level & bit) && !(level_inputs() & bit)) {
            stat_edges[line & 7]++;
            if (irr & bit) stat_merged[line & 7]++;
        }
#endif
        if (asserted && !(level & bit)) irr |= bit;
        if (asserted) level |= bit;
        else level &= ~bit;
        sample_levels();
    }

    [[nodiscard]] u8 first(u8 bits) const {
        for (u8 rank = 0; rank < 8; ++rank) {
            const u8 line = (priority_base + rank) & 7;
            if (bits & (1 << line)) return line;
        }
        return 0xff;
    }

    [[nodiscard]] u8 service_blockers() const { return isr & (special_mask ? ~imr : 0xff); }
    [[nodiscard]] u8 pending() const {
        if (!initialized) return 0;
        const u8 requests = irr & ~imr, active = service_blockers();
        u8 eligible = 0;
        for (u8 rank = 0; rank < 8; ++rank) {
            const u8 bit = 1 << ((priority_base + rank) & 7);
            if (active & bit) break;
            eligible |= requests & bit;
        }
        return eligible;
    }

    [[nodiscard]] u8 highest() const { return first(pending()); }
    u8 ack() {
        const u8 line = highest();
        if (line == 0xff) return vector_base + 7; // spurious: no ISR bit
        irr &= ~(1 << line);
#if defined(PC_IRQ_CENSUS)
        stat_acks[line]++;
#endif
        if (!auto_eoi) isr |= 1 << line;
        else if (rotate_auto_eoi) priority_base = (line + 1) & 7;
        // After INTA's freeze ends a level request can assert again. ISR still
        // prevents reentry until EOI; an edge needs a new low-to-high transition.
        sample_levels();
        return vector_base + line;
    }

    void write(u8 port, u8 val) {
        if (!port) {
            if (val & 0x10) {
                const u8 pins = level, elcr = level_mask;
                reset();
                level = pins; level_mask = elcr;
                icw[0] = val;
                icw_step = 1;
                expect_icw4 = val & 1;
            } else if (val & 8) {
                if (val & 2) ocw3_read_isr = val & 1;
                if (val & 0x40) special_mask = val & 0x20;
                poll = val & 4;
            } else {
                const u8 command = val >> 5;
                if (command == 0 || command == 4) rotate_auto_eoi = command == 4;
                else if (command == 6) priority_base = (val + 1) & 7;
                else if (command & 1) {
                    const u8 line = (command & 2) ? val & 7 : first(service_blockers());
                    if (line != 0xff) {
                        isr &= ~(1 << line);
                        if (command & 4) priority_base = (line + 1) & 7;
                    }
                }
            }
        } else if (icw_step) {
            icw[icw_step] = val;
            if (icw_step == 1) {
                vector_base = val & 0xf8;
                icw_step = (icw[0] & 2) ? (expect_icw4 ? 3 : 0) : 2;
            } else if (icw_step == 2) icw_step = expect_icw4 ? 3 : 0;
            else { auto_eoi = val & 2; icw_step = 0; }
            initialized = !icw_step;
        } else imr = val;
        if (initialized) sample_levels();
    }

    u8 read(u8 port) {
        if (poll) {
            poll = false;
            const u8 line = highest();
            if (line == 0xff) return 0;
            ack();
            return 0x80 | line;
        }
        return port ? imr : ocw3_read_isr ? isr : irr;
    }
};

} // namespace PIC8259
