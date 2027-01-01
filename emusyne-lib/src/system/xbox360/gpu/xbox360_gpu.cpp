// Xenos as the board's device: its registers through BAR0 but for the command processor's, the microcode windows.
#include <algorithm>
#include <bit>
#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_gpu.h"
#include "xenos_display_registers.h"

namespace XBOX360::GPU {

namespace {
int channel_of(const u32 (&offsets)[2], u32 offset) {
    return offset == offsets[0] ? 0 : offset == offsets[1] ? 1 : -1;
}

// The PFP microcode port's one address (+0x117C) past its last word, wrapped to the start. CB_B
// 1942 clears the 288 words with each write read back (its table at 0x68F0, the helper at 0xEF4),
// so, as both move the address here, its writes run past the end; the real port's behaviour there
// (whether a read moves it, or it wraps) has no source.
void wrap_pfp(u32 &at) {
    report_unmodelled("xbox360 Xenos GPU", "PFP microcode address (+0x117C) past its 288 words: wrapped to the start (inferred)", at);
    at %= 288;
}
} // namespace

void core::connect(u8 *memory, u64 bytes) {
    ram = memory;
    ram_size = bytes;
    cp.port.ram = memory;
    cp.port.ram_size = bytes;
}

bool core::display_access(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size) {
    handled = index >= XENOS::REG::DISPLAY_FIRST && index < XENOS::REG::DISPLAY_END;
    if (!handled) return true;
    // The display block keeps BAR0's byte-swapped values; the CP deals in the CPU's numbers.
    u32 lanes = std::byteswap(value);
    const bool ok = writing ? write(index * 4, lanes, why, why_size) : read(index * 4, lanes, clock, why, why_size);
    if (!writing) value = std::byteswap(lanes);
    return ok;
}

void core::reset() {
    cp.reset();
    link.reset();
    cp.port.context = this;
    cp.port.board_register = [](void *c, u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size) {
        return static_cast<core *>(c)->display_access(index, writing, value, handled, why, why_size);
    };
    cp.port.interrupt = [](void *c, u32 mask, char *why, size_t why_size) {
        auto &self = *static_cast<core *>(c);
        if (!self.interrupt) {
            std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) with no board interrupt connected", mask);
            return false;
        }
        return self.interrupt(self.machine, mask, why, why_size);
    };
    // The machine's time (3.2 GHz cycles, the frame's units) at the latest access or tick, in the
    // GPU's 500 MHz clocks.
    cp.port.gpu_clocks = [](void *c) { return static_cast<core *>(c)->clock.load(std::memory_order_relaxed) * 5 / 32; };
    cp.port.kept_pages = [](void *c, u32 begin, u32 end, bool on) {
        auto &self = *static_cast<core *>(c);
        if (self.kept_pages) self.kept_pages(self.machine, begin, end, on);
    };
    cp.port.kept_page = [](void *c, u32 physical) {
        auto &self = *static_cast<core *>(c);
        return self.kept_page ? self.kept_page(self.machine, physical) : false;
    };
    cp.port.page_story = [](void *c, u32 physical, char *out, size_t size) {
        auto &self = *static_cast<core *>(c);
        if (self.page_story) self.page_story(self.machine, physical, out, size);
    };
    cp.port.keep_pages = [](void *c, u32 begin, u32 end, u64 serial, std::vector<u32> *taken) {
        auto &self = *static_cast<core *>(c);
        if (self.keep_pages) self.keep_pages(self.machine, begin, end, serial, taken);
    };
    cp.port.take_back = [](void *c, u32 begin, u32 end) {
        auto &self = *static_cast<core *>(c);
        return self.take_back && self.take_back(self.machine, begin, end);
    };
    cp.port.memory_written = [](void *c) {
        auto &self = *static_cast<core *>(c);
        if (self.memory_written) self.memory_written(self.machine);
    };
    regs.reset();
    const display_hold hold(*this);
    display = {};
    display_written = {};
    for (u32 i = 0; i < LUT_ENTRIES; ++i) {
        const u32 v = (i * 1023 + 127) / 255;
        lut[i] = v << 20 | v << 10 | v;
    }
    lut_index = 0;
    loaded = {};
    has_loaded = {};
    channels = {};
    e0 = 0;
    vblank_occurred = false;
    vblank_checked = vline_checked = 0;
    display_due = 0;
    vline_occurred = false;
    // NTSC's frame from 0, or the rate set (kept across a reset).
    frame_num = NTSC_FRAME_NUM;
    frame_den = NTSC_FRAME_DEN;
    frame_origin = 0;
    frame_period.store(NTSC_FRAME_NUM << 16 | NTSC_FRAME_DEN, std::memory_order_release);
    if (rate_num) set_frame_period(rate_num, rate_den);
    xdvo_done = false;
    xdvo_index = 0;
    std::fill(pfp_ucode.begin(), pfp_ucode.end(), 0);
    std::fill(shader_window.begin(), shader_window.end(), 0);
    std::fill(me_ucode.begin(), me_ucode.end(), 0);
    pfp_addr = me_waddr = me_raddr = 0;
    trace = test_env("XBOX360_MC_TRACE") != nullptr;
    display_trace = test_env("XBOX360_DISPLAY_TRACE") != nullptr;
}

// The raw command path. CB 8192's RAM test (script routine 4218, eight bursts a call) writes nine
// words per channel to +0x2030 and then commands to +0x202C, both channels alike; routine 5126 then
// reads the patterns from RAM with the CPU.
//
// A command's bits 18-20 are WE#, CAS# and RAS#, active low, as DRAM's command table has them: CB's
// commands decode to activate (110), write (001), precharge (010, with bit 8 for all banks, as
// GDDR3 uses A8), refresh (100), mode register set (000) and no-op (111). Bits 0-12 are the row or
// column, bits 15-17 the bank. What bits 21-31 do is not known; nothing here uses them.
//
// A write takes nine queued words: the first is -1 on the channel to be written and 0 on the
// other (CB chooses by bit 7 of the address it is testing), then eight data words, a 32-byte burst.
// Where the burst lands is CB's own address encoding inverted (routine 4218): row = address bits
// 16-28; bank bits 0-2 = address bits 14, 11, 15; column bits 0-3 = address bits 3-6, 4-6 = 8-10,
// 7 = 12, 9 = 13; and address bit 7 the channel. CB reads the data back little-endian.
//
// The commands name no rank, and CB checks each pattern a second time at the same address plus
// half of RAM, the size it keeps in 0xE1040000 (routine 5175, steps 5213-5250: it adds the half
// and takes back the 0x800 its first pass advanced; on a Xenon always, as the flag that would skip
// it, SCRATCH_REG2 bit 1, is only ever cleared). So a raw write reaches both ranks, the rank is
// address bit 28 (256 MB each), and rows have 12 bits. All of this is inferred from that test; no
// document gives the controller's address mapping.
bool core::command(int ch, u32 value, char *why, size_t why_size) {
    const u32 kind = (value >> 18) & 7, address = value & 0x1fff, bank = (value >> 15) & 7;
    channel &c = channels[ch];
    if (trace) std::fprintf(stderr, "[xbox360 mc] channel %d command %08x\n", ch, value);
    switch (kind) {
        case 0b011: // activate: WE# and CAS# high, RAS# low
            c.open_row[bank] = address;
            c.row_open[bank] = true;
            return true;
        case 0b100: { // write: RAS# high
            if (c.queued.size() < 9) {
                std::snprintf(why, why_size, "memory channel %d: a raw write with %zu words queued, not 9", ch,
                              c.queued.size());
                return false;
            }
            if (!c.row_open[bank]) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to bank %u with no row open", ch, bank);
                return false;
            }
            if (value & 0x6000) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to one chip group (%08x)", ch, value);
                return false;
            }
            if (address & 0x1d00) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to column %03x, whose bits 8, 10-12 "
                              "have no known place", ch, address);
                return false;
            }
            const u32 enable = c.queued.front();
            c.queued.pop_front();
            std::array<u32, 8> data{};
            for (auto &d : data) {
                d = c.queued.front();
                c.queued.pop_front();
            }
            if (enable == 0) return true;
            if (enable != 0xffffffffu) {
                std::snprintf(why, why_size, "memory channel %d: a raw write whose first word is %08x, not 0 or -1", ch,
                              enable);
                return false;
            }
            report_unmodelled("xbox360 Xenos GPU", "a raw memory write (address mapping inferred from CB's RAM test)");
            const u32 row = c.open_row[bank];
            if (row >= 0x1000) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to row %x, past the 12 bits a rank's "
                              "rows are inferred to have", ch, row);
                return false;
            }
            const u64 physical = (static_cast<u64>(row) << 16) | ((bank & 1) << 14) | ((bank >> 1 & 1) << 11) |
                                 ((bank >> 2 & 1) << 15) | ((address & 0xf) << 3) | ((address >> 4 & 7) << 8) |
                                 ((address >> 7 & 1) << 12) | ((address >> 9 & 1) << 13) | (static_cast<u64>(ch) << 7);
            const u64 other_rank = physical | RANK_BIT;
            if (!ram || other_rank + 32 > ram_size) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to %llx, outside RAM", ch,
                              static_cast<unsigned long long>(physical));
                return false;
            }
            if (trace) {
                std::fprintf(stderr, "[xbox360 mc]   writes 32 bytes at %llx and %llx:", static_cast<unsigned long long>(physical),
                             static_cast<unsigned long long>(other_rank));
                for (u32 d : data) std::fprintf(stderr, " %08x", d);
                std::fprintf(stderr, "\n");
            }
            for (const u64 at : {physical, other_rank})
                for (u32 i = 0; i < 8; ++i)
                    for (u32 b = 0; b < 4; ++b) ram[at + 4 * i + b] = static_cast<u8>(data[i] >> (8 * b));
            return true;
        }
        case 0b010: // precharge: WE# and RAS# low
            if (address & 0x100) c.row_open = {};
            else c.row_open[bank] = false;
            return true;
        case 0b001: report_unmodelled("xbox360 Xenos GPU", "raw memory command: refresh (no effect modelled)"); return true;
        case 0b000:
            // Bank bits 0-1 choose the register: 0 the mode register, 1 the extended one, whose bit 10
            // (A10) turns the vendor ID onto the data lines until a write with it clear (GDDR3
            // datasheets). Bits 13 and 14 select the chip groups, active low: CB's other commands
            // leave both clear, and it reads the ID of each group with the other's bit set.
            if ((bank & 3) == 1)
                for (u32 g = 0; g < 2; ++g)
                    if (!(value >> (13 + g) & 1)) c.id_out[g] = (address >> 10) & 1;
            report_unmodelled("xbox360 Xenos GPU", "raw memory command: mode register set (only the vendor ID output "
                              "modelled)", value);
            return true;
        case 0b111: return true; // no operation
        default:
            std::snprintf(why, why_size, "memory channel %d: raw command %08x (WE#/CAS#/RAS# %u%u%u) is not known", ch,
                          value, kind & 1, kind >> 1 & 1, kind >> 2 & 1);
            return false;
    }
}

// The frame's rate from the programmed mode, under the display's lock. The rate is the pixel
// clock over the frame's pixels, the horizontal and vertical totals (+0x6000, +0x6010, each the
// count less one); the clock is the ANA's (or HANA's), whose registers are kept but not decoded.
// So the rate is the one of the television standard the totals belong to:
// - 625 lines (PAL's 576-line modes), or CEA-861's 50 Hz HD frames (750 lines of 1980, 1125 of
//   2640): 50 Hz.
// - Every other: NTSC's 60000/1001 Hz. The 17559 kernel's own video mode for 1280x720 (its 1650 x
//   750 frame) reports 59.940060, float 426FC29F (read from RAM after a boot, 2026-12-11), and its
//   boot mode's 780 x 525 is NTSC's square-pixel line. On the modelled console (a Xenon, its ANA
//   without HDMI); a HANA console's HDMI modes may run otherwise (no source).
// Interlaced modes (a vertical blank each field) are not told apart: no source gives their bit.
// A rate set (set_rate) stands in place of the mode's. A change of rate restarts the frames at the
// write (the CRTC restarted with the mode); the same rate keeps them where they fall.
void core::frame_rate_from_mode() {
    if (rate_num) {
        set_frame_period(rate_num, rate_den);
        return;
    }
    const u32 h_at = (H_TOTAL - DISPLAY_BASE) / 4, v_at = (V_TOTAL - DISPLAY_BASE) / 4;
    if (!display_written[v_at]) {
        set_frame_period(NTSC_FRAME_NUM, NTSC_FRAME_DEN);
        return;
    }
    const u64 lines = (std::byteswap(display[v_at]) & 0x3fff) + 1ull;
    const u64 width = display_written[h_at] ? (std::byteswap(display[h_at]) & 0x3fff) + 1ull : 0;
    const bool pal = lines == 625 || (lines == 750 && width == 1980) || (lines == 1125 && width == 2640);
    report_unmodelled("xbox360 Xenos GPU", pal ? "the frame's rate from the mode's totals (the ANA's pixel clock not decoded): 50 Hz, PAL's (lines)"
                                               : "the frame's rate from the mode's totals (the ANA's pixel clock not decoded): 60000/1001 Hz, NTSC's (lines)",
                      static_cast<u32>(lines));
    set_frame_period(pal ? PAL_FRAME_NUM : NTSC_FRAME_NUM, pal ? PAL_FRAME_DEN : NTSC_FRAME_DEN);
}

void core::set_frame_period(u64 num, u64 den) {
    if (num == frame_num && den == frame_den) return;
    // (Not before the display's last look: an event sent ahead has the checked times past the clock, display_events.)
    const u64 now = std::max({clock.load(std::memory_order_relaxed), vblank_checked, vline_checked});
    frame_num = num;
    frame_den = den;
    frame_origin = now;
    vblank_checked = vline_checked = now;
    frame_period.store(num << 16 | den, std::memory_order_release);
    display_due.store(now);
}

void core::set_rate(u64 num, u64 den) {
    const display_hold hold(*this);
    rate_num = num && den ? num : 0;
    rate_den = num && den ? den : 0;
    frame_rate_from_mode();
}

bool core::display_write(u32 offset, u32 value, char *why, size_t why_size) {
    const display_hold hold(*this);
    if (offset & 3) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: an unaligned display register write (%08x)", offset, value);
        return false;
    }
    const u32 i = (offset - DISPLAY_BASE) / 4;
    display[i] = value;
    display_written[i] = true;
    if (display_trace)
        std::fprintf(stderr, "[xbox360 display] +0x%04x = %08x (clock %llu)\n", offset, std::byteswap(value), static_cast<unsigned long long>(clock));
    if (offset == VBLANK_STATUS && (std::byteswap(value) & 0x10)) {
        static const bool log = test_env("XBOX360_VBLANK_LOG") != nullptr;
        if (log && vblank_occurred) std::fprintf(stderr, "[vblank ack] %llu %llu\n", static_cast<unsigned long long>(vblanks), static_cast<unsigned long long>(clock.load()));
        vblank_occurred = false; // the acknowledge
    }
    if (offset == VLINE_STATUS && (std::byteswap(value) & 0x10)) vline_occurred = false;
    // The line compare compared from here on; a change of the timing or the line looked at
    // again at once.
    if (offset == VLINE_START_END) vline_checked = std::max<u64>(clock, vline_checked);
    if (offset == H_TOTAL || offset == V_TOTAL) frame_rate_from_mode();
    display_due.store(clock.load());
    if (offset < 0x6480 || offset > 0x64a0)
        report_unmodelled("xbox360 Xenos GPU: a display register written, kept (only the scan-out surface and lookup table registers act), by offset",
                          "+0x6000-0x65FF", offset);
    // The colour lookup table (core::lut). Values here are as BAR0 holds them, byte-swapped.
    const u32 v = std::byteswap(value);
    switch (offset) {
        case 0x6484: // DC_LUT_RW_MODE: 0 the 256-entry table, 1 the piecewise-linear one
            if (v & 1) report_unmodelled("xbox360 Xenos GPU", "DC_LUT_RW_MODE 1 (the piecewise-linear lookup table): its writes not kept, the 256-entry table used");
            break;
        case 0x6488: lut_index = v & (LUT_ENTRIES - 1); break; // DC_LUT_RW_INDEX
        case 0x648c: // DC_LUT_SEQ_COLOR
            report_unmodelled("xbox360 Xenos GPU", "DC_LUT_SEQ_COLOR (the lookup table's 16-bit sequential writes): not kept");
            break;
        case 0x6490: // DC_LUT_PWL_DATA
            report_unmodelled("xbox360 Xenos GPU", "DC_LUT_PWL_DATA (the piecewise-linear lookup table): not kept");
            break;
        case 0x6494: { // DC_LUT_30_COLOR: the entry at the index, the index moved on
            // DC_LUT_WRITE_EN_MASK (+0x649C): which of the three it writes (7 all; the bits' order
            // has no source here: any other mask is reported and written whole).
            const u32 mask = display_written[(0x649c - DISPLAY_BASE) / 4] ? std::byteswap(display[(0x649c - DISPLAY_BASE) / 4]) & 7 : 7;
            if (mask != 7) report_unmodelled("xbox360 Xenos GPU", "DC_LUT_WRITE_EN_MASK other than 7: the entry written whole", mask);
            lut[lut_index] = v & 0x3fffffffu;
            lut_index = (lut_index + 1) & (LUT_ENTRIES - 1);
            // XBOX360_LUT_TRACE=1 (a debugging aid): each whole table written (its last entry), where it
            // differs from the one printed before: its green at nine points of 255.
            if (static const bool lut_trace = test_env("XBOX360_LUT_TRACE") != nullptr; lut_trace && lut_index == 0) {
                static std::array<u32, LUT_ENTRIES> printed{};
                if (printed != lut) {
                    printed = lut;
                    std::fprintf(stderr, "[xbox360 lut] table written: green at 0,32,...,224,255 of 1023:");
                    for (u32 n : {0u, 32u, 64u, 96u, 128u, 160u, 192u, 224u, 255u}) std::fprintf(stderr, " %u", (lut[n] >> 10) & 1023);
                    std::fprintf(stderr, " (red at 128 %u, blue %u)\n", (lut[128] >> 20) & 1023, lut[128] & 1023);
                }
            }
            break;
        }
        case 0x64a0: // DC_LUT_AUTOFILL: bit 0 fills the table as a straight line; libxenon and the
            // 1888 kernel (0x80094A50) wait for bit 1 (done at once here)
            if (v & 1) {
                for (u32 n = 0; n < LUT_ENTRIES; ++n) {
                    const u32 e = (n * 1023 + 127) / 255;
                    lut[n] = e << 20 | e << 10 | e;
                }
                display[i] |= std::byteswap(2u);
            }
            break;
        default: break;
    }
    return true;
}

bool core::read(u32 offset, u32 &value, u64 now, char *why, size_t why_size) {
    clock = now;
    if (is_display(offset)) return display_read(offset, value, now, why, why_size);
    if (offset >= SHADER_WINDOW && offset < SHADER_WINDOW_END && !(offset & 3)) {
        report_unmodelled("xbox360 Xenos GPU", "+0x14000-0x1FFFF read: as written (a shader instruction memory window, inferred)");
        value = shader_window[(offset - SHADER_WINDOW) / 4];
        return true;
    }
    if (!(offset & 3)) {
        bool handled = false;
        u32 number = 0;
        if (!link.mmio(offset, false, number, handled, why, why_size)) return false;
        if (handled) {
            value = std::byteswap(number);
            return true;
        }
        if (!cp.mmio(offset / 4, false, number, handled, why, why_size)) return false;
        if (handled) {
            value = std::byteswap(number);
            return true;
        }
    }
    // +0x1740, the GPU's status (RBBM_STATUS, the Xenon emulator's register names). No GPU work is
    // modelled, so it reads idle: as the CPU sees it, bit 31 (busy: libxenon's Xe_pWaitReady
    // waits for it clear, as does the 4532 kernel at 0x800AA0C0) clear and bit 18 (libxenon's
    // Xe_pWaitReady2 waits for it set; the kernel at 0x800AA128) set; its other bits 0.
    if (offset == 0x1180 || offset == 0x7e8) {
        const bool pfp = offset == 0x1180;
        u32 &at = pfp ? pfp_addr : me_raddr;
        const std::vector<u32> &ram = pfp ? pfp_ucode : me_ucode;
        if (pfp && at >= ram.size()) wrap_pfp(at);
        if (at >= ram.size()) {
            std::snprintf(why, why_size, "Xenos GPU: %s microcode read at word %u, past its %zu", pfp ? "PFP" : "ME", at, ram.size());
            return false;
        }
        value = ram[at++];
        return true;
    }
    if (offset == 0x117c || offset == 0x7e0 || offset == 0x7e4) {
        value = offset == 0x117c ? pfp_addr : offset == 0x7e0 ? me_waddr : me_raddr;
        return true;
    }
    if (offset == 0x1740) {
        // Busy (bit 31) while the command processor's ring is held by a WAIT_REG_MEM; idle otherwise,
        // as everything else it is given runs at once.
        report_unmodelled("xbox360 Xenos GPU", "status (+0x1740) read: idle unless the ring is held (ready set), other bits 0");
        value = cp.idle() ? 0x00000400 : 0x00040080; // 0x00040000 (0x80040000 busy) as the CPU sees it
        return true;
    }
    if (offset == XDVO_INDEX && xdvo_done) {
        report_unmodelled("xbox360 Xenos GPU", "XDVO_REGISTER_INDEX read after its transfer: 0xFF (no source: its readers need only that it differ from the address)");
        value = std::byteswap(XDVO_DONE);
        return true;
    }
    if (offset == 0x281c) {
        // MH_STATUS (the Xenon emulator's name), the memory hub's status. libxenon's
        // xenos_ana_preinit and the 1888 kernel's mode set (0x8009D36C) wait for bit 1, as the CPU
        // sees it, after setting +0x6028 bit 24; the Xenon emulator reads it always set. No memory
        // hub timing is modelled: set at once, the other bits 0.
        report_unmodelled("xbox360 Xenos GPU", "MH_STATUS (+0x281C) read: bit 1 (the hub's wait) set at once, other bits 0");
        value = 0x02000000; // 0x00000002 as the CPU sees it
        return true;
    }
    if (offset == 0xe0) {
        report_unmodelled("xbox360 Xenos GPU", e0 ? "+0xE0 read after its write: 10000000h (libxenon's check after reset)"
                                               : "+0xE0 read at power-on: 0, a cold start (inferred)");
        value = e0;
        return true;
    }
    if (const int ch = channel_of(CAPTURE, offset); ch >= 0) {
        // Byte lanes 0 and 2 are the first chip group's DQ[7:0], 1 and 3 the second's (as CB reads
        // them, steps 1503-1564); lines no chip drives read high (Infineon's datasheet: after the
        // ID output ends "the data bus is driven back to HIGH").
        value = 0;
        for (u32 lane = 0; lane < 4; ++lane)
            value |= static_cast<u32>(channels[ch].id_out[lane & 1] ? CHIP_ID : 0xff) << (8 * lane);
        if (channels[ch].id_out[0] || channels[ch].id_out[1])
            report_unmodelled("xbox360 Xenos GPU", "memory chips' ID read: Samsung, revision 0 (a choice; see CHIP_ID)");
        else
            report_unmodelled("xbox360 Xenos GPU", "memory data capture read with nothing driven: all lines high");
        if (trace) std::fprintf(stderr, "[xbox360 mc] channel %d capture: %08x\n", ch, value);
        return true;
    }
    const int ch = channel_of(READBACK, offset);
    if (ch < 0) return regs.read(offset, value, why, why_size);
    if (!has_loaded[ch]) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back before any setting is loaded",
                      offset, ch);
        return false;
    }
    u32 control{};
    if (!regs.peek(CONTROL[ch], control)) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back with no selection written", offset,
                      ch);
        return false;
    }
    const u32 setting = loaded[ch], select = (control >> 8) & 3;
    report_unmodelled("xbox360 Xenos GPU memory channel readback (inferred from CB's verify loop), by selection",
                      "+0x20A8/+0x21A8", select);
    switch (select) {
        case 2: value = (setting >> 20) & 0xf; break;
        case 0: value = (~setting >> 16 & 0xf) | ((setting >> 9 & 1) << 4); break;
        case 1: value = (setting >> 12 & 0xf) | ((setting >> 8 & 1) << 4); break;
        // CB reads it with selection 3 only to flush its writes (steps 751 and 756).
        default: value = 0; break;
    }
    if (trace)
        std::fprintf(stderr, "[xbox360 mc] channel %d readback, setting %08x selection %u: %02x\n", ch, setting, select,
                     value);
    return true;
}

bool core::write(u32 offset, u32 value, char *why, size_t why_size) {
    if (is_display(offset)) {
        const u32 before = offset == 0x6110 ? std::byteswap(display[(0x6110 - DISPLAY_BASE) / 4]) : 0;
        if (!display_write(offset, value, why, why_size)) return false;
        if (offset == 0x6110 && surface_written) surface_written(machine, std::byteswap(value), std::byteswap(value) != before);
        return true;
    }
    if (offset >= SHADER_WINDOW && offset < SHADER_WINDOW_END && !(offset & 3)) {
        report_unmodelled("xbox360 Xenos GPU", "+0x14000-0x1FFFF written: kept, no effect (a shader instruction memory window, inferred)");
        shader_window[(offset - SHADER_WINDOW) / 4] = value;
        return true;
    }
    if (!(offset & 3)) {
        bool handled = false;
        u32 number = std::byteswap(value);
        if (!link.mmio(offset, true, number, handled, why, why_size)) return false;
        if (handled) return true;
        if (!cp.mmio(offset / 4, true, number, handled, why, why_size)) return false;
        if (handled) return true;
    }
    if (offset == 0x117c || offset == 0x7e0 || offset == 0x7e4) {
        (offset == 0x117c ? pfp_addr : offset == 0x7e0 ? me_waddr : me_raddr) = value;
        return true;
    }
    if (offset == 0x1180 || offset == 0x7e8) {
        const bool pfp = offset == 0x1180;
        u32 &at = pfp ? pfp_addr : me_waddr;
        std::vector<u32> &ram = pfp ? pfp_ucode : me_ucode;
        if (pfp && at >= ram.size()) wrap_pfp(at);
        if (at >= ram.size()) {
            std::snprintf(why, why_size, "Xenos GPU: %s microcode written at word %u, past its %zu", pfp ? "PFP" : "ME", at, ram.size());
            return false;
        }
        ram[at++] = value;
        return true;
    }
    if (offset == 0xe0) {
        if (value != E0_WRITE) {
            std::snprintf(why, why_size, "Xenos GPU +0xE0 written %08x: only 00000010 (libxenon's and the kernel's) is modelled", value);
            return false;
        }
        // The byte-order switch (inferred: CONFIG_CNTL's bit 4 has no source): CB writes the GPU's
        // registers as little-endian numbers (its script's stwbrx), the kernel and libxenon with
        // plain stores and loads, and both mean the same numbers: CB's +0x210, 9, is what
        // libxenon's xenos_init_phase1 reads plainly and asserts (the GPU clock, 500 MHz), and what
        // the 1888 kernel reads to compute it (0x800DE570). +0xE0's own read-back (libxenon's
        // check) is that switch seen on itself. So at this write the registers written before it
        // turn round: what CB wrote reads as the same number through the kernel's plain loads.
        if (e0 != E0_AFTER) {
            regs.reverse_written();
            report_unmodelled("xbox360 Xenos GPU", "+0xE0 written: taken as the register aperture's byte-order switch; registers written before it (CB's) read as the same numbers through plain loads (inferred)");
        }
        e0 = E0_AFTER;
        return true;
    }
    if (offset == XDVO_INDEX) {
        xdvo_done = false;
        xdvo_index = std::byteswap(value);
    }
    if (offset == XDVO_DATA) {
        xdvo_done = true;
        if (!ana_write) {
            std::snprintf(why, why_size, "Xenos GPU: an ANA register written through XDVO with no ANA connected");
            return false;
        }
        ana_write(machine, xdvo_index & 0xff, std::byteswap(value));
        report_unmodelled("xbox360 Xenos GPU", "an ANA register written through XDVO (+0x7950/+0x7954): done at once");
    }
    if (const int ch = channel_of(CONTROL, offset); ch >= 0 && trace)
        std::fprintf(stderr, "[xbox360 mc] channel %d control %08x\n", ch, value);
    if (const int ch = channel_of(CONTROL, offset); ch >= 0 && (value & 7) == 6) {
        loaded[ch] = value;
        has_loaded[ch] = true;
    }
    if (const int ch = channel_of(WRITE_DATA, offset); ch >= 0) {
        if (channels[ch].queued.size() >= 64) {
            std::snprintf(why, why_size, "memory channel %d: more than 64 words queued at +0x%x", ch, offset);
            return false;
        }
        channels[ch].queued.push_back(value);
    }
    if (const int ch = channel_of(COMMAND, offset); ch >= 0 && !command(ch, value, why, why_size)) return false;
    return regs.write(offset, value, why, why_size);
}
} // namespace XBOX360::GPU
