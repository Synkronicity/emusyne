#include <algorithm>
#include <bit>
#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_gpu.h"

namespace XBOX360::GPU {
namespace {

// A channel's control register and its readback register.
constexpr u32 CONTROL[2] = {0x2028, 0x2128};
constexpr u32 READBACK[2] = {0x20a8, 0x21a8};
constexpr u32 COMMAND[2] = {0x202c, 0x212c};
constexpr u32 WRITE_DATA[2] = {0x2030, 0x2130};
// Each channel's data capture register: what the chips drive on the data lines.
constexpr u32 CAPTURE[2] = {0x203c, 0x213c};
// The chips' ID byte: DQ[3:0] the vendor, DQ[7:4] the revision (GDDR3 datasheets: Infineon
// HYB18H512321AF 4.3.6, Samsung K4J52324QC, Hynix H5RS5223CFR). Which chips a first Xenon board
// has is not settled: these are Samsung's (vendor 1; the K4J52324QC is a 512 Mbit part of 2005),
// revision 0, which no datasheet lists. CB 8192 knows vendors 1, 2 (Qimonda) and 6 (Hynix).
constexpr u8 CHIP_ID = 0x01;
// The second rank's addresses (inferred; see core::command).
constexpr u64 RANK_BIT = 1ull << 28;

// The display controller's registers read here (AVIVO's D1MODE_VIEWPORT_SIZE at +0x6584; the line
// counter at +0x6530, Xenia's D1MODE_V_COUNTER; the vertical total at +0x6010, which the 1888
// kernel's mode set writes with the mode's line count less one, inferred from that).
// +0x6014, the active lines (the 1888 kernel's mode set writes the vertical timing at +0x6010-0x601C).
constexpr u32 H_TOTAL = 0x6000, V_TOTAL = 0x6010, V_BLANK = 0x6014, V_COUNTER = 0x6530, VLINE_START_END = 0x6538, VIEWPORT_START = 0x6580, VIEWPORT_SIZE = 0x6584;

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

bool core::scanout(surface &s) const {
    const display_hold hold(*this);
    const auto reg = [&](u32 offset) {
        const u32 i = (offset - DISPLAY_BASE) / 4;
        return display_written[i] ? std::byteswap(display[i]) : 0u;
    };
    if (!(reg(0x6100) & 1)) return false;
    const u32 x_start = reg(0x612c), y_start = reg(0x6130), x_end = reg(0x6134), y_end = reg(0x6138);
    s.control = reg(0x6104);
    s.address = reg(0x6110);
    s.pitch = reg(0x6120);
    // Inferred: the window starts at the surface offset plus its start (libxenon writes 0 to both).
    s.x = reg(0x6124) + x_start;
    s.y = reg(0x6128) + y_start;
    s.width = x_end > x_start ? x_end - x_start : 0;
    s.height = y_end > y_start ? y_end - y_start : 0;
    const u32 h_blank = reg(0x6004), v_blank = reg(0x6014);
    const u32 h_start = (h_blank >> 16) & 0x1fff, h_end = h_blank & 0x1fff, v_start = (v_blank >> 16) & 0x1fff, v_end = v_blank & 0x1fff;
    s.out_width = h_end > h_start ? h_end - h_start : 0;
    s.out_height = v_end > v_start ? v_end - v_start : 0;
    const u32 view_start = reg(0x6580), view_size = reg(0x6584);
    s.view_x = (view_start >> 16) & 0x1fff;
    s.view_y = view_start & 0x1fff;
    s.view_width = (view_size >> 16) & 0x3fff;
    s.view_height = view_size & 0x3fff;
    s.scaled = reg(0x6590) & 1;
    s.h_ratio = reg(0x65b4) & 0x3ffffff;
    s.v_ratio = reg(0x65c4) & 0x3ffffff;
    s.border_top = reg(0x6044) & 0x1fff;
    s.border_bottom = reg(0x6048) & 0x1fff;
    s.border_left = reg(0x604c) & 0x1fff;
    s.border_right = reg(0x6050) & 0x1fff;
    return true;
}

bool core::tick(u64 now, char *why, size_t why_size) {
    clock = now;
    if (!display_events(now, why, why_size)) return false;
    return cp.retry(why, why_size);
}

namespace {
// Whether an event at `offset` into each frame of `period` cycles falls in (from, to].
bool crossed(u64 from, u64 to, u64 offset, u64 period) {
    return to > from && (to + period - offset) / period != (from + period - offset) / period;
}
// The first such event after `now`.
u64 next_after(u64 now, u64 offset, u64 period) { return offset + (now + period - offset) / period * period; }
} // namespace

// The display's lines run from the vertical sync's start, as AVIVO's CRTC counts them (radeonhd's
// mode set, rhd_crtc.c, as documentation: the blank's start and end are measured from the sync's
// start). The frame's line 0 is the machine's frame start; the line count is the vertical total
// (+0x6010 + 1). The Xenos's CRTC has its vertical registers at +0x6010-0x601C where AVIVO's are at
// +0x6020-0x602C, fields alike: +0x6014 is the blank's start in bits 0-12 (the active picture's
// end) and its end in bits 16-28 (the first active line).
bool core::crtc_lines(u64 &lines, u64 &first_active, u64 &blank_start) const {
    const u32 total_at = (V_TOTAL - DISPLAY_BASE) / 4, blank_at = (V_BLANK - DISPLAY_BASE) / 4;
    if (!frame_num || !display_written[total_at]) return false;
    lines = (std::byteswap(display[total_at]) & 0x3fff) + 1ull;
    first_active = 0;
    blank_start = 0;
    if (display_written[blank_at]) {
        const u32 blank = std::byteswap(display[blank_at]);
        first_active = (blank >> 16) & 0x1fff;
        blank_start = blank & 0x1fff;
        if (first_active >= lines || blank_start >= lines) first_active = blank_start = 0;
    }
    return true;
}

// The vertical blank (D1MODE_VBLANK_STATUS bit 0, "occurred"): set where the blank starts, at the
// active picture's end (+0x6014 bits 0-12), as AVIVO's is (Linux's radeon r600d.h and rs600d.h
// name its bits: 0 occurred, 4 the acknowledge, 12 in the blank now, 16 the interrupt; its
// interrupt where D1MODE_INT_MASK bit 0). Before a mode is set, at each frame's start. The line
// compare (D1MODE_VLINE_START_END, +0x6538: its first line in bits 0-12): set where the scan enters
// that line, which AVIVO counts in desktop lines, the surface's (xf86-video-ati's radeon_accel.c
// RADEONWaitForVLine: "on pre-r5xx vline starts at CRTC scanout", the r5xx and later's from the
// desktop's top): the viewport's start (+0x6580 bits 0-12) plus its lines, through the scaler.
// Its interrupt where D1MODE_INT_MASK bit 4. The 1888 kernel's graphics DPC (0x8009DB88) starts
// each processor's system time slice from it (0x8005E8A0). Both are taken at the end of the slice
// they fall in (1024 cycles; a parallel quantum, 65,536): the board asks at display_due.
bool core::display_events(u64 now, char *why, size_t why_size, bool ahead) {
    if (!ahead) clock = now;
    // The events under the display's lock; their interrupts raised after it is let go.
    bool vblank_raise = false, vline_raise = false, blank = false;
    {
        const display_hold hold(*this);
        // The display's time does not go back: after an event sent ahead (at the host clock's time) the timeline's own
        // time is still behind it, and an earlier `now` read as a frame's wrap sent that vertical blank a second time
        // (a display register's write, the handler's acknowledge, asks for a look at once: display_write's display_due).
        now = std::max({now, vblank_checked, vline_checked});
        u64 lines = 0, first = 0, blank_start = 0;
        const bool mode = crtc_lines(lines, first, blank_start);
        if (!frame_num) return true;
        // In time into the frames (frame_time's units), the frame frame_num long.
        const u64 at = frame_time(now);
        const u64 vblank_offset = mode ? blank_start * frame_num / lines : 0;
        const u32 mask_at = (INT_MASK - DISPLAY_BASE) / 4;
        const u32 mask = display_written[mask_at] ? std::byteswap(display[mask_at]) : 0;
        if (crossed(frame_time(vblank_checked), at, vblank_offset, frame_num)) {
            vblanks_unseen += vblank_occurred && (mask & 1);
            vblank_occurred = true;
            blank = true;
            vblank_raise = mask & 1;
            const u64 n = (at + frame_num - vblank_offset) / frame_num, was = (frame_time(vblank_checked) + frame_num - vblank_offset) / frame_num;
            ++vblanks, vblanks_merged += n - was - 1;
            vblank_at = machine_time(vblank_offset + (n - 1) * frame_num);
        }
        vblank_checked = now;
        u64 due = next_after(at, vblank_offset, frame_num);
        u64 vline_offset = 0;
        if (mode && vline_frame_offset(lines, first, blank_start, vline_offset)) {
            if (crossed(frame_time(vline_checked), at, vline_offset, frame_num)) {
                vline_occurred = true;
                vline_raise = mask & 0x10;
            }
            due = std::min(due, next_after(at, vline_offset, frame_num));
        }
        display_due.store(machine_time(due));
        vline_checked = now;
    }
    const auto raise = [&](const char *what) {
        if (!graphics_interrupt) {
            std::snprintf(why, why_size, "Xenos GPU: a %s interrupt with no graphics interrupt connected", what);
            return false;
        }
        return graphics_interrupt(machine, why, why_size);
    };
    // The host GPU's device lost: the machine stops, at a vertical blank, with the renderer's word for it.
    if (blank && !ahead && cp.renderer.lost && cp.renderer.lost(cp.renderer.context, why, why_size)) return false;
    if (vblank_raise && !raise("vertical blank")) return false;
    if (vline_raise && !raise("line compare")) return false;
    return true;
}

bool core::field_at(u64 now, flip_catcher::field &f) const {
    const display_hold hold(*this);
    u64 lines = 0, first = 0, blank_start = 0;
    if (!frame_num || !crtc_lines(lines, first, blank_start) || blank_start <= first) return false;
    const u64 at = frame_time(now), start = first * frame_num / lines, half = (blank_start - first) * frame_num / lines / 2;
    // The last one at or before now, until that field's hard deadline; then the next.
    u64 field = next_after(at, start, frame_num);
    if (field >= frame_num && at < field - frame_num + half) field -= frame_num;
    f = {machine_time(field), machine_time(field + half), machine_time(field + frame_num)};
    return true;
}

bool core::vblank_pending() const {
    const display_hold hold(*this);
    return vblank_occurred;
}

// The line compare's line as an offset into the frame: the desktop line (+0x6538 bits 0-12) less
// the viewport's start, through the scaler (the viewport's height over the active lines), from the
// first active line. False where none is set or the line is never scanned.
bool core::vline_frame_offset(u64 lines, u64 first, u64 blank_start, u64 &offset) const {
    const u32 vline_at = (VLINE_START_END - DISPLAY_BASE) / 4, view_at = (VIEWPORT_SIZE - DISPLAY_BASE) / 4,
              start_at = (VIEWPORT_START - DISPLAY_BASE) / 4;
    if (!display_written[vline_at]) return false;
    const u64 at = std::byteswap(display[vline_at]) & 0x1fff;
    const u64 view_y = display_written[start_at] ? std::byteswap(display[start_at]) & 0x1fff : 0;
    const u64 height = display_written[view_at] ? std::byteswap(display[view_at]) & 0x3fff : 0;
    u64 line = at;
    if (height && blank_start > first) {
        if (at < view_y) return false;
        // The first CRTC line whose viewport line (line_counter's) reaches it.
        line = first + ((at - view_y) * (blank_start - first) + height - 1) / height;
        line %= lines;
    } else if (line >= lines) {
        return false;
    }
    offset = line * frame_num / lines; // in frame_time's units
    return true;
}

// The display line counter (+0x6530) at a machine time: where the time falls in its frame, across the
// programmed vertical total (owner's decision, 2026-12-02: derived from the time, not counted).
// Once the mode set has written the active lines (+0x6014: the first in bits 16-28, the end in bits
// 0-12) and the viewport (+0x6584, its height in bits 0-11), it is in the viewport's lines: 0 at the
// first active line, the viewport's height at the active picture's end, on through the blank.
// In desktop lines, the viewport's start (+0x6580 bits 0-12) added, as AVIVO counts its line
// compare (xf86-video-ati's RADEONWaitForVLine: "on pre-r5xx vline starts at CRTC scanout", the r5xx
// and later's lines the desktop's); that this counter, which no source names beyond Xenia's
// D1MODE_V_COUNTER, counts the same lines is inferred from its readers: the kernel's flip (1888: 0x80093F00) waits for it to reach the
// viewport's height, bootanim's present (0x98021440) takes it as a share of that height, and the
// kernel's line compare (+0x6538) is 676-677 on a 720-line viewport. On a 480-line mode, counted in
// output lines it never got there, and the flip spun for ever. `lines`: the vertical total.
u64 core::line_counter(u64 now, u64 &lines) const {
    // In the numbers the kernel writes and reads (the CPU's view: these registers' lanes swapped,
    // as with every register here).
    lines = (std::byteswap(display[(V_TOTAL - DISPLAY_BASE) / 4]) & 0x3fff) + 1ull;
    u64 line = frame_time(now) % frame_num * lines / frame_num;
    const u32 blank_at = (V_BLANK - DISPLAY_BASE) / 4, view_at = (VIEWPORT_SIZE - DISPLAY_BASE) / 4;
    if (display_written[blank_at] && display_written[view_at]) {
        const u32 blank = std::byteswap(display[blank_at]);
        const u64 first = (blank >> 16) & 0x1fff, end = blank & 0x1fff, height = std::byteswap(display[view_at]) & 0xfff;
        if (end > first && first < lines && height) {
            const u32 start_at = (VIEWPORT_START - DISPLAY_BASE) / 4;
            const u64 view_y = display_written[start_at] ? std::byteswap(display[start_at]) & 0x1fff : 0;
            line = view_y + (line + lines - first) % lines * height / (end - first);
            report_unmodelled("xbox360 Xenos GPU", "display line counter (+0x6530): in the viewport's lines (+0x6584), 0 at the first active line (+0x6014; inferred from its readers)",
                              height);
        }
    }
    report_unmodelled("xbox360 Xenos GPU", "display line counter (+0x6530): derived from the time in the frame, over the vertical total (+0x6010 + 1), by lines", static_cast<u32>(lines));
    return line;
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

// What CB 8192's script does (steps 744-817, called four times): it writes a setting such as
// FAF306h to both channels' control registers, then the same with its low three bits clear. For
// each channel it then writes 200h, 0 and 100h to the control register, reading the readback
// register after each, and rebuilds bits 8-9 and 12-23 of the setting from what it reads:
//   select 200h: readback bits 0-3 are the setting's bits 20-23;
//   select 0:    bits 0-3 are bits 16-19 inverted, bit 4 is bit 9;
//   select 100h: bits 0-3 are bits 12-15, bit 4 is bit 8.
// A mismatch retries, five times, then reports error 15159Ah. The register's behaviour is inferred
// from that check alone: the setting is loaded by a write whose low three bits are 6 (every
// setting CB writes ends 306h), and bits 8-9 of the control register choose what the readback
// shows. No document gives either.
// The display block's registers (+0x6000-0x65FF), under its own lock.
bool core::display_read(u32 offset, u32 &value, u64 now, char *why, size_t why_size) {
    const display_hold hold(*this);
    const u32 i = (offset - DISPLAY_BASE) / 4;
    if (offset & 3) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: an unaligned display register read", offset);
        return false;
    }
    if (offset == V_COUNTER) {
        // The line the display is scanning: where the machine's time falls in its frame, across
        // the programmed vertical total (owner's decision, 2026-12-02: derived from the time,
        // not counted). The kernel reads bits 0-13; the others have no source and read 0.
        const u32 total_at = (V_TOTAL - DISPLAY_BASE) / 4;
        if (!display_written[total_at]) {
            std::snprintf(why, why_size, "Xenos GPU +0x%x (the display's line counter) read with no vertical total (+0x%x) programmed", offset, V_TOTAL);
            return false;
        }
        if (!frame_num) {
            std::snprintf(why, why_size, "Xenos GPU +0x%x (the display's line counter) read with no frame length set", offset);
            return false;
        }
        u64 lines = 0;
        value = std::byteswap(static_cast<u32>(line_counter(now, lines) & 0x3fff));
        return true;
    }
    if (offset == VBLANK_STATUS || offset == VLINE_STATUS) {
        // Bit 0: the event since the last acknowledge; bit 12 (AVIVO's STAT): in the vertical
        // blank now, or on the line compare's line now. Bit 16 (the interrupt) is not modelled.
        u64 lines = 0, first = 0, blank_start = 0;
        bool now_in = false;
        if (crtc_lines(lines, first, blank_start)) {
            const u64 line = frame_time(now) % frame_num * lines / frame_num;
            if (offset == VBLANK_STATUS) {
                now_in = blank_start > first ? line >= blank_start || line < first : false;
            } else {
                u64 offset_in_frame = 0;
                if (vline_frame_offset(lines, first, blank_start, offset_in_frame)) now_in = line == offset_in_frame * lines / frame_num;
            }
        }
        value = std::byteswap(((offset == VBLANK_STATUS ? vblank_occurred : vline_occurred) ? 1u : 0u) | (now_in ? 0x1000u : 0u));
        return true;
    }
    if (offset == INT_STATUS) {
        // The summary: bit 0 the vertical blank, bit 16 the line compare (the kernel's DPC,
        // 0x8009DB6C, tests these two).
        value = std::byteswap((vblank_occurred ? 1u : 0u) | (vline_occurred ? 0x10000u : 0u));
        return true;
    }
    if (!display_written[i]) {
        // Read before written: the kernel reads some before its mode set writes them (1888: the
        // frame buffer flip's vertical blank wait, 0x80093F00, the viewport size; 0x80095578,
        // the surface's edges). 0 by the owner's decision.
        report_unmodelled("xbox360 Xenos GPU: a display register read before written, 0 (no source for its power-on value; owner's decision), by offset",
                          "+0x6000-0x65FF", offset);
        value = 0;
        return true;
    }
    value = display[i];
    return true;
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

u64 core::frame_end_after(u64 now) const {
    const display_hold hold(*this);
    return machine_time((frame_time(now) / frame_num + 1) * frame_num);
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
