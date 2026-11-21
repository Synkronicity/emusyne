#pragma once
#include "component/audio/ac97/ich.h"
#include "../xbox_boot_diag.h"
#include <array>

namespace XBOX::ACI {
struct core {
    AC97::wm9709 codec;
    AC97::ICH::link link;
    enum stream_id : u8 { pcm_in, pcm_out, mic_in, spdif_out };
    std::array<AC97::ICH::stream, 4> streams;
    struct output_state {
        u64 ticks{}, fraction{};
#if XBOX_BOOT_DIAG
        u64 words{}, nonzero_words{};
        u32 peak{};
#endif
        i16 left{};
        bool have_left{};
    };
    std::array<output_state, 4> outputs;
    // The S/PDIF output's channel status, 17Ch, IEC 60958 consumer bits 0-31: bit 1 non-audio,
    // 0 linear PCM, 1 data such as AC-3; bits 24-27 the sampling rate, 0010b 48 kHz. The kernel
    // writes 02000000h, PCM, and 02000002h with the dashboard's Dolby Digital on.
    u32 setup_17c{};
    bool setup_17c_written{};
    void reset() {
        link.reset(codec);
        for (auto &s : streams) s.reset();
        setup_17c = 0;
        setup_17c_written = false;
        outputs = {};
    }
    u32 interrupt_summary() const;
    bool irq(bool spdif_enabled) const;
    // codec at 000, bus master at 100. I/O BARs alias these.
    bool read(u32 offset, u8 width, u32 &value);
    bool write(u32 offset, u8 width, u32 value);
private:
    i32 stream_at(u32 offset) const;
};
}
