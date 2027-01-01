// Xenos's display controller: its timing registers, the lines and vertical blanks they give, what the scan-out reads.
#include <algorithm>
#include <bit>
#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_gpu.h"
#include "xenos_display_registers.h"

namespace XBOX360::GPU {

namespace {
// Whether an event at `offset` into each frame of `period` cycles falls in (from, to].
bool crossed(u64 from, u64 to, u64 offset, u64 period) {
    return to > from && (to + period - offset) / period != (from + period - offset) / period;
}

// The first such event after `now`.
u64 next_after(u64 now, u64 offset, u64 period) { return offset + (now + period - offset) / period * period; }
} // namespace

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

u64 core::frame_end_after(u64 now) const {
    const display_hold hold(*this);
    return machine_time((frame_time(now) / frame_num + 1) * frame_num);
}
} // namespace XBOX360::GPU
