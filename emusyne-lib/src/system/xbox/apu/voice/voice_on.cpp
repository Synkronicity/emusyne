#include "voice_methods.h"

namespace XBOX::APU::VOICE {
bool core::start(u32 value, u32 table, void *context,
                 bool (*read)(void *, u64, u32 &), bool (*write)(void *, u64, u32)) {
    const u32 handle = value & 0xffff, list_index = antecedent >> 16, previous = antecedent & 0xffff;
    if (!accepts(0x124, value) || !table || (table & 3) || !read || !write) return false;
    const u64 address = static_cast<u64>(table) + static_cast<u64>(handle) * record_size;
    if (address + record_size > 0x100000000ull) return false;
    std::array<u32, 32> record{};
    for (u32 n = 0; n < record.size(); ++n) if (!read(context, address + n * 4, record[n])) return false;
    if (record[0x54 / 4] & (1u << 21)) return false;
    u32 next, previous_link = 0;
    const u64 previous_address = static_cast<u64>(table) + static_cast<u64>(previous) * record_size + 0x7c;
    if (list_index) {
        if (list_index > lists.size()) return false;
        next = lists[list_index - 1].top;
    } else {
        if (previous >= count || previous == handle || previous_address > 0xfffffffcu ||
            !read(context, previous_address, previous_link)) return false;
        next = previous_link & 0xffff;
    }
    if ((next >= count && next != 0xffff) || next == handle) return false;
    // Initial envelope counters use 12-bit units of sixteen 32-sample frames.
    // OFF retains its old counter; DELAY/HOLD load their times and RELEASE its rate's frames left;
    // ATTACK and DECAY count up from zero.
    u32 counters = record[0x34 / 4];
    for (u32 envelope = 0; envelope < 2; ++envelope) {
        const u32 state = (value >> (envelope ? 24 : 28)) & 15;
        if (!state) continue;
        const u32 config = record[(envelope ? 0x10 : 8) / 4 + (state == 3 ? 1 : 0)];
        const u32 release = record[(envelope ? 0x18 : 0x6c) / 4] & 0xfff;
        const u32 ticks = state == 1 || state == 3 ? ((config >> 12) & 0xfff) * 16 : state == 6 ? release * 16 : 0;
        const u32 shift = envelope * 16;
        counters = (counters & ~(0xffffu << shift)) | (ticks << shift);
    }
    const u32 link = (record[0x7c / 4] & 0xffff0000) | next;
    const u32 state = (record[0x54 / 4] & 0x00ffffff) | (value & 0xff000000) | (1u << 21);
    const u32 offset = record[0x58 / 4] & 0xff000000;
    // A stream voice starts at list A's first segment (CSSL = its page, CSI = 0).
    const u32 stream_cursor = (record[1] >> 24) & 1 ? (record[0x24 / 4] & 0xff000000) | (record[0x20 / 4] & 0x00ffff00)
                                              : record[0x24 / 4];
    for (const auto change : std::array<std::array<u32, 2>, 5>{{{0x7c, link}, {0x34, counters}, {0x58, offset}, {0x24, stream_cursor}, {0x54, state}}}) {
        if (!write(context, address + change[0], change[1])) return false;
        ++writes;
    }
    states[handle] = {};
    if (list_index) lists[list_index - 1].top = static_cast<u16>(handle);
    else {
        if (!write(context, previous_address, (previous_link & 0xffff0000) | handle)) return false;
        ++writes;
    }
    ++activations;
    return true;
}
}
