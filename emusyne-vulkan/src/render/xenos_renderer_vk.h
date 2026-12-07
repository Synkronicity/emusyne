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
namespace XBOX360::XENOS {
struct cp_port;
}
struct VmaAllocation_T;
using VmaAllocation = VmaAllocation_T *;

// Xenos's renderer (XENOS_GPU_PLAN.md, "The renderer"): draws the command processor's recorded
// draws into the EDRAM's render targets and resolves them into guest memory's layout. A render
// target is a Vulkan image per (EDRAM base, pitch), kept between batches as the EDRAM keeps its
// contents. Each batch is one submission, not waited for: up to IN_FLIGHT run at once, and each
// retires once its fence passes, its resolves' bytes written into RAM then (`memory`). The worker
// counts a job finished only when its batch has retired, so a wait for a job is a wait for its
// bytes in RAM.
struct xenos_renderer {
    bool setup(vk_context *context);
    void teardown();
    // A batch drawn; its resolves' bytes for RAM, in order. False with `error` where it failed.
    bool draw(std::vector<XBOX360::XENOS::render_command> &commands, std::vector<XBOX360::XENOS::ram_store> &stores,
              std::string &error);

    // render_worker's interface: batches in flight; those whose fences passed retired (all of
    // them, waiting, with `wait`); complete_within waits up to that long for the oldest.
    [[nodiscard]] bool busy() const { return completed < submissions; }
    void complete(bool wait);
    void complete_within(u64 timeout_ns);
    [[nodiscard]] u64 submissions_made() const { return submissions; }
    [[nodiscard]] u64 submissions_completed() const { return completed; }
    size_t queued_behind{};
    // Where a retired batch's resolves are written: the CP's view of RAM (set before each batch).
    const XBOX360::XENOS::cp_port *memory{};
    // A word for RAM (as RAM holds it) once every batch submitted so far has retired: at once
    // where none is in flight.
    void write_after(u32 at, u32 stored);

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
        std::vector<VkImageView> views;
    };

    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out);
    void free_buffer(buffer &b);
    bool make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage, image &out);
    void free_image(image &i);
    // The render target for an EDRAM base, pitch and MSAA mode, at least `rows` tall (grown,
    // contents kept).
    target *target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error);
    // A command's colour targets (by index, null where unused) and its depth target.
    using colors = std::array<target *, 4>;
    // The framebuffer of those colour targets and the depth target, its extent the least of theirs.
    VkFramebuffer framebuffer_for(const colors &color, const target &depth, VkExtent2D &extent, std::string &error);
    // A shader's module: interpolators and the generated parameters' register (a pixel shader's).
    VkShaderModule shader_module(const XBOX360::XENOS::shader &s, u32 interpolators, u32 param_gen, std::string &error);
    VkPipeline pipeline(const XBOX360::XENOS::render_command &c, VkShaderModule vs, VkShaderModule ps, std::string &error);
    VkSampler sampler(const u32 *fetch, bool nearest_only = false);
    bool float_filterable();
    // Whether the host filters the format linearly (asked once a format).
    bool filterable(VkFormat format);
    std::map<VkFormat, bool> filterable_formats;
    int float_filter{-1};
    static u64 target_key(bool depth, u32 base, u32 pitch, u32 msaa, u32 format) {
        return u64{depth} << 63 | u64{msaa} << 60 | u64{format & 0xf} << 52 | u64{base} << 32 | pitch;
    }
    // A colour target format's image format (the capture refused the rest).
    static VkFormat color_format(u32 format);
    // XBOX360_RESOLVE_DUMP: a traced resolve's picture written to that folder (the count numbers them).
    struct readback;
    void dump_resolve(const readback &r, const u32 *pixels);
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
    // A picture: its image, and a view of it with red and blue swapped, bound where its resolve
    // swaps them (RB_COPY_DEST_INFO bit 24).
    struct picture {
        image img;
        VkImageView swapped{};
        bool swap{};
        // Written by a resolve yet (its layout shader-readable); a new one is undefined.
        bool written{};
    };
    // A picture for `dest` of this size and format, made (or remade) where it has none such; false
    // where it could not be made. What it replaces goes with the batch (`made`).
    bool picture_for(u32 dest, u32 width, u32 height, VkFormat format, batch_resources &made);
    std::unordered_map<u32, picture> pictures;

    vk_context *vk{};
    VkDevice device{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    // A render pass per colour targets' formats (VK_FORMAT_UNDEFINED where unused) and MSAA mode (1,
    // 2, 4 samples): colours and depth-stencil, all loaded and kept; colour attachment i at fragment
    // output i (unused ones VK_ATTACHMENT_UNUSED), up to the last used. Made when first needed.
    using formats = std::array<VkFormat, 4>;
    std::map<std::pair<formats, u32>, VkRenderPass> passes;
    VkRenderPass pass_for(const formats &color, u32 msaa);
    VkRenderPass pass_for(VkFormat color, u32 msaa) { return pass_for(formats{color}, msaa); }
    static formats formats_of(const colors &color) {
        formats f{};
        for (u32 i = 0; i < 4; ++i) f[i] = color[i] ? color[i]->img.format : VK_FORMAT_UNDEFINED;
        return f;
    }
    // Colour formats the device cannot blend into (a draw that blends is drawn unblended, reported).
    bool blendable(VkFormat color);
    std::map<VkFormat, bool> blend_support;
    VkFormat depth_format{};
    // By their colour images (null where unused) and the depth image.
    std::map<std::array<VkImage, 5>, VkFramebuffer> framebuffers;
    // A submission and what it holds until it retires: its command buffer, fence, descriptor
    // pool and timestamps, the buffers and images it made, and its resolves' readbacks (each with
    // its destination as captured, the rectangle written into it at retirement).
    struct readback {
        buffer data;
        std::vector<u8> dest;
        u32 address{}, info{}, pitch{}, rect_x{}, rect_y{}, rect_w{}, rect_h{};
        bool traced{}, is_float{};
        // A depth resolve: `data` the depth aspect (the host's depth format), `stencil` a byte a
        // pixel; made into the guest's words (depth bits 8-31, 20e4 where float_depth) at retirement.
        bool depth{}, float_depth{};
        buffer stencil;
        // A 64-bit target's: four half floats a pixel, converted into the destination's format.
        bool wide{};
    };
    struct in_flight {
        VkCommandBuffer cb{};
        VkFence fence{};
        VkDescriptorPool pool{};
        VkQueryPool queries{};
        bool used{};
        u64 number{};
        batch_resources made;
        std::vector<readback> readbacks;
        // For XBOX360_RENDER_TIMES: each command's kind (0 draw, 1 resolve with a copy, 2 clear).
        std::vector<u8> kinds;
        bool traced{};
    };
    static constexpr u32 IN_FLIGHT = 8;
    // write_after's words, each with the submission it follows, in order.
    struct later_write {
        u64 after{};
        u32 at{}, stored{};
    };
    std::vector<later_write> later_writes;
    void write_now(u32 at, u32 stored);
    std::array<in_flight, IN_FLIGHT> slots{};
    u32 next_slot{};
    u64 completed{};
    // A retirement's failure (a store outside RAM), returned by the next batch.
    std::string deferred_error;
    void retire(in_flight &s);
    // The pixel shaders that export their depth from a skeleton of their own (gl_FragDepth).
    std::optional<xenos_shader_generator> vertex_generator, pixel_generator, depth_pixel_generator;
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
    // 64 jobs queued before a hand-over waits (XBOX360_RENDER_QUEUE=n): every fence the command
    // processor writes after the renderer is a job of its own, and with 4 a long batch with those
    // behind it stalled the command processor (2026-12-07).
    xenos_render_worker() : render_worker(queue_depth()) {}
    static size_t queue_depth() {
        const char *n = std::getenv("XBOX360_RENDER_QUEUE");
        return n ? std::max<size_t>(1, std::strtoull(n, nullptr, 10)) : 64;
    }
    bool start(vk_context *context);
    ~xenos_render_worker() { stop(); }
};
extern template struct render_worker<xenos_renderer>;
#endif
