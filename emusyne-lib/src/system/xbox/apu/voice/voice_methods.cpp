#include "voice_methods.h"
#ifdef EMUSYNE_AUDIO_CAPTURE
#include "helpers/audio_ring.h"
#endif

namespace XBOX::APU::VOICE {
namespace {
struct field { u32 offset, mask; };
field destination(u32 method) {
    if ((method >= 0x300 && method <= 0x318) || (method >= 0x360 && method <= 0x36c) ||
       method == 0x374 || method == 0x378) return {method - 0x300, 0xffffffff};
    switch (method) {
        // The LFO words, delays 50h, depths 70h, as Xbox DirectSound's SetLFO writes them.
        case 0x350: return {0x50, 0xffffffff};
        case 0x370: return {0x70, 0xffffffff};
        case 0x31c: return {0x1c, 0xffff};
        case 0x37c: return {0x7c, 0xffff0000};
        case 0x3a0: return {0x20, 0xffffff};
        case 0x3a4: return {0x24, 0xffffff};
        case 0x3d8: return {0x58, 0xffffff};
        case 0x3dc: return {0x5c, 0xffffff};
        // A stream voice's SSL A and B (segment count 7:0, SSL table page 23:8) share the words a
        // buffer voice's base and end offsets use.
        case 0x320: return {0x20, 0xffffff};
        case 0x35c: return {0x5c, 0xffffff};
        default: return {0, 0};
    }
}
}

bool core::accepts(u32 method, u32 value) {
    if (method & 3) return false;
    if (method == 0x120) return !(value & ~0x3ffffu) && ((value & 0xffff) < count || (value & 0xffff) == 0xffff);
    if (method == 0x140) return !(value & ~0x400ffu);
    if (method == 0x124) return !(value & 0x00ff0000u) && (value & 0xffff) < count && (value >> 28) < 4 && ((value >> 24) & 15) < 4;
    if (method == 0x128) return !(value & 0xffff0000u) && (value & 0xffff) < count;
    if (method == 0x12c) return !(value & 0xffff0000u) && (value & 0xffff) < count;
    if (method == 0x2f8) return value < count;
    if (method == 0x2fc) return value <= 1;
    return destination(method).mask != 0;
}

bool core::command(u32 method, u32 value, u32 table, void *context,
                   bool (*read)(void *, u64, u32 &), bool (*write)(void *, u64, u32)) {
    if (!accepts(method, value)) return false;
    if (method == 0x120) {
        antecedent = value;
        return true;
    }
    if (method == 0x124) return start(value, table, context, read, write);
#ifdef EMUSYNE_AUDIO_CAPTURE
    if (method == 0x128) audio_watch::voice_offs.fetch_add(1, std::memory_order_relaxed);
    if (method == 0x12c) audio_watch::voice_releases.fetch_add(1, std::memory_order_relaxed);
    if (method == 0x140 && (value & 0x40000)) audio_watch::voice_pauses.fetch_add(1, std::memory_order_relaxed);
#endif
    if (method == 0x128) {
        // VOICE_OFF clears the active bit only; the record stays linked until
        // the engine retires it.
        const u32 handle = value & 0xffff;
        const u64 address = static_cast<u64>(table) + static_cast<u64>(handle) * record_size + 0x54;
        if (!table || (table & 3) || address > 0xfffffffcu || !read || !write) return false;
        u32 state = 0;
        if (!read(context, address, state)) return false;
        if (!write(context, address, state & ~(1u << 21))) return false;
        ++writes;
        return true;
    }
    if (method == 0x12c) {
        // VOICE_RELEASE moves both generators to RELEASE and loads their
        // release counts from the target release rates.
        const u32 handle = value & 0xffff;
        const u64 address = static_cast<u64>(table) + static_cast<u64>(handle) * record_size;
        if (!table || (table & 3) || address + record_size > 0x100000000ull || !read || !write) return false;
        u32 state = 0, count = 0, ea_rate = 0, ef_rate = 0;
        if (!read(context, address + 0x54, state) || !read(context, address + 0x34, count) ||
           !read(context, address + 0x6c, ea_rate) || !read(context, address + 0x18, ef_rate)) return false;
        state = (state & 0x00ffffffu) | (6u << 28) | (6u << 24);
        count = (((ea_rate & 0xfffu) * 16) & 0xffffu) | ((((ef_rate & 0xfffu) * 16) & 0xffffu) << 16);
        if (!write(context, address + 0x54, state) || !write(context, address + 0x34, count)) return false;
        writes += 2;
        return true;
    }
    if (method == 0x2f8) {
        selected = static_cast<u16>(value);
        return true;
    }
    if (method == 0x2fc) {
        locked.set(selected, value != 0);
        return true;
    }
    const auto target = method == 0x140 ? field{0x54, 0x40000} : destination(method);
    const u64 address = static_cast<u64>(table) + static_cast<u64>(method == 0x140 ? value & 255 : selected) * record_size + target.offset;
    if (!table || (table & 3) || address > 0xfffffffcu || !write) return false;
    u32 old = 0;
    if (target.mask != 0xffffffff && (!read || !read(context, address, old))) return false;
    if (!write(context, address, (old & ~target.mask) | (value & target.mask))) return false;
    ++writes;
    return true;
}
}
