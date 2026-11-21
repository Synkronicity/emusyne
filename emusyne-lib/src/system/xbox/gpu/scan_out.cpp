#include "../xbox_bus.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace XBOX {
void core::scan_out() {
    const auto s = scanned_geometry();
    auto &display = pios.display.display;
    u32 *out = picture_for(s);
    if (gpu.renderer_displays() && gpu.show_frame(s, exact_frame_output, out, display.pixelometry.cols.max_visible,
                                                 display.cur_output_width, display.cur_output_height)) return;
    gpu.settle_memory(s.start, static_cast<u32>(std::min<u64>(static_cast<u64>(s.start) + static_cast<u64>(s.pitch) * s.height, 0xffffffffu)));
    compose_scanout(s);
}

NVxx::scanout_geometry core::scanned_geometry() const {
    auto s = gpu.scanout();
    s.width = std::min(s.width, max_picture_width);
    s.height = std::min(s.height, max_picture_height);
    return s;
}

u32 *core::picture_for(const NVxx::scanout_geometry &s) {
    auto &display = pios.display.display;
    // A CRTC not yet programmed: its power-on registers give 8x1; the Xbox's modes are 640x480
    // and up.
    if (s.width >= 320 && s.height >= 240 && (s.width != display.cur_output_width || s.height != display.cur_output_height)) {
        display.set_visible_area(s.width, s.height);
        display.cur_output_width = s.width;
        display.cur_output_height = s.height;
        std::fprintf(stderr, "[xbox] picture now %ux%u (frame %llu)\n", s.width, s.height, static_cast<unsigned long long>(frames));
        update_display_aspect();
    }
    return static_cast<u32 *>(display.output[display.active_draw_buffer]);
}

void core::display_frame() {
    const auto s = scanned_geometry();
    auto &display = pios.display.display;
    u32 *out = picture_for(s);
    if (gpu.renderer_displays() &&
       gpu.take_display(out, display.pixelometry.cols.max_visible, display.cur_output_width, display.cur_output_height))
        return;
    compose_scanout(s);
}

void core::compose_scanout(const NVxx::scanout_geometry &s) {
    auto &display = pios.display.display;
    u32 *out = static_cast<u32 *>(display.output[display.active_draw_buffer]);
    const u32 width = display.cur_output_width, height = display.cur_output_height;
    const u32 stride = display.pixelometry.cols.max_visible;
    for (u32 y = 0; y < height; ++y) std::fill_n(out + static_cast<size_t>(y) * stride, width, 0xff000000u);
    if (!s.width || !s.height || !s.pitch) return;
    if (!gpu.host.renderer.present || !gpu.host.renderer.present(gpu.host.renderer.context, s.start, s.pitch, width, height, out, stride))
        scan_ram(s, out, stride, width, height);
    if (gpu.pvideo.shown >= 0) {
        const auto &bank = gpu.pvideo.buffers[gpu.pvideo.shown];
        const u64 source = static_cast<u64>(bank.base) + bank.offset;
        const u64 bytes = static_cast<u64>(bank.format & 0x1fff) * ((bank.size_in >> 16) & 0x7ff);
        gpu.settle_memory(static_cast<u32>(std::min<u64>(source, 0xffffffffu)), static_cast<u32>(std::min<u64>(source + bytes, 0xffffffffu)));
        gpu.pvideo.composite({ram_data(), ram_size, out, stride, width, height});
    }
    // The DAC's gamma ramp over all of it.
    std::array<u8, 768> ramp;
    if (!gpu.display_ramp(ramp)) return;
    for (u32 y = 0; y < height; ++y) {
        u32 *row = out + static_cast<size_t>(y) * stride;
        for (u32 x = 0; x < width; ++x) {
            const u32 v = row[x];
            row[x] = 0xff000000u | static_cast<u32>(ramp[(v >> 16 & 255) * 3]) << 16 | static_cast<u32>(ramp[(v >> 8 & 255) * 3 + 1]) << 8 | ramp[(v & 255) * 3 + 2];
        }
    }
}

void core::scan_ram(const NVxx::scanout_geometry &s, u32 *out, u32 stride, u32 width, u32 height) {
    for (u32 y = 0; y < height; ++y) {
        const u32 row = ram_backing_address(s.start + y * s.pitch);
        if (static_cast<u64>(row) + static_cast<u64>(width) * (s.bpp / 8) > ram_size) continue;
        const u8 *src = ram_data() + row;
        u32 *dst = out + static_cast<size_t>(y) * stride;
        for (u32 x = 0; x < width; ++x) {
            if (s.bpp == 32) {
                u32 v;
                std::memcpy(&v, src + x * 4, 4);
                dst[x] = 0xff000000u | v;
                continue;
            }
            const u32 v = static_cast<u32>(src[x * 2]) | static_cast<u32>(src[x * 2 + 1]) << 8;
            const auto wide = [](u32 c, u32 bits) { return (c << (8 - bits)) | (c >> (2 * bits - 8)); };
            const u32 r = s.rgb565 ? wide(v >> 11, 5) : wide((v >> 10) & 31, 5), g = s.rgb565 ? wide((v >> 5) & 63, 6) : wide((v >> 5) & 31, 5), b = wide(v & 31, 5);
            dst[x] = 0xff000000u | r << 16 | g << 8 | b;
        }
    }
}
}
