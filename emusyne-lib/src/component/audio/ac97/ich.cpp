#include "ich.h"

namespace AC97::ICH {
namespace {
bool access(u8 offset, u8 width) {
    return (width == 1 || width == 2 || width == 4) && !(offset & (width - 1));
}

u32 byte_mask(u8 width) { return width == 4 ? 0xffffffffu : (1u << (8 * width)) - 1; }
}

bool stream::irq() const {
    return ((status & status::last_complete) && (control & 4)) ||
           ((status & status::buffer_complete) && (control & 16)) ||
           ((status & status::fifo_error) && (control & 8));
}

bool stream::read(u8 offset, u8 width, u32 &value) const {
    if (!access(offset, width) || offset + width > 12) return false;
    u32 word;
    switch (offset & ~3u) {
        case 0: word = descriptor_base; break;
        case 4: word = current | (static_cast<u32>(last) << 8) | (static_cast<u32>(status) << 16); break;
        case 8: word = remaining | (static_cast<u32>(prefetched) << 16) | (static_cast<u32>(control) << 24); break;
        default: return false;
    }
    value = (word >> ((offset & 3) * 8)) & byte_mask(width); return true;
}

bool stream::write(u8 offset, u8 width, u32 value) {
    if (!access(offset, width) || offset + width > 12) return false;
    const bool touches_control = offset <= 11 && offset + width > 11;
    const u8 next_control = touches_control ? static_cast<u8>(value >> ((11 - offset) * 8)) : control;
    if (touches_control && (next_control & 0xe0)) return false;
    if (touches_control && (next_control & 2)) {
        // RR preserves interrupt enable settings in this write, self-clears,
        // and resets only this stream. It is not an AC-link/codec reset.
        reset(); control = next_control & 0x1c; return true;
    }
    for (u8 n = 0; n < width; ++n) {
        const u8 at = offset + n, byte = value >> (8 * n);
        if (at < 4) descriptor_base = (descriptor_base & ~(0xffu << (8 * at))) | (static_cast<u32>(byte) << (8 * at));
        else if (at == 5) last = byte & 31;
        else if (at == 6) status &= ~(byte & status::events);
        else if (at == 11) control = next_control & 0x1d;
        // Index, remaining count, status high byte: read-only.
    }
    descriptor_base &= ~7u;
    const bool writes_last = offset <= 5 && offset + width > 5;
    if (writes_last && finished && last != current) {
        current = (current + 1) & 31; finished = false; loaded = false; ahead.valid = false; underrun_latched = false;
    }
    if (control & 1) {
        if (!finished) status &= ~status::halted;
    } else status |= status::halted;
    if (writes_last) {
        if (current == last) status |= status::last_current;
        else status &= ~status::last_current;
    }
    return true;
}

bool link::read(u8 offset, u8 width, u32 summaries, u32 &value) {
    if (!access(offset, width)) return false;
    u32 word;
    if (offset >= 0x2c && offset + width <= 0x30) word = control;
    else if (offset >= 0x30 && offset + width <= 0x34)
        word = sticky_status | summaries | (ready() ? codec_ready : 0);
    else if (offset == 0x34 && width == 1) { value = semaphore; semaphore = true; return true; }
    else return false;
    value = (word >> ((offset & 3) * 8)) & byte_mask(width); return true;
}

bool link::write(u8 offset, u8 width, u32 value, codec &device) {
    if (!access(offset, width)) return false;
    const u32 mask = byte_mask(width) << ((offset & 3) * 8), bits = (value << ((offset & 3) * 8)) & mask;
    if (offset >= 0x2c && offset + width <= 0x30) {
        const u32 next = (control & ~mask) | bits;
        if (next & ~15u) return false;
        if (!(next & cold_reset_release)) device.reset();
        control = next & ~warm_reset;
        if (!(control & cold_reset_release)) semaphore = false;
        return true;
    }
    if (offset >= 0x30 && offset + width <= 0x34) {
        // Codec timeout is W1C; AD3/MD3 are software-owned semaphores.
        sticky_status = (sticky_status & ~(bits & read_timeout));
        sticky_status = (sticky_status & ~(mask & 0x30000)) | (bits & 0x30000);
        return true;
    }
    return false;
}

bool link::read_codec(u8 offset, u8 width, u32 &value, const codec &device) {
    if (width != 2 || (offset & 1) || offset >= 0x80) return false;
    u16 response = 0xffff;
    if (!ready() || !device.read(offset, response)) { sticky_status |= read_timeout; response = 0xffff; }
    semaphore = false; value = response; return true;
}

bool link::write_codec(u8 offset, u8 width, u32 value, codec &device) {
    if (width != 2 || (offset & 1) || offset >= 0x80) return false;
    if (ready() && !device.write(offset, static_cast<u16>(value))) return false;
    semaphore = false; return true;
}
}
