#pragma once
#include "helpers/int.h"
#include "pgraph/pgraph.h"
#include "display/scanout.h"
#include "display/pvideo.h"
#include "texture/format.h"
#include "component/gpu/coherence/source_check.h"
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

struct command_spares {
    static constexpr size_t kept = 3;
    std::mutex lock;
    std::vector<std::vector<graphics::render_command>> lists;
    static constexpr size_t raw_kept = 8192;
    std::vector<std::vector<u8>> raw;
    std::vector<std::vector<u32>> raw_indices;
    std::vector<std::vector<graphics::draw_capture_t::draw_part>> parts;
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
// R5G6B5 (3), the 8:8:8 formats with an X or X1A7 byte (4-7) and A8R8G8B8 (8).
inline u32 surface_bytes(u32 format) {
    const u32 color = format & 0xf;
    return color >= 1 && color <= 3 ? 2 : color >= 4 && color <= 8 ? 4 : 0;
}

// COLOR_CLEAR_VALUE is a pixel in the surface's colour format: X1R5G5B5 (1, 2) and R5G6B5 (3)
// in its low 16 bits, the 8:8:8 formats in its low 24 with seven bits of alpha above them for
// X1A7R8G8B8 (6, 7) and eight for A8R8G8B8 (8). A format without alpha clears it opaque.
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
    const u32 bytes = surface_bytes(surface_format);
    if (!bytes || block_bytes(texture_color) || texture_color == 0x0b ||
        (texture_color >= 0x2a && texture_color <= 0x31))
        return false;
    // A 16-bit target's image holds its colors, not its bits: only its own layout reads it, R5G6B5 (5, 11h) over
    // R5G6B5 and A1R5G5B5 (2, 10h) or X1R5G5B5 (3, 1Ch) over X1R5G5B5. Another 16-bit format reads its memory.
    if (bytes == 2)
        return (surface_format & 0xf) == 3 ? texture_color == 0x05 || texture_color == 0x11
                                           : texture_color == 0x02 || texture_color == 0x10 || texture_color == 0x03 ||
                                                 texture_color == 0x1c;
    return texel_bytes(texture_color) == bytes;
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

inline u32 surface_width(const graphics::surface_t &state) {
    return (state.clip_w ? state.clip_x + state.clip_w : 640) * samples_across(state.format);
}

inline u32 surface_height(const graphics::surface_t &state) {
    return (state.clip_h ? state.clip_y + state.clip_h : 480) * samples_down(state.format);
}

// SET_SURFACE_FORMAT bits 11:8 lay a colour target's pixels out in memory: 1 in rows at the surface
// pitch, 2 swizzled over 2^u by 2^v texels (bits 23:16 and 31:24). The pixels do not depend on it,
// nor on the sample mode in bits 15:12, as each sample is a pixel in memory; the Xbox kernel clears
// its logo's render target as rows, then draws it swizzled.
inline u32 target_format(u32 format) { return format & ~0xff00u; }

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
    u64 draws{}, same_state_joins{}, compared_joins{};
    void resend_texture(const texture_key &key) {
        if (auto found = textures.find(key); found != textures.end()) found->second.resend = true;
    }

private:
    struct texture_record {
        u64 content{};
        u64 used{}, bytes{};
        bool resend{};
        u64 stamp{};
    };
    struct texture_read {
        texture_key key;
        u64 physical{}, bytes{}, palette{};
        u32 palette_bytes{};
        u64 content{};
    };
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
    void read_textures(core &gpu, render_batch &batch);
    void add_display(core &gpu, render_batch &batch);
};
}
