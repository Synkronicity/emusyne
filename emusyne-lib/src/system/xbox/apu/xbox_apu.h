#pragma once
#include "helpers/int.h"
#include "component/cpu/dsp56300/dsp56300.h"
#include "front_end.h"
#include <array>

namespace XBOX::APU {
namespace reg {
inline constexpr u32 interrupt_status = 0x1000, interrupt_enable = 0x1004;
inline constexpr u32 global_interrupt = 1, front_end_events = 0x70;
// The retail driver enables this observed mask.
inline constexpr u32 supported_events = 0xaff;
inline constexpr u32 fe_control = 0x1100, trap_force0 = 0x1500, trap_force1 = 0x1504;
// BIOS bit0 enable/disable RMW.
inline constexpr u32 boot_control_1510 = 0x1510;
inline constexpr u32 se_control = 0x2000, sample_count = 0x200c;
inline constexpr u32 voice_list_base = 0x2054, voice_list_end = 0x2078;
inline constexpr u32 gp_reset = 0x3fffc, ep_reset = 0x5fffc;
inline constexpr u32 fe_method_mode = 0xe0, fe_halted = 0x80, fe_trapped = 0xe0;
inline constexpr u32 se_counter_mode = 0x18;
}

struct core {
    FE::core front_end;
    u32 sample_counter{};
    u64 sample_ticks{}, sample_remainder{};
    // APU frames since the EP's release: its 256-sample blocks start every eighth, the first in the
    // release frame.
    u32 ep_frames{};
    u32 se_control{}, interrupt_status{}, interrupt_enable{}, control_1510{}, trap_force1{};
    // Front-end memory window: FEMEMADDR selects a guest physical address and
    // a FEMEMDATA write commits the value there.
    u32 femem_address{}, femem_data{};
    bool femem_write_pending{};
    u64 fe_deadline{};
    DSP56300::core gp{DSP56300::kind::general}, ep{DSP56300::kind::encoder};
#if XBOX_BOOT_DIAG
    struct voice_statistics {
        u64 frames{}, nonzero_frames{}, nonzero_words{};
        u32 peak{};
    } voice_stats;
#endif
    std::array<u32, 0x400> &mix() { return gp.mix[__atomic_load_n(&gp.mixbuf_bank, __ATOMIC_ACQUIRE) & 1u]; }
    const std::array<u32, 0x400> &mix() const { return gp.mix[__atomic_load_n(&gp.mixbuf_bank, __ATOMIC_ACQUIRE) & 1u]; }
    // The voice processor's last frame, the 32 bins clamped to 24 bits, until the next frame's
    // start puts it in the GP's MIXBUF: the GP mixes the frame the voices rendered the frame
    // before.
    std::array<u32, 0x400> voice_output{};
    u32 voice_output_valid_mask{};
    bool voice_output_ready{};
    // A frame started while the driver held the voices (the front end halted, to edit the lists): they render
    // when it lets them go, still in time for the next frame's start when the hold was the usual few
    // microseconds.
    bool voice_render_owed{};
    std::array<u32, 22> setup_values{};
    std::array<u32, 5> voice_tables{}; // voice, SGE, SSL, HRTF target/current
    u32 setup_written{};
    bool boot_control_read{};
    void reset() {
#if XBOX_BOOT_DIAG
        voice_stats = {};
#endif
        sample_counter = 0;
        sample_ticks = sample_remainder = 0;
        ep_frames = 0;
        front_end.reset();
        gp.reset();
        ep.reset();
        voice_output = {};
        voice_output_valid_mask = 0;
        voice_output_ready = false;
        voice_render_owed = false;
        voice_tables = {};
        setup_values = {};
        setup_written = 0;
        boot_control_read = false;
        se_control = interrupt_status = interrupt_enable = control_1510 = trap_force1 = 0;
        femem_address = femem_data = 0;
        femem_write_pending = false;
        fe_deadline = 0;
    }

    bool irq() const { return (interrupt_enable & reg::global_interrupt) && (__atomic_load_n(&interrupt_status, __ATOMIC_ACQUIRE) & interrupt_enable & reg::supported_events); }
    bool read(u32 offset, u8 width, u32 &value);
    bool write(u32 offset, u8 width, u32 value);
};
}
