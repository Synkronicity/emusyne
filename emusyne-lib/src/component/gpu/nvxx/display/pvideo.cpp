#include <type_traits>
#include <vector>
#include "pvideo.h"
#include <algorithm>

namespace NVxx {
const std::array<u32 video_overlay::bank::*, 12> video_overlay::fields{
    &bank::base, &bank::limit, &bank::luminance, &bank::chrominance,
    &bank::offset, &bank::size_in, &bank::point_in, &bank::ds_dx,
    &bank::dt_dy, &bank::point_out, &bank::size_out, &bank::format};
i32 video_overlay::field(u32 offset) {
    // Twelve adjacent bank pairs, two DWORDs per field.
    if (offset < 0x900 || offset > 0x95c) return -1;
    return static_cast<i32>((offset - 0x900) / 8);
}

bool video_overlay::read(u32 offset, u8 width, u32 &value) const {
    if (width != 4 || (offset & 3)) return false;
    const i32 slot = field(offset);
    if (slot >= 0) {
        const auto &b = buffers[(offset >> 2) & 1];
        if (!(b.configured & (1u << slot))) return false;
        value = b.*fields[slot];
        return true;
    }
    switch (offset) {
        case 0x088: value = burst; return true;
        case 0x08c: value = watermark; return true;
        case 0x100: value = pending; return true;
        case 0x140: value = enable; return true;
        case 0x700: value = submitted; return true;
        case 0x704: value = stop; return true;
        case 0xb00: if (!color_key_written) return false; value = color_key; return true;
        default: return false;
    }
}

bool video_overlay::displayable(const bank &b) {
    constexpr u32 known_format = 0x1fff | 0x30000 | 0x100000 | 0x1000000; // pitch, colour, display, matrix
    return b.configured == 0xfff && !(b.format & ~known_format) && ((b.format >> 16) & 3) < 2 &&
           b.luminance == 0x1000 && b.chrominance == 0x1000;
}

namespace {
u32 clamp_byte(i32 v) { return static_cast<u32>(v < 0 ? 0 : v > 255 ? 255 : v); }

// ITU-R BT.601 or BT.709 (FORMAT bit 24), studio swing, to full-range RGB: the standard 8.8
// fixed-point coefficients (1.164, 1.596, 0.391, 0.813, 2.018 and 1.164, 1.793, 0.213, 0.533, 2.112).
u32 rgb_of(i32 y, i32 u, i32 v, bool bt709) {
    const i32 c = 298 * (y - 16), d = u - 128, e = v - 128;
    const i32 r = bt709 ? c + 459 * e : c + 409 * e;
    const i32 g = bt709 ? c - 55 * d - 136 * e : c - 100 * d - 208 * e;
    const i32 b = bt709 ? c + 541 * d : c + 516 * d;
    return 0xff000000u | clamp_byte((r + 128) >> 8) << 16 | clamp_byte((g + 128) >> 8) << 8 | clamp_byte((b + 128) >> 8);
}
}

// Each displayed pixel samples the image nearest its source point: POINT_IN in 1/16 texel (S bits
// 14:0, T bits 31:17 in eighths, as the register keeps them) plus the output offset times DS_DX or
// DT_DY (12.20). A 4:2:2 pair shares its chroma. With DISPLAY (FORMAT bit 20) the overlay shows only
// where the framebuffer's RGB is COLOR_KEY's.
bool video_overlay::place(u64 memory_size, u32 width, u32 height, placement &p) const {
    if (shown < 0) return false;
    const bank &b = buffers[shown];
    // The shown bank is read as the display scans it, so software turns the overlay off by
    // rewriting it: Xbox Direct3D sets SIZE_IN to all ones (and OFFSET, POINT_IN and BASE to 0),
    // without a STOP or another submission, once its movie ends.
    if (b.size_in == 0xffffffffu) return false;
    p.b = &b;
    p.in_w = b.size_in & 0x7ff;
    p.in_h = (b.size_in >> 16) & 0x7ff;
    p.out_x = b.point_out & 0xfff;
    p.out_y = (b.point_out >> 16) & 0xfff;
    p.out_w = b.size_out & 0xfff;
    p.out_h = (b.size_out >> 16) & 0xfff;
    p.pitch = b.format & 0x1fff;
    if (!p.in_w || !p.in_h || !p.out_w || !p.out_h || !p.pitch || p.out_x >= width || p.out_y >= height) return false;
    p.out_w = std::min(p.out_w, width - p.out_x);
    p.out_h = std::min(p.out_h, height - p.out_y);
    p.source = static_cast<u64>(b.base) + b.offset;
    p.end = std::min<u64>(memory_size, static_cast<u64>(b.base) + b.limit + 1);
    p.s0 = static_cast<u64>(b.point_in & 0x7fff) << 16;
    p.t0 = static_cast<u64>(b.point_in >> 17) << 17;
    return true;
}

u32 video_overlay::placement::column(u32 x) const {
    return std::min<u32>(static_cast<u32>((s0 + static_cast<u64>(x) * b->ds_dx) >> 20), in_w - 1);
}

u32 video_overlay::placement::row(u32 y) const {
    return std::min<u32>(static_cast<u32>((t0 + static_cast<u64>(y) * b->dt_dy) >> 20), in_h - 1);
}

void video_overlay::composite(const frame &f) const {
    placement p;
    if (!f.memory || !f.out || !place(f.memory_size, f.width, f.height, p)) return;
    const u32 format = p.b->format;
    const bool yuyv = ((format >> 16) & 3) == 1, keyed = (format >> 20) & 1, bt709 = (format >> 24) & 1;
    const u32 key = color_key & 0xffffff;
    thread_local std::vector<u32> columns;
    columns.resize(p.out_w);
    for (u32 x = 0; x < p.out_w; ++x) columns[x] = p.column(x);
    const auto rows = [&](auto yuyv_c, auto keyed_c, auto bt709_c) {
        constexpr bool YUYV = decltype(yuyv_c)::value, KEYED = decltype(keyed_c)::value, BT709 = decltype(bt709_c)::value;
        for (u32 y = 0; y < p.out_h; ++y) {
            const u64 line = p.source + static_cast<u64>(p.row(y)) * p.pitch;
            u32 *out = f.out + static_cast<size_t>(p.out_y + y) * f.stride + p.out_x;
            for (u32 x = 0; x < p.out_w; ++x) {
                if (KEYED && (out[x] & 0xffffff) != key) continue;
                const u32 column = columns[x];
                const u64 at = line + static_cast<u64>(column & ~1u) * 2;
                if (at + 4 > p.end) continue;
                const u8 *px = f.memory + at;
                const i32 y0 = YUYV ? px[0] : px[1], u = YUYV ? px[1] : px[0], y1 = YUYV ? px[2] : px[3], v = YUYV ? px[3] : px[2];
                out[x] = rgb_of(column & 1 ? y1 : y0, u, v, BT709);
            }
        }
    };
    const auto with_bt709 = [&](auto yuyv_c, auto keyed_c) {
        if (bt709) rows(yuyv_c, keyed_c, std::true_type{});
        else rows(yuyv_c, keyed_c, std::false_type{});
    };
    const auto with_keyed = [&](auto yuyv_c) {
        if (keyed) with_bt709(yuyv_c, std::true_type{});
        else with_bt709(yuyv_c, std::false_type{});
    };
    if (yuyv) with_keyed(std::true_type{});
    else with_keyed(std::false_type{});
}

bool video_overlay::source_span(u64 memory_size, u64 &begin, u64 &end) const {
    placement p;
    if (!place(memory_size, 0x1000, 0x1000, p) || p.source >= p.end) return false;
    begin = p.source;
    end = std::min(p.end, p.source + static_cast<u64>(p.in_h - 1) * p.pitch + static_cast<u64>((p.in_w - 1) & ~1u) * 2 + 4);
    return true;
}

video_overlay::sealed video_overlay::seal(const u8 *memory, u64 memory_size, u32 width, u32 height) const {
    sealed s;
    placement p;
    if (!memory || !place(memory_size, width, height, p)) return s;
    s.shown = true;
    s.format = p.b->format;
    s.color_key = color_key & 0xffffff;
    s.out_x = p.out_x;
    s.out_y = p.out_y;
    s.out_w = p.out_w;
    s.out_h = p.out_h;
    s.columns.resize(p.out_w);
    for (u32 x = 0; x < p.out_w; ++x) s.columns[x] = p.column(x);
    s.rows.resize(p.out_h);
    for (u32 y = 0; y < p.out_h; ++y) s.rows[y] = p.row(y);
    s.source_stride = p.pitch;
    u64 begin = 0, end = 0;
    if (source_span(memory_size, begin, end)) {
        s.source.assign(memory + begin, memory + end);
        s.source_bytes = static_cast<u32>(end - begin);
    }
    return s;
}

void video_overlay::vblank() {
    // STOP drops the banks submitted with it, whose bits clear unshown; Prince of Persia: The Two
    // Thrones submits one more after stopping its intro movie and waits for that bit.
    if (stop & 1) {
        shown = -1;
        submitted = 0;
        return;
    }
    if (!submitted) return;
    const u8 bank = (submitted & 0x11) == 0x11 ? latest : (submitted & 0x10) ? 1 : 0;
    shown = bank;
    const u32 bit = bank ? 0x10u : 1u;
    submitted &= ~bit;
    pending |= bit;
    ++frames_shown;
}

bool video_overlay::write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    const i32 slot = field(offset);
    if (slot >= 0) {
        auto &b = buffers[(offset >> 2) & 1];
        b.*fields[slot] = value;
        b.configured |= 1u << slot;
        return true;
    }
    switch (offset) {
        case 0x088: burst = value; return true;
        case 0x08c: watermark = value; return true;
        case 0x100: pending &= ~(value & buffer_events); return true;
        case 0x140: enable = value & buffer_events; return true;
        case 0x700:
            if (value & ~buffer_events) return false;
            for (i32 slot = 0; slot < 2; ++slot) if ((value & (slot ? 0x10 : 1)) && !displayable(buffers[slot])) return false;
            if (value & (value ^ submitted) & 0x10) latest = 1;
            else if (value & (value ^ submitted) & 1) latest = 0;
            submitted = value;
            return true;
        case 0x704:
            if (value > 1) return false;
            stop = value;
            return true;
        case 0xb00: color_key = value; color_key_written = true; return true;
        default: return false;
    }
}
}
