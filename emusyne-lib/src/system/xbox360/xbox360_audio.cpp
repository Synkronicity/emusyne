#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_audio.h"

namespace XBOX360::AUDIO {

namespace {
constexpr u32 RUN = 1u << 24, STOPPED = 1u, WAITING = 1u << 2, DONE = 1u << 3, STATUS = 0x1du; // bits 0, 2, 3, 4
// Bytes a second at 48 kHz, 16-bit stereo, over machine cycles a second: 192,000 / 3.2e9 = 3 / 50,000.
constexpr u64 BYTES_NUM = 3, BYTES_DEN = 50000;
} // namespace

void core::reset() {
    for (engine &e : engines) e = engine{};
    setting = channel_status = 0;
    setting_written = channel_status_written = false;
}

bool core::irq() const {
    for (const engine &e : engines)
        if (e.control & STATUS & 0x1c & (e.control >> 24)) return true;
    return false;
}

bool core::held(const engine &e) { return e.unanswered >= HOLD_AFTER && (e.control & (DONE << 24)); }

void core::load(engine &e, const memory &m) {
    u32 word = 0;
    if (!m.read32 || !m.read32(m.context, e.list + e.index * 8 + 4, word) || !m.read32(m.context, e.list + e.index * 8, e.buffer)) {
        report_unmodelled("xbox360 audio", "a descriptor outside RAM: the engine plays nothing from it (by index)", e.index);
        e.remaining = e.length = 0;
        return;
    }
    if (!(word & 0x80000000u))
        report_unmodelled("xbox360 audio", "a descriptor without bit 31 (both drivers set it; its meaning is not known): played as one with it", word);
    e.remaining = e.length = word & 0xffff;
}

void core::play(engine &e, u64 now, const memory &m) {
    if (now <= e.at) return;
    const u64 elapsed = now - e.at;
    e.at = now;
    if (!(e.control & RUN) || e.waiting) return;
    if (held(e)) {
        // The time held is not played later: the engine falls behind the machine's clock.
        e.fraction = 0;
        return;
    }
    e.fraction += elapsed * BYTES_NUM;
    u64 bytes = e.fraction / BYTES_DEN;
    e.fraction %= BYTES_DEN;
    const u32 which = static_cast<u32>(&e - engines);
    while (bytes) {
        const u64 take = bytes < e.remaining ? bytes : e.remaining;
        // The frames played: each 32-bit word of the buffer once its last byte is.
        if (m.frame && m.read32) {
            const u32 from = e.length - e.remaining, to = from + static_cast<u32>(take);
            for (u32 end = (from / 4 + 1) * 4; end <= to; end += 4) {
                u32 v = 0;
                if (m.read32(m.context, e.buffer + end - 4, v)) m.frame(m.context, which, v);
            }
        }
        e.remaining -= static_cast<u32>(take);
        bytes -= take;
        if (e.remaining) break;
        // A descriptor finished: the next, unless this was the last valid one.
        if (e.control & DONE) ++e.unanswered;
        e.control |= DONE;
        if (e.index == e.last_valid) {
            e.control |= WAITING;
            e.waiting = true;
            ++e.dry;
            break;
        }
        e.index = (e.index + 1) & 31;
        load(e, m);
        if (held(e)) {
            ++e.holds;
            report_unmodelled("xbox360 audio",
                              "an engine held: its \"descriptor finished\" interrupt unanswered through 16 descriptors (a host stall; "
                              "the hardware plays on), by engine",
                              which);
            e.fraction = 0;
            break;
        }
        if (!e.remaining && bytes) {
            // An empty descriptor finishes at once.
            continue;
        }
    }
}

void core::advance(u64 now, const memory &m) {
    for (engine &e : engines) play(e, now, m);
}

bool core::read(u32 offset, u32 &value, u64 now, const memory &m, char *why, size_t why_size) {
    advance(now, m);
    if (offset == 0xc || offset == 0x1c) {
        const bool written = offset == 0xc ? setting_written : channel_status_written;
        value = offset == 0xc ? setting : channel_status;
        if (!written)
            report_unmodelled("xbox360 audio controller", offset == 0xc ? "+0xC read before written (read-modify-written): power-on value unknown, 0"
                                                                       : "+0x1C read before written: power-on value unknown, 0");
        return true;
    }
    if (offset >= 0x20) {
        std::snprintf(why, why_size, "PCI audio controller BAR0 +0x%x: no register is known there", offset);
        return false;
    }
    engine &e = engines[offset >> 4];
    switch (offset & 0xc) {
        case 0x0:
            if (!e.list_written) {
                std::snprintf(why, why_size, "PCI audio controller BAR0 +0x%x: the descriptor ring's address read before it is written, and its reset value has no source", offset);
                return false;
            }
            value = e.list;
            return true;
        case 0x4:
            value = e.index | (e.last_valid << 8) | (e.remaining << 16);
            return true;
        case 0x8:
            if (!e.control_written)
                report_unmodelled("xbox360 audio controller", "control read before written (read-modify-written): power-on value unknown, 0");
            value = e.control;
            return true;
    }
    return false;
}

bool core::write(u32 offset, u32 value, u64 now, const memory &m, char *why, size_t why_size) {
    advance(now, m);
    if (offset == 0xc) {
        setting = value;
        setting_written = true;
        report_unmodelled("xbox360 audio controller", "+0xC (a setting both engines share) written: kept, its fields not modelled", value);
        return true;
    }
    if (offset == 0x1c) {
        channel_status = value;
        channel_status_written = true;
        report_unmodelled("xbox360 audio controller", "+0x1C (the digital output's channel status, inferred) written: kept", value);
        return true;
    }
    if (offset >= 0x20) {
        std::snprintf(why, why_size, "PCI audio controller BAR0 +0x%x: no register is known there (writing %08x)", offset, value);
        return false;
    }
    engine &e = engines[offset >> 4];
    switch (offset & 0xc) {
        case 0x0:
            e.list = value;
            e.list_written = true;
            return true;
        case 0x4: {
            // The last valid descriptor; an engine waiting at the old one moves on.
            e.last_valid = (value >> 8) & 31;
            if (e.waiting && e.last_valid != e.index) {
                e.waiting = false;
                e.control &= ~WAITING;
                e.index = (e.index + 1) & 31;
                load(e, m);
            }
            return true;
        }
        case 0x8: {
            const bool was = e.control & RUN;
            if (value & DONE) e.unanswered = 0;
            const u32 status = e.control & STATUS & ~(value & STATUS);
            e.control = (value & ~STATUS) | status;
            e.control_written = true;
            if (!was && (e.control & RUN)) {
                // Set running: from descriptor 0.
                e.index = 0;
                e.waiting = false;
                e.unanswered = 0;
                e.fraction = 0;
                e.at = now;
                e.control &= ~(STOPPED | WAITING);
                load(e, m);
                report_unmodelled("xbox360 audio", "an engine started: it plays its descriptors at 48 kHz 16-bit stereo, the samples not heard (by engine)", offset >> 4);
            } else if (was && !(e.control & RUN)) {
                e.control |= STOPPED;
                e.waiting = false;
            }
            if (value & 0xe2ffffe2u)
                report_unmodelled("xbox360 audio controller", "control bits with no known meaning written: kept", value & 0xe2ffffe2u);
            return true;
        }
    }
    return false;
}

} // namespace XBOX360::AUDIO
