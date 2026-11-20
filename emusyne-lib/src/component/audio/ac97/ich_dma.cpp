#include "ich.h"
#include <algorithm>

namespace AC97::ICH {
bool stream::fetch(u8 index, descriptor &entry, void *context, reader read) {
    std::array<u8, 8> bytes{};
    if (!read || !read(context, static_cast<u64>(descriptor_base) + static_cast<u64>(index) * 8, bytes.data(), 8)) return false;
    const auto word = [&](u32 at) { return static_cast<u32>(bytes[at]) | (static_cast<u32>(bytes[at + 1]) << 8) | (static_cast<u32>(bytes[at + 2]) << 16) | (static_cast<u32>(bytes[at + 3]) << 24); };
    entry = {word(0) & ~1u, word(4), index, true}; return true;
}

void stream::complete(bool cycle_last) {
    if (buffer_flags & 0x80000000) status |= status::buffer_complete;
    loaded = false;
    if (current == last) {
        if (cycle_last) status |= status::last_current;
        else { finished = true; status |= status::halted | status::last_current | status::last_complete; }
    } else {
        current = (current + 1) & 31;
        if (current == last) status |= status::last_current;
        else status &= ~status::last_current;
    }
}

bool stream::prepare(void *context, reader read) {
    if (!(control & 1) || finished) return true;
    // Each zero-length descriptor advances CIV.
    for (u32 n = 0; n < 32; ++n) {
        if (!loaded) {
            descriptor entry;
            if (ahead.valid && ahead.index == current) { entry = ahead; ahead.valid = false; }
            else if (!fetch(current, entry, context, read)) return false;
            buffer_address = entry.address; buffer_flags = entry.flags;
            remaining = static_cast<u16>(entry.flags); loaded = true;
            prefetched = (current + 1) & 31;
            if (current == last) status |= status::last_current;
            else status &= ~status::last_current;
        }
        if (current != last && (!ahead.valid || ahead.index != prefetched))
            if (!fetch(prefetched, ahead, context, read)) return false;
        if (remaining) return true;
        complete(); if (finished) return true;
    }
    return false;
}

bool stream::consume(u32 words, void *context, reader read, output send, bool cycle_last) {
    if (!(control & 1)) return true;
    std::array<u8, 256> bytes{};
    std::array<i16, 128> samples{};
    while (words) {
        if (!prepare(context, read)) return false;
        const u32 count = std::min(words, finished ? 128u : std::min(128u, static_cast<u32>(remaining)));
        if (finished) {
            if (!underrun_latched) { status |= status::fifo_error; underrun_latched = true; }
            for (u32 n = 0; n < count; ++n) samples[n] = (buffer_flags & 0x40000000) ? 0 : last_sample[(channel_phase + n) & 1];
            channel_phase = (channel_phase + count) & 1;
        } else {
            if (static_cast<u64>(buffer_address) + count * 2 > 0x100000000ull || !read || !read(context, buffer_address, bytes.data(), count * 2)) return false;
            for (u32 n = 0; n < count; ++n) {
                samples[n] = static_cast<i16>(static_cast<u16>(bytes[n * 2]) | (static_cast<u16>(bytes[n * 2 + 1]) << 8));
                last_sample[channel_phase] = samples[n]; channel_phase ^= 1;
            }
            buffer_address += count * 2; remaining -= count; transferred_words += count;
        }
        if (send) send(context, samples.data(), count);
        words -= count;
        if (!finished && !remaining) {
            complete(cycle_last);
            if (!prepare(context, read)) return false;
        }
    }
    return true;
}
}
