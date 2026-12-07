#pragma once

#ifdef JSM_VULKAN
#include <array>
#include <map>
#include <tuple>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan.h>

#include "helpers/int.h"
#include "render/render_worker.h"
#include "render/xenos_shader_spirv.h"
#include "system/xbox360/xenos_draw.h"

struct vk_context;
struct VmaAllocation_T;
using VmaAllocation = VmaAllocation_T *;

// Xenos's renderer (XENOS_GPU_PLAN.md, "The renderer"): draws the command processor's recorded
// draws into the EDRAM's render targets and resolves them into guest memory's layout. A render
// target is a Vulkan image per (EDRAM base, pitch), kept between batches as the EDRAM keeps its
// contents. Each batch is one submission the renderer waits for before it returns, so the resolves'
// bytes are ready when its job finishes.
struct xenos_renderer {
    bool setup(vk_context *context);
    void teardown();
    // A batch drawn; its resolves' bytes for RAM, in order. False with `error` where it failed.
    bool draw(std::vector<XBOX360::XENOS::render_command> &commands, std::vector<XBOX360::XENOS::ram_store> &stores,
              std::string &error);

    // render_worker's interface: each batch waits for its own submission.
    [[nodiscard]] bool busy() const { return false; }
    void complete(bool) {}
    void complete_within(u64) {}
    [[nodiscard]] u64 submissions_made() const { return submissions; }
    [[nodiscard]] u64 submissions_completed() const { return submissions; }
    size_t queued_behind{};

private:
    struct buffer {
        VkBuffer handle{};
        VmaAllocation allocation{};
        void *mapped{};
        VkDeviceSize size{};
        VkBufferUsageFlags usage{};
    };
    struct image {
        VkImage handle{};
        VmaAllocation allocation{};
        VkImageView view{};
        u32 width{}, height{};
        VkFormat format{};
        VkSampleCountFlagBits samples{};
        VkImageUsageFlags usage{};
    };
    // Freed buffers and images kept for later jobs, by usage and size class, and by size, format,
    // samples and usage: allocating afresh in every job made each submission make new memory
    // resident (Metal's submit thread in the kernel most of the time). Everything is freed only
    // once its job's fence has passed, so a pooled one is idle. Bounded in bytes.
    std::map<std::pair<VkBufferUsageFlags, VkDeviceSize>, std::vector<buffer>> buffer_pool;
    std::map<std::tuple<u32, u32, VkFormat, VkSampleCountFlagBits, VkImageUsageFlags>, std::vector<image>> image_pool;
    size_t pooled_bytes{};
    static constexpr size_t POOL_LIMIT = size_t{256} << 20;
    void drain_pools();
    // A render target in EDRAM: colour or depth and stencil, by base, pitch and samples.
    struct target {
        image img;
        u32 width{}, height{};
        VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
        bool depth{};
        // A colour target's format (RB_COLOR_INFO bits 16-19; 0 for depth).
        u32 format{};
        // Where it sits in EDRAM: its key in `targets`, its base (in tiles), pitch and MSAA mode.
        u64 key{};
        u32 base{}, pitch{}, msaa{};
    };
    // What a batch made for itself, released once it is done.
    struct batch_resources {
        std::vector<buffer> buffers;
        std::vector<image> images;
    };

    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out);
    void free_buffer(buffer &b);
    bool make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage, image &out);
    void free_image(image &i);
    // The render target for an EDRAM base, pitch and MSAA mode, at least `rows` tall (grown,
    // contents kept).
    target *target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error);
    VkFramebuffer framebuffer_for(const target &color, const target &depth, VkExtent2D &extent, std::string &error);
    VkShaderModule shader_module(const XBOX360::XENOS::shader &s, u32 interpolators, std::string &error);
    VkPipeline pipeline(const XBOX360::XENOS::render_command &c, VkShaderModule vs, VkShaderModule ps, std::string &error);
    VkSampler sampler(const u32 *fetch, bool nearest_only = false);
    bool float_filterable();
    int float_filter{-1};
    static u64 target_key(bool depth, u32 base, u32 pitch, u32 msaa, u32 format) {
        return u64{depth} << 63 | u64{msaa} << 60 | u64{format & 0xf} << 52 | u64{base} << 32 | pitch;
    }
    // A colour target format's image format (the capture refused the rest).
    static VkFormat color_format(u32 format);
    // XBOX360_RESOLVE_DUMP: a traced resolve's picture written to that folder (the count numbers them).
    void dump_resolve(const XBOX360::XENOS::render_command &c, const u32 *pixels);
    u32 dumped_resolves{};
    // Textures decoded once: by their layout (format, endian, pitch, tiling, size, faces) and a hash
    // of their bytes as the draw captured them. Dropped once unused for TEXTURE_IDLE batches, and
    // the least recently used first past TEXTURE_CACHE_LIMIT bytes (trim_textures, between batches,
    // when nothing in flight reads them).
    struct cached_texture {
        image img;
        u64 used{};
        size_t bytes{};
    };
    std::unordered_map<u64, cached_texture> texture_cache;
    size_t texture_cache_bytes{};
    u64 batch_number{};
    static constexpr u64 TEXTURE_IDLE = 4096;
    static constexpr size_t TEXTURE_CACHE_LIMIT = size_t{1} << 30;
    void trim_textures();
    // Each resolve destination's last 8:8:8:8 picture (keep_picture), by its address: a draw's
    // texture linked to a resolve not yet in RAM (texture_links) reads it.
    std::unordered_map<u32, image> pictures;

    vk_context *vk{};
    VkDevice device{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    // A render pass per colour format and MSAA mode (1, 2, 4 samples): colour and depth-stencil,
    // both loaded and kept. Made when first needed.
    std::map<std::pair<VkFormat, u32>, VkRenderPass> passes;
    VkRenderPass pass_for(VkFormat color, u32 msaa);
    // Colour formats the device cannot blend into (a draw that blends is drawn unblended, reported).
    bool blendable(VkFormat color);
    std::map<VkFormat, bool> blend_support;
    VkFormat depth_format{};
    std::map<std::pair<VkImage, VkImage>, VkFramebuffer> framebuffers;
    VkDescriptorPool pool{};
    VkCommandBuffer commands_buffer{};
    VkFence fence{};
    std::optional<xenos_shader_generator> vertex_generator, pixel_generator;
    std::unordered_map<u64, VkShaderModule> modules;
    std::unordered_map<u64, VkPipeline> pipelines;
    std::unordered_map<u32, VkSampler> samplers;
    std::map<u64, target> targets;
    // EDRAM is one memory of 2048 tiles (5120 bytes each: 80x16 samples of 32 bits), and every
    // target is a view of it from its base: targets at overlapping tiles alias. Here each target
    // is its own image, so each tile records which target holds its latest contents (its key; 0:
    // none yet). Before a target is drawn into, cleared or resolved, the tiles it covers there are
    // copied in from the targets that wrote them last (edram_sync), and become its.
    static constexpr u32 EDRAM_TILES = 2048;
    std::array<u64, EDRAM_TILES> edram_owner{};
    // The rectangle [x0, x1) x [y0, y1) of t brought up to date. `end_pass` is called before the first
    // command it records (no render pass may be open across a copy).
    template <typename F>
    void edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass);
    image dummy_texture;
    buffer dummy_vertices;
    u64 submissions{};
};

struct xenos_render_worker : render_worker<xenos_renderer> {
    xenos_render_worker() : render_worker(4) {}
    bool start(vk_context *context);
    ~xenos_render_worker() { stop(); }
};
extern template struct render_worker<xenos_renderer>;
#endif
