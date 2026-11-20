#pragma once
#include "helpers/int.h"
#include <array>
#include <vector>

namespace NVxx {
// The video overlay: a second image, YUV, that the display composites over the framebuffer as it
// scans out. Software fills one of two banks and submits it through BUFFER (bit 0 bank 0, bit 4
// bank 1); the next vertical blank takes it for display, clears its bit and raises its interrupt,
// which is how Xbox Direct3D learns an overlay update has been shown. The display keeps showing
// that bank, its registers read live, until another is taken; STOP ends it at the next blank,
// dropping any bank submitted: its bit clears without an interrupt. A bank whose SIZE_IN is all
// ones shows nothing.
struct video_overlay {
    u32 burst{}, watermark{}, pending{}, enable{}, color_key{};
    bool color_key_written{};
    static constexpr u32 buffer_events = 0x11;
    struct bank {
        u32 base{}, limit{}, luminance{}, chrominance{}, offset{}, size_in{}, point_in{};
        u32 ds_dx{}, dt_dy{}, point_out{}, size_out{}, format{};
        u16 configured{};
    };
    std::array<bank, 2> buffers{};
    u32 submitted{}, stop{};
    u8 latest{}; // the bank submitted last, taken when both are waiting
    i32 shown{-1};
    u64 frames_shown{};
    bool irq() const { return (pending & enable & buffer_events) != 0; }
    void vblank();
    // A YUV 4:2:2 colour: UYVY, or YUYV with FORMAT bit 16.
    static bool displayable(const bank &b);
    // The bank's image lies at base + offset; the scanned framebuffer, whose RGB decides the colour key.
    struct frame {
        const u8 *memory{};
        u64 memory_size{};
        u32 *out{};
        u32 stride{}, width{}, height{};
    };
    void composite(const frame &f) const;
    struct sealed {
        bool shown{};
        u32 format{}, color_key{};
        u32 out_x{}, out_y{}, out_w{}, out_h{};
        std::vector<u32> columns, rows;
        std::vector<u8> source;
        u32 source_stride{}, source_bytes{};
    };
    sealed seal(const u8 *memory, u64 memory_size, u32 width, u32 height) const;
    bool source_span(u64 memory_size, u64 &begin, u64 &end) const;
    bool read(u32 offset, u8 width, u32 &value) const;
    bool write(u32 offset, u8 width, u32 value);
private:
    static i32 field(u32 offset);
    static const std::array<u32 bank::*, 12> fields;
    struct placement {
        const bank *b{};
        u32 in_w{}, in_h{}, out_x{}, out_y{}, out_w{}, out_h{}, pitch{};
        u64 source{}, end{}, s0{}, t0{};
        u32 column(u32 x) const;
        u32 row(u32 y) const;
    };
    bool place(u64 memory_size, u32 width, u32 height, placement &p) const;
};
}
