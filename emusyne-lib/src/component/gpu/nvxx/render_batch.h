#pragma once
#include "helpers/int.h"
#include "pgraph/pgraph.h"
#include "display/scanout.h"
#include "display/pvideo.h"
#include "spare_budget.h"
#include "texture/format.h"
#include "component/gpu/coherence/source_check.h"
#include <algorithm>
#include <array>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NVxx {
struct core;

using coherence::hash_memory;

struct texture_key {
    u32 offset{}, format{}, control1{}, image_rect{}, palette{};
    bool operator==(const texture_key &) const = default;
};
struct texture_key_hash {
    size_t operator()(const texture_key &k) const {
        u64 h = k.offset | (static_cast<u64>(k.format) << 32);
        h ^= static_cast<u64>(k.control1) * 0x9e3779b97f4a7c15ull;
        h ^= static_cast<u64>(k.image_rect) * 0xbf58476d1ce4e5b9ull;
        h ^= static_cast<u64>(k.palette) * 0x94d049bb133111ebull;
        return static_cast<size_t>(h ^ (h >> 32));
    }
};
texture_key texture_key_of(const graphics::tex_stage_t &stage);
// A texture's bytes by XXH3-128 over them, seeded with their count: what names a version of a texture.
struct texture_content {
    u64 low{}, high{};
    bool operator==(const texture_content &) const = default;
};
texture_content texture_content_of(const std::vector<u8> &bytes);

struct command_spares {
    static constexpr size_t kept = 3;
    std::mutex lock;
    std::vector<std::vector<graphics::render_command>> lists;
    static constexpr size_t raw_kept = 8192;
    std::vector<std::vector<u8>> raw;
    std::vector<std::vector<u32>> raw_indices;
    spare_budget budget;
    std::vector<std::vector<graphics::draw_capture_t::draw_part>> parts;
#if defined(NVXX_KEPT_VERTICES)
    std::vector<graphics::raw_run_table> raw_tables;
#endif
};

struct render_batch {
    render_batch() = default;
    render_batch(render_batch &&) = default;
    render_batch &operator=(render_batch &&) = default;
    ~render_batch();
    void decode_draws(std::vector<std::array<f32, 4>> *into = nullptr, raw_layout *raw = nullptr, bool cpu_too = false);
    void give_back_raw();
    void give_back_raw(std::vector<std::vector<u8>> &raw, std::vector<std::vector<u32>> &raw_indices, bool draws);
    std::vector<graphics::render_command> commands;
#if defined(NVXX_KEPT_VERTICES)
    graphics::raw_run_table raw_table;
#endif
    bool debug{};
    f32 fog_carry{}; // oFog as the batches before left it (NVxx_renderer::carried_fog)
    std::shared_ptr<command_spares> spares;
    struct overlay_source {
        graphics::surface_t state;
        u64 base{}, memory_size{};
        bool dithered{};
    };
    struct texture_image {
        texture_key key;
        std::vector<u8> bytes;
        u64 base{};
        std::vector<overlay_source> overlays;
    };
    std::vector<texture_image> textures;
    // A texture's bytes from command `command` on, by command (render_source::add_snapshots): the draws before it
    // read the bytes the CPU then wrote over.
    struct texture_switch {
        u32 command{};
        texture_image image;
        texture_content content;
    };
    std::vector<texture_switch> texture_switches;
    // The stages (bit n: stage n) of a command that sample a texture's snapshot: memory then held no target's
    // pixels (core::keep_texture_reads), so they read the snapshot's bytes, whatever memory holds now.
    std::vector<std::pair<u32, u8>> kept_stages;
    // A draw's raw vertex bytes (commands[command]'s, from raw_at) that memory at base held, the overlays' pixels to
    // compose over them before the draw is decoded (core::gather_composed).
    struct vertex_overlay {
        u32 command{}, raw_at{}, bytes{};
        u64 base{};
        std::vector<overlay_source> overlays;
    };
    std::vector<vertex_overlay> vertex_overlays;
    std::vector<texture_key> evictions;
    // PCRTC's start, the CRTC's geometry
    struct display_state {
        u32 start{};
        scanout_geometry geometry{};
        graphics::surface_t surface{};
        bool memory_changed{};
        std::vector<u8> memory;
    } display;
    struct target {
        graphics::surface_t state;
        u32 width{}, height{};
        bool dithered{};
        std::vector<u8> memory;
        u32 memory_pitch{};
        bool memory_newest{};
        bool store{true};
        std::vector<overlay_source> overlays;
        u64 memory_base{};
        u32 memory_type{};
    };
    std::vector<target> targets;
    std::vector<u8> sampled_targets;
};

struct display_frame {
    u64 sequence{};
    scanout_geometry geometry{};
    bool from_target{};
    graphics::surface_t target{};
    bool quantize{}, dithered{};
    std::vector<u8> memory;
    u32 memory_stride{};
    // Tomb Raider: Legend clears its 640x480 front buffers once and draws each frame
    // into a 640x448 target 16 rows into one.
    struct layer {
        graphics::surface_t target{};
        i32 x{}, y{};
        bool dithered{};
    };
    static constexpr u32 max_layers = 4;
    std::vector<layer> layers;
    video_overlay::sealed overlay;
    bool overlay_free{}; // The DAC's gamma ramp: entry n's red, green and blue are 3n..3n+2.
    bool ramp_on{};
    std::array<u8, 768> ramp{};
};

// The Xbox's TV surface holds X8R8G8B8 words.
inline u32 scanout_rgba(u32 x8r8g8b8) {
    return 0xff000000u | (x8r8g8b8 & 0xff00u) | (x8r8g8b8 >> 16 & 0xffu) | (x8r8g8b8 & 0xffu) << 16;
}

// Bytes per pixel of the colour surfaces by SET_SURFACE_FORMAT bits 3:0: X1R5G5B5 (1, 2),
// R5G6B5 (3), the 8:8:8 formats with an X or X1A7 byte (4-7), A8R8G8B8 (8), B8 (9) and G8B8 (0Ah).
inline u32 surface_bytes(u32 format) {
    const u32 color = format & 0xf;
    return color >= 1 && color <= 3 ? 2 : color >= 4 && color <= 8 ? 4 : color == 9 ? 1 : color == 10 ? 2 : 0;
}

// B8 (9) and G8B8 (0Ah) targets store some of the color channels: B8 its blue in its one byte, G8B8 blue in byte 0
// and green in byte 1. Their images hold those channels where every target's does.
inline bool narrow_target(u32 format) {
    const u32 color = format & 0xf;
    return color == 9 || color == 10;
}

// The texture formats that read a B8 or G8B8 target's bytes as channels of their own read its image: over B8, Y8
// (00h, 13h) the byte as luminance, alpha 1, AY8 (01h, 1Bh) as luminance and alpha, A8 (19h, 1Fh) as alpha over
// white; over G8B8, G8B8 (17h, 28h) blue in red and blue and green in green and alpha, R8B8 (29h, swizzled) green in
// red and alpha and blue in green and blue, A8Y8 (1Ah, 20h) blue as luminance and green as alpha. channel_of names
// the image channel each of the texel's red, green, blue and alpha takes (1 green, 2 blue, 4 one). The result is
// which of the target's views that is, 1 to 3; 0 for any other format, which reads the target's memory.
inline u32 narrow_target_view(u32 texture_color, u32 surface_format, u8 (&channel_of)[4]) {
    const auto take = [&](u8 r, u8 g, u8 b, u8 a, u32 view) {
        channel_of[0] = r;
        channel_of[1] = g;
        channel_of[2] = b;
        channel_of[3] = a;
        return view;
    };
    if ((surface_format & 0xf) == 9) switch (texture_color) {
            case 0x00: case 0x13: return take(2, 2, 2, 4, 1);
            case 0x01: case 0x1b: return take(2, 2, 2, 2, 2);
            case 0x19: case 0x1f: return take(4, 4, 4, 2, 3);
            default: return 0;
        }
    if ((surface_format & 0xf) == 10) switch (texture_color) {
            case 0x17: case 0x28: return take(2, 1, 2, 1, 1);
            case 0x29: return take(1, 2, 2, 1, 2);
            case 0x1a: case 0x20: return take(2, 2, 2, 1, 3);
            default: return 0;
        }
    return 0;
}

// COLOR_CLEAR_VALUE is a pixel in the surface's colour format: X1R5G5B5 (1, 2) and R5G6B5 (3)
// in its low 16 bits, the 8:8:8 formats in its low 24 with seven bits of alpha above them for
// X1A7R8G8B8 (6, 7) and eight for A8R8G8B8 (8). A format without alpha clears it opaque. B8 (9)
// takes its blue from bits 7:0 and G8B8 (0Ah) its green from bits 15:8 as well, where the 8:8:8
// formats have them.
inline void clear_color_rgba(u32 surface_format, u32 value, f32 rgba[4]) {
    const u32 color = surface_format & 0xf;
    if (color == 1 || color == 2 || color == 3) {
        const u32 green_bits = color == 3 ? 6 : 5, red_shift = 5 + green_bits;
        rgba[0] = static_cast<f32>((value >> red_shift) & 31) / 31.f;
        rgba[1] = static_cast<f32>((value >> 5) & ((1u << green_bits) - 1)) / static_cast<f32>((1u << green_bits) - 1);
        rgba[2] = static_cast<f32>(value & 31) / 31.f;
        rgba[3] = 1.f;
    } else {
        rgba[0] = static_cast<f32>((value >> 16) & 255) / 255.f;
        rgba[1] = static_cast<f32>((value >> 8) & 255) / 255.f;
        rgba[2] = static_cast<f32>(value & 255) / 255.f;
        rgba[3] = color == 8           ? static_cast<f32>(value >> 24) / 255.f
                  : color == 6 || color == 7 ? static_cast<f32>((value >> 24) & 0x7f) / 127.f : 1.f;
    }
}

// texture colour format: TEX_FORMAT bits 15:8
inline bool texture_reads_target(u32 texture_color, u32 surface_format) {
    switch (surface_format & 0xf) {
        // A 16-bit target's image holds its colors, not its bits: only its own layout reads it, R5G6B5 (5, 11h) over
        // R5G6B5 and A1R5G5B5 (2, 10h) or X1R5G5B5 (3, 1Ch) over X1R5G5B5. Another 16-bit format reads its memory.
        case 1: case 2:
            return texture_color == 0x02 || texture_color == 0x10 || texture_color == 0x03 || texture_color == 0x1c;
        case 3: return texture_color == 0x05 || texture_color == 0x11;
        // A 32-bit target: any 32-bit color format, not the X8_Y24 depth ones (2Eh, 2Fh).
        case 4: case 5: case 6: case 7: case 8:
            return texel_bytes(texture_color) == 4 && texture_color != 0x2e && texture_color != 0x2f;
        case 9: case 10: {
            u8 channel_of[4];
            return narrow_target_view(texture_color, surface_format, channel_of) != 0;
        }
        default: return false;
    }
}

// SET_SURFACE_FORMAT bits 15:12 multisample a target: 1 (CENTER_CORNER_2) takes two samples a pixel
// side by side, 2 (SQUARE_OFFSET_4) four in a square, and each sample is a pixel of the target in
// memory. Clips, clear rectangles and the positions draws produce stay in pixels; a resolve pass
// filters the samples down afterwards.
inline u32 samples_across(u32 format) {
    const u32 mode = (format >> 12) & 0xf;
    return mode == 1 || mode == 2 ? 2 : 1;
}

inline u32 samples_down(u32 format) { return ((format >> 12) & 0xf) == 2 ? 2 : 1; }

// A target reaches as far as its clip; a swizzled one ends at its own 2^u by 2^v texels whatever the clip says
// (nxdk_pgraph_tests draws into a 256x256 texture under the screen's clip).
inline u32 surface_width(const graphics::surface_t &state) {
    const u32 width = (state.clip_w ? state.clip_x + state.clip_w : 640) * samples_across(state.format);
    return state.type == 2 ? std::min(width, 1u << ((state.format >> 16) & 0x1f)) : width;
}

inline u32 surface_height(const graphics::surface_t &state) {
    const u32 height = (state.clip_h ? state.clip_y + state.clip_h : 480) * samples_down(state.format);
    return state.type == 2 ? std::min(height, 1u << ((state.format >> 24) & 0x1f)) : height;
}

// SET_SURFACE_FORMAT bits 11:8 lay a colour target's pixels out in memory: 1 in rows at the surface
// pitch, 2 swizzled over 2^u by 2^v texels (bits 23:16 and 31:24). The pixels do not depend on it,
// nor on the sample mode in bits 15:12, as each sample is a pixel in memory; the Xbox kernel clears
// its logo's render target as rows, then draws it swizzled.
inline u32 target_format(u32 format) { return format & ~0xff00u; }

// Where a linear target lies inside a larger one's rows, at its pitch and format: the same pixels there. Need for
// Speed: Most Wanted draws the second player's half of the screen into the frame buffer, then treats its colours as a
// 640x240 target at the frame buffer's 240th row. False: it does not.
struct target_rows {
    u32 offset{}, pitch{}, format{}, width{}, height{};
};
inline bool rows_within(const target_rows &inner, const target_rows &outer, u32 &x, u32 &y) {
    const u32 bytes = surface_bytes(inner.format);
    if (!bytes || !inner.pitch || outer.pitch != inner.pitch || inner.offset <= outer.offset ||
        target_format(outer.format) != target_format(inner.format))
        return false;
    const u32 within = inner.offset - outer.offset, row = within / outer.pitch, along = within % outer.pitch;
    if (along % bytes || along / bytes + inner.width > outer.width || row + inner.height > outer.height) return false;
    x = along / bytes;
    y = row;
    return true;
}

inline u64 surface_span(const graphics::surface_t &state, u32 width, u32 height) {
    const u32 bytes = surface_bytes(state.format);
    if (!bytes || !width || !height) return 0;
    if (state.type == 2) {
        const u32 log_u = (state.format >> 16) & 0xff, log_v = state.format >> 24;
        if (log_u > 12 || log_v > 12 || width > (1u << log_u) || height > (1u << log_v)) return 0;
        return (static_cast<u64>(1) << (log_u + log_v)) * bytes;
    }
    if (state.type != 1 || state.pitch < width * bytes) return 0;
    return static_cast<u64>(state.pitch) * (height - 1) + static_cast<u64>(width) * bytes;
}

struct stored_target {
    graphics::surface_t state;
    u32 width{}, height{}, bytes{};
    std::vector<u8> rows;
    std::vector<u32> rgba;
};

struct render_source {
    render_batch take(core &gpu, bool display);
    // A machine has 64 MB.
    static constexpr u64 texture_budget = static_cast<u64>(256) << 20;
    void resend_textures() {
        for (auto &[key, record] : textures) record.resend = true;
    }
    u64 log_unhashed{};
    // The bytes of the textures read at hand-overs that were hashed, and that the RAM write log spared (the end's report).
    u64 texture_bytes_hashed{}, texture_bytes_spared{};
    u64 draws{}, same_state_joins{}, compared_joins{}, kept_textures{};
    void resend_texture(const texture_key &key) {
        if (auto found = textures.find(key); found != textures.end()) found->second.resend = true;
    }

private:
    struct texture_record {
        u64 content{};
        u64 used{}, bytes{};
        bool resend{};
        u64 stamp{};
        // What content was folded from (texture_parts): a hash of each 4 KB page of RAM the texture's bytes lie in, then its
        // palette's. A read the RAM write log does not vouch for whole hashes only the pages written since stamp.
        std::vector<u64> parts;
    };
    struct texture_read {
        texture_key key;
        u64 physical{}, bytes{}, palette{};
        u32 palette_bytes{};
        u64 content{};
        // The record's parts, and which of them the log vouches for (read_textures); empty: every part is hashed.
        std::vector<u64> parts;
        std::vector<u8> vouched;
    };
    static u64 texture_parts(const u8 *memory, u64 memory_size, texture_read &read);
    static constexpr u64 parallel_read_bytes = 256 << 10;
    std::unordered_map<texture_key, texture_record, texture_key_hash> textures;
    std::unordered_set<texture_key, texture_key_hash> seen;
    std::vector<texture_read> reads;
    std::shared_ptr<command_spares> spares = std::make_shared<command_spares>();
    u64 generation{}, kept_bytes{};
    void drop_longest_unused(render_batch &batch);
    bool display_sent{};
    u64 display_content{};
    scanout_geometry display_geometry{};
    void note_texture(core &gpu, const graphics::tex_stage_t &stage);
    bool locate_texture(core &gpu, const graphics::tex_stage_t &stage, texture_read &read) const;
    void add_snapshots(core &gpu, render_batch &batch);
    void read_textures(core &gpu, render_batch &batch);
    void add_display(core &gpu, render_batch &batch);
};
}
