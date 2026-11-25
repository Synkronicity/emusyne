#pragma once
#include "helpers/int.h"
#include "voice/voice_methods.h"
#include <array>

namespace XBOX::APU::FE {
// FECTL bits 18:16 read as ones on a console, whatever is written to them.
inline constexpr u32 control_ones = 0x70000;
struct core {
    u32 control{control_ones}, notify_address{}, decoded_method{}, decoded_parameter{};
    // Front-end interrupt sources, MCPX interrupt status bits: the trap/halt latch, the frame-end
    // notify and the voice-end notify.
    static constexpr u32 trap_interrupt = 0x10, frame_end_interrupt = 0x20, voice_end_interrupt = 0x40;
    // Per-voice notification blocks: sixteen bytes per notifier after two
    // reserved blocks; the final byte of each block is the completion status.
    static constexpr u32 notifier_base = 2, notifier_count = 4, notifier_ssla_done = 0, notifier_sslb_done = 1;
    u32 pending_events{};
    // SE2FE_IDLE_VOICE: the voice engine's walk for idle voices stops at each one of its lists
    // in turn, the voice as the decoded command, a trap, and the list's CURRENT/NEXT naming it and
    // the one after, and goes on from NEXT, as the driver left it, once the driver sets the front
    // end running again. A frame starts a walk from the lists' tops when the last one is done.
    bool idle_walk{};
    u8 idle_list{};
    std::bitset<256> idle_seen{};
    // Front-end control handshake methods 0x104/0x10c.
    std::array<u32, 2> front_end_control{};
    u32 input_sge{};
    // SET_CURRENT_SSL: the page of the VP SSL table (VPSSLADDR) that the next segment offset/length
    // pairs (0x600 + 8n, 0x604 + 8n) fill, eight bytes a page.
    u32 ssl_base{};
    // SET_CURRENT_HRTF_ENTRY: the entry of the VP HRTF target table (VPHTADDR) that the next
    // SET_HRIR words fill. An entry is the sixteen words of methods 0x400-0x43c in order: left and
    // right taps 2n and 2n+1 in each of the first fifteen, tap 30 and the interaural delay in the last.
    u32 hrtf_entry{};
    VOICE::core voices;
    // Retail GP FIFO setup writes (buffer_bytes >> 12)-1 to APU1148.
    bool setup_1148_written{};
    u32 output_sge{};
    // The BIOS explicitly builds the DSP's RAM table after these commands.
    std::array<u32, 2> output_pages{};
    u8 output_pages_written{};
    struct output_buffer { u32 base{}, length{}; };
    std::array<output_buffer, 4> output_buffers{};
    std::array<u8, 32> headroom{};
    u8 hrtf_headroom{};
    std::array<u8, 4> hrtf_submixes{};
    std::array<u32, 5> boot_methods{};
    u8 boot_methods_written{};
    static constexpr u32 capacity = 32;
    // DirectSound: the driver waits until 4Ch is free.
    static constexpr u32 ring = 8192;
    bool roomy{};
    struct command { u32 method{}, parameter{}; };
    std::array<command, ring> commands{};
    u32 head{}, tail{}, count{};
    u32 drain_limit{~0u};
    void reset() { *this = core{}; }
    u32 free_bytes() const {
        const u32 n = __atomic_load_n(&count, __ATOMIC_RELAXED);
        return (roomy ? (n ? capacity - 1 : capacity) : capacity - n) * 4;
    }
    bool write_control(u32 value);
    bool notify(u32 handle, u32 notifier, u32 status, void *context, bool (*write_word)(void *, u64, u32));
    bool enqueue(u32 method, u32 parameter);
    bool drain(bool bus_master, u32 sge_table, void *context, bool (*write_word)(void *, u64, u32),
               u32 voice_table = 0, bool (*read_word)(void *, u64, u32 &) = nullptr, u32 ssl_table = 0,
               u32 hrtf_table = 0);
};
}
