#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#include "helpers/int.h"
#include "component/cpu/x86/x86.h"

namespace PC {

struct glide_vertex {
    f32 x{}, y{}, z{};
    f32 r{}, g{}, b{};
    f32 ooz{}, a{}, oow{};
    struct { f32 sow{}, tow{}, oow{}; } tmu[2];
};
static_assert(sizeof(glide_vertex) == 60, "Glide 2 GrVertex ABI must remain exact");

struct glide_texture {
    struct mip_level {
        u32 lod{}, width{}, height{};
        std::vector<u8> raw{};
        std::vector<u32> rgba{};
    };

    u32 id{}, address{}, width{}, height{}, format{};
    u32 mipmap_mode{}, small_lod{}, large_lod{}, aspect_ratio{};
    u32 clamp_s{}, clamp_t{}, min_filter{}, mag_filter{};
    u32 lod_blend{};
    f32 lod_bias{};
    u64 decoded_palette_revision{};
    u64 content_hash{};
    std::vector<u8> raw{};
    std::vector<u32> rgba{};
    std::array<mip_level, 9> levels{};
};

struct glide_texture_combine {
    u32 rgb_function{1}, rgb_factor{};
    u32 alpha_function{1}, alpha_factor{};
    bool rgb_invert{}, alpha_invert{};

    bool operator==(const glide_texture_combine &) const = default;
};

struct glide_scalar_state {
    u32 constant_color{0xFFFFFFFF};
    u32 color_combine[5]{3, 8, 0, 0, 0};
    u32 alpha_combine[5]{3, 8, 1, 2, 0};
    u32 alpha_blend[4]{4, 0, 4, 0};
    glide_texture_combine texture_combine{};
    u32 clip_x0{}, clip_y0{}, clip_x1{640}, clip_y1{480};
    u32 depth_mode{}, depth_function{1}, cull_mode{};
    i32 depth_bias{};
    u32 alpha_function{7};
    u32 chromakey_mode{}, chromakey_value{};
    u32 texture_clamp_s{}, texture_clamp_t{};
    u32 texture_min_filter{1}, texture_mag_filter{1};
    u32 texture_mipmap_mode{}, texture_lod_blend{};
    f32 texture_lod_bias{};
    u32 fog_mode{}, fog_color{};
    std::array<u8, 64> fog_table{};
    u8 alpha_reference{};
    bool color_rgb{true}, color_alpha{};
    bool depth_write{};
};

struct glide_render_state : glide_scalar_state {
    std::shared_ptr<const glide_texture> texture{};
};

struct glide_hypercall_acceleration {
    X86::native_hypercall_header header{};
    glide_scalar_state state{};
};
static_assert(std::is_trivially_copyable_v<glide_scalar_state>);
static_assert(std::is_trivially_copyable_v<glide_hypercall_acceleration>);
static_assert(sizeof(glide_hypercall_acceleration) == X86::native_hypercall_area::capacity,
              "Glide acceleration ABI must fill the fixed 256-byte CPU area exactly");

struct glide_triangle {
    glide_vertex vertex[3]{};
    glide_render_state state{};
};

struct glide_clear {
    u32 triangle_index{};
    u32 color{};
    u16 depth{};
    u32 depth_mode{};
    u32 clip_x0{}, clip_y0{}, clip_x1{640}, clip_y1{480};
    bool color_write{};
    bool depth_write{};
};

struct glide_frame {
    std::vector<glide_triangle> triangles{};
    std::vector<glide_clear> clears{};
    u32 clear_color{};
    u16 clear_depth{};
    u32 width{640}, height{480};
    u64 sequence{};
    u64 master_cycles{};
    u64 master_frame{};
    f32 gamma{1.0f};
    bool clear{};
};

struct glide_lfb_request {
    glide_frame pending{};
    std::vector<u32> rgba{};
    bool upload{};
};

struct glide_frontend {
    struct pending_swap {
        glide_frame frame{};
        u64 due_frame{};
    };

private:
    std::deque<pending_swap> pending_swaps{};
    u32 standalone_pending_count{};
    u32 *pending_count{&standalone_pending_count};

public:
    void bind_pending_count(u32 &count) {
        pending_count = &count;
        *pending_count = static_cast<u32>(pending_swaps.size());
    }

    void clear_pending_swaps() {
        pending_swaps.clear();
        *pending_count = 0;
    }

    struct lfb_lock_state {
        u32 address{}, stride{}, buffer{}, origin{};
        bool active{}, write{};
    };

    u32 stw_hints{};
    f32 gamma{1.0f};
    bool window_open{};

    std::shared_ptr<const glide_texture> texture{};
    glide_frame building{};
    std::array<glide_frame, 2> published{};
    i32 published_index{-1};
    mutable std::atomic<i32> published_reading{-1};
    u64 sequence{};
    u64 presented_sequence{};
    u64 published_triangles{};
    u64 presented_triangles{};
    u32 max_pending_swaps{};
    bool pending_overflow_reported{};
    std::vector<std::shared_ptr<glide_texture>> textures{};
    std::array<u32, 256> palette{};
    u64 palette_revision{1};
    lfb_lock_state lfb_lock{};
    std::function<bool(glide_lfb_request &)> lfb_access{};
    mutable std::mutex published_mutex{};

    void reset();
    void publish();
    void queue_swap(u32 interval, u64 master_frame, u64 master_cycles);
    void present_swaps(u64 master_frame);
    [[nodiscard]] u32 num_pending_swaps() const;
    glide_frame take_pending();
    bool copy_published(glide_frame &out, u64 after_sequence) const;
    const glide_frame *acquire_published(u64 after_sequence, i32 &slot) const;
    void release_published(i32 slot) const;
};

} // namespace PC
