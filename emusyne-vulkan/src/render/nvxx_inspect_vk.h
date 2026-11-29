#pragma once

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "helpers/int.h"
#include "component/gpu/nvxx/render_batch.h"
#include "render/nvxx_renderer_vk.h"

struct vk_context;

struct NVxx_inspect_seed {
    NVxx_renderer::target_info target;
    std::vector<u32> pixels;
};

struct NVxx_inspect_frame {
    using texture = std::pair<NVxx::texture_key, std::shared_ptr<const std::vector<u8>>>;
    struct batch {
        std::shared_ptr<NVxx::render_batch> work;
        u64 job{};
        std::vector<texture> textures;
        u32 first{}, end{};
    };
    u64 number{};
    std::vector<batch> batches;
    std::vector<texture> textures;
    NVxx::scanout_geometry scanned{};
    u64 bytes{};
    std::shared_ptr<std::vector<NVxx_inspect_seed>> end_state;
    // The bytes of end_state, set by the render thread once it has read the targets.
    std::shared_ptr<std::atomic<u64>> end_state_bytes;
    u64 end_job{};
    [[nodiscard]] u64 last_job() const {
        return std::max(end_job, batches.empty() ? static_cast<u64>(0) : batches.back().job);
    }
};

struct NVxx_inspector {
    bool setup(vk_context *context);
    void teardown();
    [[nodiscard]] bool ready() const { return renderer.ready(); }
    struct options {
        i64 last{-1};
        std::vector<u8> muted;
        u32 hidden{};
        u32 wireframe{};
        u32 coloring{};
        // every fog factor 1, as FOG_ENABLE 0 gives
        bool fog{true};
    };
    static u32 false_color(u32 coloring, u32 number, const NVxx::graphics::render_command &command);
    // With frame_gpu_ms, and the renderer's gpu_timing, the GPU time of the frame's own renders; with
    // frame_cpu_ms, the CPU time of its draw() calls, their waits on the GPU left out.
    bool replay(const NVxx_inspect_frame &frame, const NVxx_inspect_frame *warm, const options &chosen,
                const std::vector<NVxx_inspect_seed> &seeds = {}, f64 *frame_gpu_ms = nullptr,
                f64 *frame_cpu_ms = nullptr);
    // Replays keep the textures and targets the one before left, as a running machine's frames do: a frame's
    // textures as it starts are not given again, the ones it changes as it draws are.
    bool keep_images{};
    static std::vector<u32> unseeded(const NVxx_inspect_frame &frame, const NVxx_inspect_frame *warm);
    static std::vector<u32> sampled(const NVxx_inspect_frame &frame);
    struct plan {
        const NVxx_inspect_frame *warm{};
        const std::vector<NVxx_inspect_seed> *seeds{};
    };
    static plan plan_for(const std::vector<std::shared_ptr<const NVxx_inspect_frame>> &frames, size_t index);
    std::vector<NVxx_renderer::target_info> targets() const { return renderer.held_targets(); }
    NVxx_renderer renderer;
    static std::string dump(const NVxx_inspect_frame &frame);
    static void depth_image(const std::vector<f32> &depth, std::vector<u32> &rgba, f32 &low, f32 &high,
                            bool automatic);
    static void stencil_image(const std::vector<u8> &stencil, std::vector<u32> &rgba);
    static bool save(const std::vector<const NVxx_inspect_frame *> &frames, const char *path, std::string &error,
                     const std::vector<NVxx_inspect_seed> &seeds = {});
    static std::vector<std::shared_ptr<NVxx_inspect_frame>> load(const char *path, std::string &error,
                                                                 std::vector<NVxx_inspect_seed> *seeds = nullptr);

private:
    void draw(const NVxx_inspect_frame &frame, const options *chosen, bool fog);
};
#endif
