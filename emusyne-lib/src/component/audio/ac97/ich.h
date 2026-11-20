#pragma once
#include "codec.h"
#include <array>

namespace AC97::ICH {
// Intel-style bus-master register semantics, also used by MCPX. AC'97 itself
// standardizes the link/codec, not this host register map.
namespace status {
inline constexpr u16 halted = 1, last_current = 2, last_complete = 4, buffer_complete = 8, fifo_error = 16;
inline constexpr u16 events = last_complete | buffer_complete | fifo_error;
}

struct stream {
    u32 descriptor_base{};
    u16 remaining{}, status{status::halted};
    u8 current{}, last{}, prefetched{}, control{};
    struct descriptor { u32 address{}, flags{}; u8 index{}; bool valid{}; };
    descriptor ahead;
    u32 buffer_address{}, buffer_flags{};
    bool loaded{}, finished{};
    bool underrun_latched{};
    std::array<i16, 2> last_sample{};
    u8 channel_phase{};
    u64 transferred_words{};
    using reader = bool (*)(void *, u64, u8 *, u32);
    using output = void (*)(void *, const i16 *, u32);
    void reset() { *this = stream{}; }
    bool prepare(void *context, reader read);
    bool consume(u32 words, void *context, reader read, output send, bool cycle_last = false);
    u32 words_to_boundary() const { return loaded ? remaining : 0; }
private:
    bool fetch(u8 index, descriptor &entry, void *context, reader read);
    void complete(bool cycle_last = false);
public:
    bool irq() const;
    bool read(u8 offset, u8 width, u32 &value) const;
    bool write(u8 offset, u8 width, u32 value);
};
struct link {
    static constexpr u32 cold_reset_release = 2, warm_reset = 4, link_off = 8;
    static constexpr u32 codec_ready = 0x100, read_timeout = 0x8000;
    u32 control{}, sticky_status{};
    bool semaphore{};
    void reset(codec &device) { control = sticky_status = 0; semaphore = false; device.reset(); }
    bool ready() const { return (control & cold_reset_release) && !(control & link_off); }
    bool read(u8 offset, u8 width, u32 summaries, u32 &value);
    bool write(u8 offset, u8 width, u32 value, codec &device);
    bool read_codec(u8 offset, u8 width, u32 &value, const codec &device);
    bool write_codec(u8 offset, u8 width, u32 value, codec &device);
};
}
