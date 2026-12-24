// Render Inspector frame boundaries: a captured frame ends where the guest flipped. The targets read for the next
// frame's start (its seeds) hold what the flip showed, not what draws after the flip in the same batch, or in the next
// batch, put there. Needs a Vulkan device; exits 77 (skipped) without one.
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "component/gpu/nvxx/regs.h"
#include "render/nvxx_host_renderer_vk.h"

namespace {
constexpr u32 side = 16;
constexpr u32 sampled_target = 0x10000, drawn_target = 0x20000;
constexpr u32 shown = 0xff00ff00, drawn_after = 0xffff00ff;

NVxx::graphics::surface_t target_surface(u32 offset) {
    NVxx::graphics::surface_t surface{};
    surface.color_offset = offset;
    surface.zeta_offset = offset + 0x1000;
    surface.pitch = surface.zeta_pitch = side * 4;
    surface.format = 8 | 2 << 4; // A8R8G8B8 color, Z24S8 depth
    surface.type = 1;            // pitch
    surface.clip_w = surface.clip_h = side;
    return surface;
}

void clear(NVxx::core &gpu, u32 color) {
    NVxx::graphics::surface_t surface = target_surface(sampled_target);
    surface.clear_flags = 0xf0; // R, G, B and A
    surface.clear_color = color;
    surface.clear_rect_w = surface.clear_rect_h = side;
    gpu.note_recorded(surface, true, nullptr, 0, true);
    gpu.host.render_commands.emplace_back(NVxx::graphics::clear_capture_t{surface});
}

// A triangle into another target, its stage 0 reading the cleared one: the Inspector keeps that target as a seed.
void read_target(NVxx::core &gpu, const NVxx::graphics::surface_t &into = target_surface(drawn_target)) {
    NVxx::graphics::draw_capture_t draw{};
    draw.surface_state = into;
    draw.prim = 5; // TRIANGLES
    draw.count = draw.records = 3;
    draw.slot.fill(-1);
    draw.slot[0] = 0; // the position from the vertices; every other attribute constant
    draw.stride = 1;
    draw.vertices = {{0, 0, 64, 1}, {side, 0, 64, 1}, {0, side, 64, 1}};
    for (auto &value : draw.constant) value = {0, 0, 0, 1};
    draw.constant[9] = {0.5f, 0.5f, 0, 1}; // texture coordinate 0
    auto constants = std::make_shared<NVxx::graphics::constant_block>();
    for (u32 row = 0; row < 4; ++row) (*constants)[row * 5] = std::bit_cast<u32>(1.f);
    draw.constants = std::move(constants);
    draw.program = std::make_shared<NVxx::VSH::program_words>();
    draw.fixed_function = std::make_shared<NVxx::fixed_function_state>();
    draw.clip_max = std::bit_cast<u32>(NVxx::zeta_most[2]);
    draw.rs.color_mask = 0x01010101;
    draw.stage_program = 1; // stage 0: 2D projective
    auto &stage = draw.stages[0];
    stage.offset = sampled_target;
    stage.format = 1 | 1 << 3 | 2 << 4 | 0x12 << 8 | 1 << 16; // DMA B, border from texture, 2D, linear A8R8G8B8, 1 level
    stage.control0 = 1u << 30;                                  // enabled
    stage.control1 = side * 4 << 16;                            // pitch
    stage.image_rect = side << 16 | side;
    stage.address = 0x30303; // clamp to edge
    stage.filter = 0x01010000;
    draw.final0 = 8;
    draw.final1 = 0x1800;
    gpu.note_recorded(draw.surface_state, true, draw.stages, 4);
    gpu.host.render_commands.emplace_back(std::move(draw));
}

enum class flip_kind { mid_batch, batch_start, handed_after };
const char *const flip_names[] = {"a flip between draws of one batch", "a flip with nothing recorded since the last batch",
                                  "a flip whose batch is handed over at once"};

// 0: the seed holds what was shown; 1: it does not; 77: no Vulkan device.
int seed_at_flip(flip_kind kind) {
    std::vector<u8> memory(1u << 20);
    auto gpu = std::make_unique<NVxx::core>(NVxx::nv2a, static_cast<u32>(memory.size()));
    gpu->port.context = &memory;
    gpu->port.memory = [](void *context) { return static_cast<std::vector<u8> *>(context)->data(); };
    gpu->port.backing_address = [](void *, u32 address) { return address; };
    gpu->port.pending_published = [](void *) {};
    gpu->reset();
    NVxx_host_renderer host;
    host.attach(*gpu);
    host.inspecting.store(true);

    clear(*gpu, shown);
    read_target(*gpu);
    if (kind == flip_kind::batch_start) gpu->finish_renderer();
    if (!gpu->write(NVxx::regs::PCRTC_START, 4, 0x30000)) {
        std::fprintf(stderr, "PCRTC_START was not written\n");
        return 1;
    }
    if (kind == flip_kind::handed_after) gpu->finish_renderer();
    clear(*gpu, drawn_after);
    gpu->finish_renderer();
    if (!gpu->host.renderer.finished) return 77;

    const auto frames = host.inspect_frames();
    if (frames.empty()) {
        std::fprintf(stderr, "%s: no frame kept\n", flip_names[static_cast<int>(kind)]);
        return 1;
    }
    const NVxx_inspect_frame &frame = *frames.front();
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (host.finished_job() < frame.last_job()) {
        if (std::chrono::steady_clock::now() > give_up) {
            std::fprintf(stderr, "%s: the seed read did not finish\n", flip_names[static_cast<int>(kind)]);
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto seed = frame.end_state ? std::find_if(frame.end_state->begin(), frame.end_state->end(),
                                                     [](const auto &kept) { return kept.target.color_offset == sampled_target; })
                                      : decltype(frame.end_state->begin()){};
    if (!frame.end_state || seed == frame.end_state->end() || seed->pixels.size() != side * side) {
        std::fprintf(stderr, "%s: no seed for the sampled target\n", flip_names[static_cast<int>(kind)]);
        return 1;
    }
    const auto right = std::count(seed->pixels.begin(), seed->pixels.end(), shown);
    if (static_cast<size_t>(right) == seed->pixels.size()) return 0;
    std::fprintf(stderr, "%s: the seed holds %td of %zu pixels as shown at the flip (%td drawn after it)\n",
                 flip_names[static_cast<int>(kind)], right, seed->pixels.size(),
                 std::count(seed->pixels.begin(), seed->pixels.end(), drawn_after));
    return 1;
}

// Two sizes of one target, batch after batch: a screen drawn with its zeta buffer, then its upper half with none, as Ghost
// Recon 2: Summit Strike draws its first player's half and that half's glow. Their images share the pixels, so neither is
// put together from memory, where it would come back at the console's size. 0, 1 or 77 as above.
int half_of_a_target() {
    std::vector<u8> memory(1u << 20);
    auto gpu = std::make_unique<NVxx::core>(NVxx::nv2a, static_cast<u32>(memory.size()));
    gpu->port.context = &memory;
    gpu->port.memory = [](void *context) { return static_cast<std::vector<u8> *>(context)->data(); };
    gpu->port.backing_address = [](void *, u32 address) { return address; };
    gpu->port.pending_published = [](void *) {};
    gpu->reset();
    NVxx_host_renderer host;
    host.attach(*gpu);
    host.render_sixths.store(2 * NVxx_renderer::scale_one);
    clear(*gpu, shown);
    for (u32 batch = 0; batch < 6; ++batch) {
        NVxx::graphics::surface_t surface = target_surface(drawn_target);
        if (batch & 1) {
            surface.zeta_offset = 0;
            surface.clip_h = side / 2;
        }
        read_target(*gpu, surface);
        gpu->finish_renderer();
        if (!gpu->host.renderer.finished) return 77;
    }
    if (!host.flush_overlaid_targets) return 0;
    std::fprintf(stderr, "half of a target: put together from memory %llu times\n",
                 static_cast<unsigned long long>(host.flush_overlaid_targets));
    return 1;
}
}

int main() {
    int failed = 0;
    for (flip_kind kind : {flip_kind::handed_after, flip_kind::mid_batch, flip_kind::batch_start}) {
        const int result = seed_at_flip(kind);
        if (result == 77) {
            std::printf("nvxx inspect: no Vulkan device, skipped\n");
            return 77;
        }
        failed |= result;
    }
    failed |= half_of_a_target();
    if (!failed) std::printf("nvxx inspect: seeds are read at the flip; two sizes of a target share its pixels\n");
    return failed;
}
