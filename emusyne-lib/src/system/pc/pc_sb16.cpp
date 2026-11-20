#include <algorithm>
#include <cstring>

#include "pc_bus.h"

namespace PC {

static constexpr u32 SB16_OUTPUT_RATE = 44100;

static u8 sb16_irq_line(const core::sb16_t &sb) {
    const u8 select = sb.mixer[0x80];
    if (select & 0x01) return 2;
    if (select & 0x02) return 5;
    if (select & 0x04) return 7;
    if (select & 0x08) return 10;
    return 0xFF;
}

static u8 sb16_dma8_line(const core::sb16_t &sb) {
    const u8 select = sb.mixer[0x81];
    if (select & 0x01) return 0;
    if (select & 0x02) return 1;
    if (select & 0x08) return 3;
    return 0xFF;
}

static u8 sb16_dma16_line(const core::sb16_t &sb) {
    const u8 select = sb.mixer[0x81];
    if (select & 0x20) return 5;
    if (select & 0x40) return 6;
    if (select & 0x80) return 7;
    return 0xFF;
}

static u8 sb16_dma_page(u8 channel) {
    static constexpr u8 pages[8] = {0x07, 0x03, 0x01, 0x02, 0x0F, 0x0B, 0x09, 0x0A};
    return pages[channel & 7];
}

static void sb16_clear_drq(core &pc) {
    for (u8 channel : {u8{0}, u8{1}, u8{3}}) pc.dma[0].set_drq(channel, false);
    for (u8 channel : {u8{1}, u8{2}, u8{3}}) pc.dma[1].set_drq(channel, false);
}

static u8 sb16_selected_dma(const core::sb16_t &sb, bool &aliased) {
    aliased = false;
    if (!sb.bits16) return sb16_dma8_line(sb);
    const u8 high = sb16_dma16_line(sb);
    if (high != 0xFF) return high;
    aliased = true;
    return sb16_dma8_line(sb);
}

static void sb16_update_drq(core &pc) {
    sb16_clear_drq(pc);
    if ((!pc.sb16.active && !pc.sb16.e2_pending) || pc.sb16.paused || pc.sb16.silence) return;
    bool aliased = false;
    const u8 channel = pc.sb16.e2_pending ? sb16_dma8_line(pc.sb16)
                                          : sb16_selected_dma(pc.sb16, aliased);
    if (channel == 0xFF) return;
    const u8 ctl = channel < 4 ? 0 : 1;
    pc.dma[ctl].set_drq(channel & 3, true);
}

static void sb16_pulse_irq(core &pc) {
    const u8 irq = sb16_irq_line(pc.sb16);
    if (irq == 0xFF) return;
    if (irq < 8) {
        pc.pic[0].raise(irq, true);
        pc.pic[0].raise(irq, false);
    } else {
        pc.pic[1].raise(irq - 8, true);
        pc.pic[1].raise(irq - 8, false);
    }
    pc.update_intr();
}

static void sb16_stop(core &pc) {
    pc.sb16.active = false;
    pc.sb16.paused = false;
    pc.sb16.silence = false;
    sb16_clear_drq(pc);
}

void core::sb16_mixer_reset() {
    const u8 irq_select = sb16.mixer[0x80] ? sb16.mixer[0x80] : 0x02;
    const u8 dma_select = sb16.mixer[0x81] ? sb16.mixer[0x81] : 0x22;
    std::fill(std::begin(sb16.mixer), std::end(sb16.mixer), 0);

    sb16.mixer[0x04] = 0xCC;
    sb16.mixer[0x22] = 0xCC;
    sb16.mixer[0x26] = 0xCC;
    sb16.mixer[0x30] = sb16.mixer[0x31] = 0xC0;
    sb16.mixer[0x32] = sb16.mixer[0x33] = 0xC0;
    sb16.mixer[0x34] = sb16.mixer[0x35] = 0xC0;
    sb16.mixer[0x36] = sb16.mixer[0x37] = 0x00;
    sb16.mixer[0x38] = sb16.mixer[0x39] = 0x00;
    sb16.mixer[0x3A] = 0x00;
    sb16.mixer[0x80] = irq_select;
    sb16.mixer[0x81] = dma_select;
}

void core::sb16_reset() {
#if PC_AUDIO_STATE_PROFILE
    audio_txn_note("DSP-RESET");
#endif
    if (sb16.reset_event_live) scheduler.delete_if_exist(sb16.reset_event_id);
    if (sb16.audio_event_live) scheduler.delete_if_exist(sb16.audio_event_id);
    const u64 io_reads = sb16.io_reads, io_writes = sb16.io_writes;
    const u64 dma_units = sb16.dma_units, blocks = sb16.blocks;
    sb16_clear_drq(*this);
    sb16 = {};
    sb16.io_reads = io_reads;
    sb16.io_writes = io_writes;
    sb16.dma_units = dma_units;
    sb16.blocks = blocks;
    sb16.speaker_enabled = true;
    sb16.sample_rate = 22050;
    sb16.block_size = sb16.block_remaining = 1;
    sb16.e2_value = 0xAA;
    // The Windows SB16 driver verifies these DSP-side ASP registers before starting the card.
    // They survive a DSP reset; register 5 is also used as a writable interface test.
    sb16.asp[5] = 0x01;
    sb16.asp[9] = 0xF8;
    sb16_mixer_reset();
    isapnp_reset();
    mpu401_reset();
}

void core::sb16_reply(u8 val) {
    const u8 next = static_cast<u8>((sb16.reply_write + 1) & 63);
    if (next == sb16.reply_read) return;
    sb16.reply[sb16.reply_write] = val;
    sb16.reply_write = next;
}

void core::sb16_irq(bool bits16) {
    bool &pending = bits16 ? sb16.irq16_pending : sb16.irq8_pending;
    if (pending) return;
#if PC_AUDIO_STATE_PROFILE
    profile_audio_irq();
#endif
    pending = true;
#if PC_AUDIO_STATE_PROFILE
    audio_txn_note(bits16 ? "IRQ16-RAISE" : "IRQ8-RAISE", sb16.blocks, sb16.block_remaining,
                   sb16.phase, sb16.dma_units);
#if PC_AUDIO_PER_SAMPLE
    if (audio_shadow && shadow_pred) {
        shadow_irqs_checked++;
        if (shadow_pred != io.sample_no + 1) {
            shadow_irq_mismatches++;
            if (shadow_irq_mismatches <= 200)
                fprintf(stderr,
                        "[PC-AUDIO-SHADOW] IRQ%d pred=%llu actual=%llu f=%llu rem=%u phase=%u "
                        "stereo=%d silence=%d rate=%u auto=%d\n",
                        bits16 ? 16 : 8, static_cast<unsigned long long>(shadow_pred),
                        static_cast<unsigned long long>(io.sample_no + 1),
                        static_cast<unsigned long long>(clock.master_frame),
                        sb16.block_remaining, sb16.phase, sb16.stereo, sb16.silence,
                        sb16.sample_rate, sb16.auto_init);
        }
    }
#endif
#endif
    if (!sb16.irq_asserted) {
        sb16.irq_asserted = true;
        sb16_pulse_irq(*this);
    }
}

void core::sb16_ack_irq(bool bits16) {
    bool &pending = bits16 ? sb16.irq16_pending : sb16.irq8_pending;
    if (!pending) return;
#if PC_AUDIO_STATE_PROFILE
    audio_txn_note(bits16 ? "IRQ16-ACK" : "IRQ8-ACK");
#endif
    pending = false;
    sb16.irq_asserted = false;
    if (sb16.irq8_pending || sb16.irq16_pending) {
        sb16.irq_asserted = true;
        sb16_pulse_irq(*this);
    }
}

static void sb16_clear_replies(core::sb16_t &sb) {
    sb.reply_read = sb.reply_write = 0;
}

static void sb16_begin(core &pc, bool bits16, bool input, bool auto_init, bool stereo,
                       bool signed_pcm, u32 length, core::sb16_t::codec_t codec) {
    sb16_clear_drq(pc);
    pc.sb16.bits16 = bits16;
    pc.sb16.input = input;
    pc.sb16.auto_init = auto_init;
    pc.sb16.exit_auto = false;
    pc.sb16.paused = false;
    pc.sb16.silence = false;
    pc.sb16.direct_dac = false;
    pc.sb16.stereo = stereo;
    pc.sb16.signed_pcm = signed_pcm;
    pc.sb16.fifo = (pc.sb16.command & 2) != 0;
    pc.sb16.codec = codec;
    pc.sb16.adpcm_bits = 0;
    pc.sb16.adpcm_finish_pending = false;
    pc.sb16.block_size = pc.sb16.block_remaining = std::max<u32>(1, length);
    pc.sb16.phase = SB16_OUTPUT_RATE - std::min<u32>(pc.sb16.sample_rate, SB16_OUTPUT_RATE);
    pc.sb16.active = true;
    pc.sb16.irq8_pending = pc.sb16.irq16_pending = pc.sb16.irq_asserted = false;
#if PC_AUDIO_STATE_PROFILE
    pc.audio_txn_note("DSP-BEGIN", pc.sb16.sample_rate,
                      static_cast<u64>(stereo) | (static_cast<u64>(bits16) << 1) |
                          (static_cast<u64>(auto_init) << 2) | (static_cast<u64>(input) << 3),
                      pc.sb16.block_size, static_cast<u64>(codec));
#endif
    sb16_update_drq(pc);
}

static void sb16_finish_unit(core &pc, bool dma = true) {
    if (dma) pc.sb16.dma_units++;
    if (pc.sb16.block_remaining) pc.sb16.block_remaining--;
    if (pc.sb16.block_remaining) return;

    pc.sb16.blocks++;
    pc.sb16_irq(pc.sb16.bits16);
    if (pc.sb16.auto_init && !pc.sb16.exit_auto) {
        pc.sb16.block_remaining = pc.sb16.block_size;
    } else if (pc.sb16.codec != core::sb16_t::codec_t::pcm && pc.sb16.adpcm_bits) {
        pc.sb16.adpcm_finish_pending = true;
        sb16_clear_drq(pc);
    } else {
        sb16_stop(pc);
    }
}

static bool sb16_dma_transfer_channel(core &pc, u8 channel, bool device_to_memory, u16 &value) {
    if (channel == 0xFF || channel == 4) return false;
    const u8 ctl = channel < 4 ? 0 : 1;
    const u8 local = channel & 3;
    auto &d = pc.dma[ctl];
    if (!d.ready(local, device_to_memory)) return false;

    const u32 page = static_cast<u32>(
        channel < 4 ? pc.io.dma_page[sb16_dma_page(channel)]
                    : (pc.io.dma_page[sb16_dma_page(channel)] & 0xFE)) << 16;
    const u32 offset = channel < 4 ? d.addr[local] : static_cast<u32>(d.addr[local]) << 1;
    const u32 addr = page | offset;
    if (device_to_memory) {
        pc.mem_write8(addr, static_cast<u8>(value));
        if (channel >= 5) pc.mem_write8(addr + 1, static_cast<u8>(value >> 8));
    } else {
        value = pc.mem_read8(addr);
        if (channel >= 5)
            value = static_cast<u16>(value | (pc.mem_read8(addr + 1) << 8));
    }
    d.advance(local);
    return true;
}

static bool sb16_dma_transfer(core &pc, bool device_to_memory, u16 &value) {
    bool aliased = false;
    const u8 channel = sb16_selected_dma(pc.sb16, aliased);
    if (channel == 0xFF) return false;
    if (!pc.sb16.bits16 || !aliased)
        return sb16_dma_transfer_channel(pc, channel, device_to_memory, value);

    u16 lo = static_cast<u8>(value);
    if (!sb16_dma_transfer_channel(pc, channel, device_to_memory, lo)) return false;
    u16 hi = static_cast<u8>(value >> 8);
    if (!sb16_dma_transfer_channel(pc, channel, device_to_memory, hi)) return false;
    if (!device_to_memory) value = static_cast<u16>(lo | (hi << 8));
    return true;
}

static bool sb16_pcm_unit(core &pc, i16 &sample) {
    u16 raw = pc.sb16.input ? (pc.sb16.signed_pcm ? 0x0000 : (pc.sb16.bits16 ? 0x8000 : 0x0080))
                            : 0;
    if (!sb16_dma_transfer(pc, pc.sb16.input, raw)) return false;
    if (pc.sb16.bits16) {
        sample = pc.sb16.signed_pcm ? static_cast<i16>(raw)
                                    : static_cast<i16>(raw ^ 0x8000);
    } else {
        const u8 byte = static_cast<u8>(raw);
        sample = pc.sb16.signed_pcm ? static_cast<i16>(static_cast<i8>(byte) << 8)
                                    : static_cast<i16>((static_cast<i32>(byte) - 128) << 8);
    }
    sb16_finish_unit(pc);
    return true;
}

static i16 sb16_decode_adpcm(core::sb16_t &sb, u8 code) {
    static constexpr i8 scale2[24] = {
        0, 1, 0, -1, 1, 3, -1, -3, 2, 6, -2, -6,
        4, 12, -4, -12, 8, 24, -8, -24, 6, 48, -16, -48,
    };
    static constexpr i8 adjust2[24] = {
        0, 4, 0, 4, -4, 4, -4, 4, -4, 4, -4, 4,
        -4, 4, -4, 4, -4, 4, -4, 4, -4, 0, -4, 0,
    };
    static constexpr i8 scale3[40] = {
        0, 1, 2, 3, 0, -1, -2, -3, 1, 3, 5, 7, -1, -3, -5, -7,
        2, 6, 10, 14, -2, -6, -10, -14, 4, 12, 20, 28, -4, -12, -20, -28,
        5, 15, 25, 35, -5, -15, -25, -35,
    };
    static constexpr i8 adjust3[40] = {
        0, 0, 0, 8, 0, 0, 0, 8, -8, 0, 0, 8, -8, 0, 0, 8,
        -8, 0, 0, 8, -8, 0, 0, 8, -8, 0, 0, 8, -8, 0, 0, 8,
        -8, 0, 0, 0, -8, 0, 0, 0,
    };
    static constexpr i8 scale4[64] = {
        0, 1, 2, 3, 4, 5, 6, 7, 0, -1, -2, -3, -4, -5, -6, -7,
        1, 3, 5, 7, 9, 11, 13, 15, -1, -3, -5, -7, -9, -11, -13, -15,
        2, 6, 10, 14, 18, 22, 26, 30, -2, -6, -10, -14, -18, -22, -26, -30,
        4, 12, 20, 28, 36, 44, 52, 60, -4, -12, -20, -28, -36, -44, -52, -60,
    };
    static constexpr i8 adjust4[64] = {
        0, 0, 0, 0, 0, 16, 16, 16, 0, 0, 0, 0, 0, 16, 16, 16,
        -16, 0, 0, 0, 0, 16, 16, 16, -16, 0, 0, 0, 0, 16, 16, 16,
        -16, 0, 0, 0, 0, 16, 16, 16, -16, 0, 0, 0, 0, 16, 16, 16,
        -16, 0, 0, 0, 0, 0, 0, 0, -16, 0, 0, 0, 0, 0, 0, 0,
    };

    const i8 *scale = scale4;
    const i8 *adjust = adjust4;
    i32 last = 63;
    if (sb.codec == core::sb16_t::codec_t::adpcm2) {
        scale = scale2;
        adjust = adjust2;
        last = 23;
    } else if (sb.codec == core::sb16_t::codec_t::adpcm3) {
        scale = scale3;
        adjust = adjust3;
        last = 39;
    }

    const i32 index = std::clamp<i32>(static_cast<i32>(code) + sb.adpcm_step, 0, last);
    sb.adpcm_step = static_cast<u8>(sb.adpcm_step + adjust[index]);
    sb.adpcm_reference = static_cast<u8>(std::clamp<i32>(
        static_cast<i32>(sb.adpcm_reference) + scale[index], 0, 255));
    return static_cast<i16>((static_cast<i32>(sb.adpcm_reference) - 128) << 8);
}

static bool sb16_adpcm_sample(core &pc, i16 &sample) {
    if (pc.sb16.adpcm_needs_reference) {
        u16 reference = 0;
        if (!sb16_dma_transfer(pc, false, reference)) return false;
        pc.sb16.adpcm_reference = static_cast<u8>(reference);
        pc.sb16.adpcm_step = 0;
        pc.sb16.adpcm_needs_reference = false;
        sb16_finish_unit(pc);
        if (!pc.sb16.active) {
            sample = static_cast<i16>((static_cast<i32>(pc.sb16.adpcm_reference) - 128) << 8);
            return true;
        }
    }

    const u8 needed = pc.sb16.codec == core::sb16_t::codec_t::adpcm4 ? 4 : 2;
    if (pc.sb16.adpcm_bits < needed) {
        u16 packed = 0;
        if (!sb16_dma_transfer(pc, false, packed)) return false;
        pc.sb16.adpcm_byte = static_cast<u8>(packed);
        pc.sb16.adpcm_bits = 8;
        sb16_finish_unit(pc);
    }

    u8 code = 0;
    if (pc.sb16.codec == core::sb16_t::codec_t::adpcm2) {
        pc.sb16.adpcm_bits -= 2;
        code = static_cast<u8>((pc.sb16.adpcm_byte >> pc.sb16.adpcm_bits) & 3);
    } else if (pc.sb16.codec == core::sb16_t::codec_t::adpcm3) {
        if (pc.sb16.adpcm_bits == 8) {
            code = static_cast<u8>((pc.sb16.adpcm_byte >> 5) & 7);
            pc.sb16.adpcm_bits = 5;
        } else if (pc.sb16.adpcm_bits == 5) {
            code = static_cast<u8>((pc.sb16.adpcm_byte >> 2) & 7);
            pc.sb16.adpcm_bits = 2;
        } else {
            code = static_cast<u8>((pc.sb16.adpcm_byte & 3) << 1);
            pc.sb16.adpcm_bits = 0;
        }
    } else {
        pc.sb16.adpcm_bits -= 4;
        code = static_cast<u8>((pc.sb16.adpcm_byte >> pc.sb16.adpcm_bits) & 15);
    }
    sample = sb16_decode_adpcm(pc.sb16, code);
    if (pc.sb16.adpcm_finish_pending && !pc.sb16.adpcm_bits) {
        pc.sb16.adpcm_finish_pending = false;
        sb16_stop(pc);
    }
    return true;
}

static u8 sb16_command_length(u8 command) {
    if ((command & 0xF0) == 0xB0 || (command & 0xF0) == 0xC0) return 3;
    switch (command) {
        case 0x04: case 0x08: case 0x0F:
        case 0x10: case 0x38: case 0x40:
        case 0xE0: case 0xE2: case 0xE4: case 0xF9:
            return 1;
        case 0x05: case 0x0E:
        case 0x14: case 0x15: case 0x16: case 0x17:
        case 0x24: case 0x41: case 0x42: case 0x48:
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x80:
            return 2;
        default:
            return 0;
    }
}

static void sb16_start_legacy(core &pc, bool input, bool auto_init,
                              core::sb16_t::codec_t codec = core::sb16_t::codec_t::pcm) {
    const bool stereo = codec == core::sb16_t::codec_t::pcm && (pc.sb16.mixer[0x0E] & 0x02);
    sb16_begin(pc, false, input, auto_init, stereo, false, pc.sb16.block_size, codec);
}

static void sb16_queue_e2(core &pc, u8 parameter) {
    static constexpr i16 changes[4][9] = {
        {1, -2, -4, 8, -16, 32, 64, -128, -106},
        {-1, 2, -4, 8, 16, -32, 64, -128, 165},
        {-1, 2, 4, -8, 16, -32, -64, 128, -151},
        {1, -2, 4, -8, -16, 32, -64, 128, 90},
    };
    i32 value = pc.sb16.e2_value;
    const u8 row = pc.sb16.e2_count & 3;
    for (u8 bit = 0; bit < 8; bit++)
        if (parameter & (1 << bit)) value += changes[row][bit];
    value += changes[row][8];
    pc.sb16.e2_value = static_cast<u8>(value);
    pc.sb16.e2_count++;
    pc.sb16.e2_pending_value = pc.sb16.e2_value;
    pc.sb16.e2_pending = true;
    sb16_update_drq(pc);
}

void core::sb16_execute() {
    const u8 cmd = sb16.command;
    auto word_arg = [&]() -> u16 {
        return static_cast<u16>(sb16.args[0] | (sb16.args[1] << 8));
    };

    if ((cmd & 0xF0) == 0xB0 || (cmd & 0xF0) == 0xC0) {
        const bool bits16 = (cmd & 0xF0) == 0xB0;
        const bool input = (cmd & 0x08) != 0;
        const u32 length = static_cast<u32>(sb16.args[1] | (sb16.args[2] << 8)) + 1;
        sb16_begin(*this, bits16, input, (cmd & 0x04) != 0,
                   (sb16.args[0] & 0x20) != 0, (sb16.args[0] & 0x10) != 0,
                   length, sb16_t::codec_t::pcm);
        return;
    }

    switch (cmd) {
        case 0x0E:
            sb16.asp[sb16.args[0]] = sb16.args[1];
            break;
        case 0x0F:
            sb16_clear_replies(sb16);
            sb16_reply(sb16.asp[sb16.args[0]]);
            break;
        case 0x10:
            sb16.sample_l = sb16.sample_r =
                (static_cast<i32>(sb16.args[0]) - 128) / 128.0f;
            sb16.direct_dac = true;
            break;
        case 0x14: case 0x15:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16_start_legacy(*this, false, false);
            break;
        case 0x16: case 0x17:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16.adpcm_needs_reference = cmd == 0x17;
            sb16_start_legacy(*this, false, false, sb16_t::codec_t::adpcm2);
            break;
        case 0x1C: case 0x90:
            sb16_start_legacy(*this, false, true);
            break;
        case 0x1F:
            sb16_start_legacy(*this, false, true, sb16_t::codec_t::adpcm2);
            break;
        case 0x20:
            sb16_clear_replies(sb16);
            sb16_reply(0x80);
            break;
        case 0x24:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16_start_legacy(*this, true, false);
            break;
        case 0x2C:
            sb16_start_legacy(*this, true, true);
            break;
        case 0x30: case 0x34:
            sb16.midi_uart = true;
            sb16.midi_irq = false;
            break;
        case 0x31: case 0x35:
            sb16.midi_uart = true;
            sb16.midi_irq = true;
            break;
        case 0x38:
            break;
        case 0x40: {
            const u32 byte_rate = 1'000'000u / std::max<u32>(1, 256u - sb16.args[0]);
            sb16.sample_rate = std::clamp<u32>(
                byte_rate / ((sb16.mixer[0x0E] & 0x02) ? 2u : 1u), 4000, 48000);
            break;
        }
        case 0x41: case 0x42:
            sb16.sample_rate = std::clamp<u32>(
                static_cast<u32>((sb16.args[0] << 8) | sb16.args[1]), 4000, 48000);
            break;
        case 0x48:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16.block_remaining = sb16.block_size;
            break;
        case 0x74: case 0x75:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16.adpcm_needs_reference = cmd == 0x75;
            sb16_start_legacy(*this, false, false, sb16_t::codec_t::adpcm4);
            break;
        case 0x76: case 0x77:
            sb16.block_size = static_cast<u32>(word_arg()) + 1;
            sb16.adpcm_needs_reference = cmd == 0x77;
            sb16_start_legacy(*this, false, false, sb16_t::codec_t::adpcm3);
            break;
        case 0x7D:
            sb16.adpcm_needs_reference = true;
            sb16_start_legacy(*this, false, true, sb16_t::codec_t::adpcm4);
            break;
        case 0x7F:
            sb16.adpcm_needs_reference = true;
            sb16_start_legacy(*this, false, true, sb16_t::codec_t::adpcm3);
            break;
        case 0x80:
            sb16_stop(*this);
            sb16.silence = true;
            sb16.active = true;
            sb16.bits16 = false;
            sb16.codec = sb16_t::codec_t::pcm;
            sb16.block_size = sb16.block_remaining = static_cast<u32>(word_arg()) + 1;
            sb16.phase = SB16_OUTPUT_RATE - std::min<u32>(sb16.sample_rate, SB16_OUTPUT_RATE);
            sb16.sample_l = sb16.sample_r = 0.0f;
            break;
        case 0x91:
            sb16_start_legacy(*this, false, false);
            break;
        case 0x98:
            sb16_start_legacy(*this, true, true);
            break;
        case 0x99:
            sb16_start_legacy(*this, true, false);
            break;
        case 0xD0:
            if (!sb16.bits16) { sb16.paused = true; sb16_update_drq(*this); }
            break;
        case 0xD1: case 0xD3:
            sb16.speaker_enabled = true; // DSP 4.xx speaker output is permanently enabled
            break;
        case 0xD4:
            if (!sb16.bits16) { sb16.paused = false; sb16_update_drq(*this); }
            break;
        case 0xD5:
            if (sb16.bits16) { sb16.paused = true; sb16_update_drq(*this); }
            break;
        case 0xD6:
            if (sb16.bits16) { sb16.paused = false; sb16_update_drq(*this); }
            break;
        case 0xD8:
            sb16_clear_replies(sb16);
            sb16_reply(0xFF);
            break;
        case 0xD9:
            if (sb16.bits16) sb16.exit_auto = true;
            break;
        case 0xDA:
            if (!sb16.bits16) sb16.exit_auto = true;
            break;
        case 0xE0:
            sb16_clear_replies(sb16);
            sb16_reply(static_cast<u8>(~sb16.args[0]));
            break;
        case 0xE1:
            sb16_clear_replies(sb16);
            sb16_reply(4);
            sb16_reply(5);
            break;
        case 0xE2:
            sb16_queue_e2(*this, sb16.args[0]);
            break;
        case 0xE3: {
            sb16_clear_replies(sb16);
            static constexpr char copyright[] = "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";
            for (u32 i = 0; i < sizeof(copyright) - 1; i++)
                sb16_reply(static_cast<u8>(copyright[i]));
            sb16_reply(0);
            break;
        }
        case 0xE4:
            sb16.test_register = sb16.args[0];
            break;
        case 0xE8:
            sb16_clear_replies(sb16);
            sb16_reply(sb16.test_register);
            break;
        case 0xF2:
            sb16_irq(false);
            break;
        case 0xF3:
            sb16_irq(true);
            break;
        case 0xF8:
            sb16_clear_replies(sb16);
            sb16_reply(0);
            break;
        case 0xF9:
            sb16_clear_replies(sb16);
            // Undocumented DSP identification table queried by the Windows 9x SB16 VxD.
            switch (sb16.args[0]) {
                case 0x0E: sb16_reply(0xFF); break;
                case 0x0F: sb16_reply(0x07); break;
                case 0x37: sb16_reply(0x38); break;
                default: sb16_reply(0x00); break;
            }
            break;
        default:
            break;
    }
}

void core::sb16_command(u8 val) {
    if (sb16.reset_asserted || sb16.reset_wait) return;
    if (sb16.args_have < sb16.args_need) {
        sb16.args[sb16.args_have++] = val;
        if (sb16.args_have == sb16.args_need) sb16_execute();
        return;
    }

    sb16.command = val;
    sb16.args_have = 0;
    sb16.args_need = sb16_command_length(val);
    if (!sb16.args_need) sb16_execute();
}

static u8 sb16_pack_volume(const core::sb16_t &sb, u8 left, u8 right) {
    return static_cast<u8>((sb.mixer[left] & 0xF0) | (sb.mixer[right] >> 4));
}

static void sb16_unpack_volume(core::sb16_t &sb, u8 value, u8 left, u8 right) {
    sb.mixer[left] = static_cast<u8>((value & 0xF0) | 0x08);
    sb.mixer[right] = static_cast<u8>((value << 4) | 0x08);
}

static u8 sb16_mixer_read(const core::sb16_t &sb) {
    switch (sb.mixer_index) {
        case 0x00: return 0;
        case 0x04: return sb16_pack_volume(sb, 0x32, 0x33);
        case 0x0E: return static_cast<u8>(0x11 | (sb.mixer[0x0E] & 0x22));
        case 0x22: return sb16_pack_volume(sb, 0x30, 0x31);
        case 0x26: return sb16_pack_volume(sb, 0x34, 0x35);
        case 0x28: return sb16_pack_volume(sb, 0x36, 0x37);
        case 0x2E: return sb16_pack_volume(sb, 0x38, 0x39);
        case 0x82:
            return static_cast<u8>(0x20 | (sb.irq8_pending ? 1 : 0) |
                                   (sb.irq16_pending ? 2 : 0));
        default:
            return sb.mixer[sb.mixer_index];
    }
}

static void sb16_mixer_write(core &pc, u8 value) {
    auto &sb = pc.sb16;
    const u8 index = sb.mixer_index;
    if (index == 0x00) {
        pc.sb16_mixer_reset();
        return;
    }

    if (index == 0x80) {
        sb.mixer[index] = static_cast<u8>(
            value & 0x01 ? 0x01 : value & 0x02 ? 0x02 :
            value & 0x04                 ? 0x04 : value & 0x08                 ? 0x08 : 0);
        return;
    }
    if (index == 0x81) {
        sb16_clear_drq(pc);
        const u8 low = value & 0x01 ? 0x01 : value & 0x02 ? 0x02 :
                       value & 0x08                                ? 0x08 : 0;
        const u8 high = value & 0x20 ? 0x20 : value & 0x40 ? 0x40 :
                        value & 0x80                                 ? 0x80 : 0;
        sb.mixer[index] = static_cast<u8>(low | high);
        sb16_update_drq(pc);
        return;
    }
    if (index == 0x82) return;

    switch (index) {
        case 0x04:
            sb16_unpack_volume(sb, value, 0x32, 0x33);
            break;
        case 0x22:
            sb16_unpack_volume(sb, value, 0x30, 0x31);
            break;
        case 0x26:
            sb16_unpack_volume(sb, value, 0x34, 0x35);
            break;
        case 0x28:
            sb16_unpack_volume(sb, value, 0x36, 0x37);
            break;
        case 0x2E:
            sb16_unpack_volume(sb, value, 0x38, 0x39);
            break;
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: case 0x36: case 0x37:
        case 0x38: case 0x39: case 0x3A:
            sb.mixer[index] = value & 0xF8;
            break;
        default:
            sb.mixer[index] = value;
            break;
    }
}

u8 core::sb16_read(u16 port) {
    sb16.io_reads++;
    const u8 off = static_cast<u8>(port - 0x220);
    switch (off) {
        case 0x00: case 0x02: case 0x08:
            return opl3.read(off == 0x02 ? 2 : 0);
        case 0x04:
            return sb16.mixer_index;
        case 0x05:
            return sb16_mixer_read(sb16);
        case 0x0A:
            if (sb16.reply_read == sb16.reply_write) return 0xFF;
            {
                const u8 value = sb16.reply[sb16.reply_read];
                sb16.reply_read = static_cast<u8>((sb16.reply_read + 1) & 63);
                if (value == 0xAA && sb16.reset_wait) {
                    if (sb16.reset_event_live) scheduler.delete_if_exist(sb16.reset_event_id);
                    sb16.reset_event_id = 0;
                    sb16.reset_wait = false;
                }
                return value;
            }
        case 0x0C:
            if (sb16.reset_asserted || sb16.reset_wait) return 0x80;
            if (sb16.active && (++sb16.write_status_reads & 7)) return 0x80;
            return 0x00;
        case 0x0E: {
            sb16_ack_irq(false);
            return sb16.reply_read != sb16.reply_write ? 0x80 : 0x00;
        }
        case 0x0F:
            sb16_ack_irq(true);
            return 0xFF;
        default:
            return 0xFF;
    }
}

static void sb16_dsp_reset(core &pc) {
    sb16_clear_drq(pc);
    pc.sb16.active = pc.sb16.paused = pc.sb16.silence = pc.sb16.direct_dac = false;
    pc.sb16.e2_pending = false;
    pc.sb16.input = pc.sb16.auto_init = pc.sb16.exit_auto = false;
    pc.sb16.args_have = pc.sb16.args_need = 0;
    pc.sb16.command = 0;
    pc.sb16.sample_rate = 22050;
    pc.sb16.block_size = pc.sb16.block_remaining = 1;
    pc.sb16.phase = 0;
    pc.sb16.sample_l = pc.sb16.sample_r = 0.0f;
    pc.sb16.filtered_l = pc.sb16.filtered_r = 0.0f;
    pc.sb16.adpcm_reference = 0x80;
    pc.sb16.adpcm_step = pc.sb16.adpcm_bits = 0;
    pc.sb16.e2_value = 0xAA;
    pc.sb16.e2_count = 0;
    pc.sb16.irq8_pending = pc.sb16.irq16_pending = pc.sb16.irq_asserted = false;
    sb16_clear_replies(pc.sb16);
}

void core::ev_sb16_reset(void *ptr, u64, u64, u32) {
    auto *pc = static_cast<core *>(ptr);
    pc->sb16.reset_event_id = 0;
    pc->sb16.reset_wait = false;
}

void core::sb16_write(u16 port, u8 val) {
    sb16.io_writes++;
    const u8 off = static_cast<u8>(port - 0x220);
    if (off <= 3 || off == 8 || off == 9) {
        const u8 opl_port = off == 8 || off == 9 ? static_cast<u8>(off - 8) : off;
        const bool was_enabled[2] = {opl3.timer_enabled(0), opl3.timer_enabled(1)};
        const u8 old_reload[2] = {opl3.timer_reload(0), opl3.timer_reload(1)};
        opl3.write(opl_port, val);
        opl_timers_after_write(was_enabled, old_reload);
        return;
    }
    switch (off) {
        case 0x04:
            sb16.mixer_index = val;
            break;
        case 0x05:
            sb16_mixer_write(*this, val);
            break;
        case 0x06: {
            const bool asserted = (val & 1) != 0;
            if (asserted && !sb16.reset_asserted) {
                if (sb16.reset_event_live) scheduler.delete_if_exist(sb16.reset_event_id);
                sb16_dsp_reset(*this);
                sb16.reset_asserted = true;
                sb16.reset_wait = false;
            } else if (!asserted && sb16.reset_asserted) {
                sb16.reset_asserted = false;
                sb16.reset_wait = true;
                sb16_reply(0xAA);
                const u64 delay = std::max<u64>(1, clock.timing_hz() * 20 / 1'000'000);
                sb16.reset_event_id = scheduler.only_add_abs(
                    static_cast<i64>(clock.now() + delay), 0, this,
                    &ev_sb16_reset, &sb16.reset_event_live);
            }
            break;
        }
        case 0x0C:
            sb16_command(val);
            break;
        default:
            break;
    }
}

static void sb16_service_e2(core &pc) {
    if (!pc.sb16.e2_pending) return;
    const bool old_bits16 = pc.sb16.bits16;
    pc.sb16.bits16 = false;
    u16 value = pc.sb16.e2_pending_value;
    if (sb16_dma_transfer(pc, true, value)) {
        pc.sb16.e2_pending = false;
        pc.sb16.dma_units++;
    }
    pc.sb16.bits16 = old_bits16;
    sb16_update_drq(pc);
}

void core::sb16_generate(f32 &left, f32 &right) {
    auto gain = [](u8 reg) -> f32 {
        const f32 level = static_cast<f32>((reg >> 3) & 31) / 31.0f;
        return level * level;
    };
    const f32 master_l = gain(sb16.mixer[0x30]);
    const f32 master_r = gain(sb16.mixer[0x31]);
    left *= master_l * gain(sb16.mixer[0x34]);
    right *= master_r * gain(sb16.mixer[0x35]);

    sb16_service_e2(*this);
    if (!sb16.active && !sb16.direct_dac) sb16.sample_l = sb16.sample_r = 0.0f;
    if (sb16.active && !sb16.paused) {
        sb16.phase += sb16.sample_rate;
        while (sb16.phase >= SB16_OUTPUT_RATE && sb16.active) {
            sb16.phase -= SB16_OUTPUT_RATE;
            if (sb16.silence) {
                sb16.sample_l = sb16.sample_r = 0.0f;
                sb16_finish_unit(*this, false);
                continue;
            }

            i16 l = 0, r = 0;
            const bool got_left = sb16.codec == sb16_t::codec_t::pcm
                ? sb16_pcm_unit(*this, l)
                : sb16_adpcm_sample(*this, l);
            if (!got_left) break;
            if (sb16.stereo && sb16.active) {
                if (!sb16_pcm_unit(*this, r)) r = l;
            } else {
                r = l;
            }
            if (sb16.input) l = r = 0;
            sb16.sample_l = l / 32768.0f;
            sb16.sample_r = r / 32768.0f;
        }
    }

    sb16.filtered_l += (sb16.sample_l - sb16.filtered_l) * 0.45f;
    sb16.filtered_r += (sb16.sample_r - sb16.filtered_r) * 0.45f;
    left += sb16.filtered_l * master_l * gain(sb16.mixer[0x32]);
    right += sb16.filtered_r * master_r * gain(sb16.mixer[0x33]);
    left = std::clamp(left, -1.0f, 1.0f);
    right = std::clamp(right, -1.0f, 1.0f);
}

} // namespace PC
