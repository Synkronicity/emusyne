#pragma once

#include "render/fence_watch.h"
#include "helpers/int.h"
#ifdef JSM_VULKAN
#include <vulkan/vulkan.h>
#include <unordered_map>
#include <map>
#include <memory>
#include <utility>
#include <vector>
#include <array>
#include <functional>
#include "system/dreamcast/holly/dc_holly.h"
#include "helpers/work_pool.h"

struct vk_context;
struct VmaAllocator_T;
using VmaAllocator = VmaAllocator_T *;

struct dc_renderer {
    using snapshot = DREAMCAST::HOLLY::core::render_snapshot_t;
    bool setup(vk_context *ctx, u32 width, u32 height);
    void teardown();
    void apply_pages(const u16 *pages, size_t count, const u8 *bytes, const u64 *versions);
    void forget_textures();
    static constexpr u32 no_copy = ~0u;
    // A partial FB_X/Y_CLIP window leaves the framebuffer at the write address as it is.
    void render_display(const snapshot &pass, const u32 *seed, u32 *out = nullptr, u32 copy = no_copy, u64 drawing = 0);
    void render_rtt(const snapshot &pass, u32 *out, u32 copy = no_copy, u64 drawing = 0);
    struct rtt_view {
        u64 texture{};
        u32 copy{};
        u64 drawing{};
        u32 first{}, row_stride{};
        u32 width{}, height{};
        u8 format{}; // TCW pixel format: 0 ARGB1555, 1 RGB565, 2 ARGB4444
        u8 packmode{}, kval{}; // FB_W_CTRL packmode (0-3) and K
        bool operator==(const rtt_view &) const = default;
    };
    std::vector<rtt_view> views;
    void blit_scanout(const u32 *pixels, u32 src_w, u32 src_h);
    bool read_rgba(u32 *out);
    bool read_guest_rgba(u32 *out);
    void set_ssaa(u32 factor);
    void set_render_size(u32 w, u32 h);
    [[nodiscard]] u32 requested_ssaa() const { return ss_requested; }
    [[nodiscard]] u32 effective_ssaa() const { return ssaa; }
    [[nodiscard]] bool ssaa_downgraded_for_oit() const { return ss_downgraded_oit; }
    [[nodiscard]] bool ready() const { return initialized; }
    [[nodiscard]] VkImageView output_view() const { return resolve_view ? resolve_view : color_view; }
    [[nodiscard]] VkImage output_image() const { return resolve_img ? resolve_img : color_img; }

    static constexpr u32 display_slots = 6;
    bool present(u32 slot, bool share, std::function<void()> ready);
    struct display_image {
        u32 width{}, height{};
        u64 generation{};
        void *texture{};
        i32 memory_fd{-1};
        u64 memory_size{};
        u32 memory_type{};
        std::array<u8, 32> device_uuid{};
        const u32 *pixels{};
    };
    [[nodiscard]] display_image display_info(u32 slot) const;

    size_t queued_behind{};
    void complete(bool wait);
    void complete_within(u64 timeout_ns);
    // The frame's fence waited for on `fences`' thread (render_worker's sleep); false where none is out.
    bool watch_oldest();
    std::unique_ptr<fence_watch> fences = std::make_unique<fence_watch>();
    [[nodiscard]] bool busy() const { return frame_pending; }
    [[nodiscard]] u64 submissions_made() const { return submitted_count; }
    [[nodiscard]] u64 submissions_completed() const { return completed_count; }

    bool force_32bit{true};
    u32 width{}, height{};
    enum class oit_t { sorted, abuffer };
    oit_t oit_mode{oit_t::sorted};

#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    u64 dbg_gpuexec_ns{};
    u64 dbg_submits{};
    u64 dbg_decode_ns{};
    u64 dbg_pipe_ns{}, dbg_pipes{};
#endif

private:
    struct vtex { VkImage img{}; VkImageView view{}; void *alloc{}; };

    struct guest_copy {
        VkBuffer buffer{};
        void *allocation{};
        u32 *pixels{};
        u64 bytes{};
        u64 drawing{};
    };
    std::vector<guest_copy> copies;
    dc_renderer *owner{};
    guest_copy *copy_for(u32 copy, u64 bytes);
    [[nodiscard]] const guest_copy *copy_of(u32 copy) const;
    void record_guest_copy(VkCommandBuffer cmd, VkBuffer buffer);
    bool render_pass_internal(const snapshot &pass, bool to_vram, const u32 *seed, const guest_copy *copy = nullptr,
                              u32 *out = nullptr);
    void make_views();
    std::vector<const rtt_view *> collect_wanted_views();
    void write_view_descriptors(VkDescriptorSet set, const guest_copy &source_copy, VkBuffer table, VkBuffer texels);
    void record_view_copy(VkCommandBuffer cmd, const rtt_view *view, VkBuffer texels, const vtex &tex);
    bool make_view_pipeline();
    VkBuffer view_table();
    VkBuffer view_table_buf{};
    void *view_table_alloc{};
    VkShaderModule view_cs{};
    VkDescriptorSetLayout dsl_view{};
    VkPipelineLayout pl_view{};
    VkPipeline pipe_view{};
    VkDescriptorPool view_pool{};
    static constexpr u32 view_sets = 32;
    bool view_pipeline_failed{};
    [[nodiscard]] DREAMCAST::HOLLY::texture_source textures_for(const snapshot &pass) const {
        return {vram, nullptr, vram_versions, pass.regs.palette, pass.regs.pal_ctrl, pass.regs.text_control};
    }
    void read_color_rect(u32 w, u32 h, u32 *out);
    bool alloc_targets();
    void size_oit_node_budget();
    void load_shaders();
    bool create_fog_table_buffer();
    void build_modifier_volume_pipelines();
    void build_resolve_pipeline();
    void build_oit_pipelines();
    void destroy_view_decoder();
    void destroy_pipelines();
    void free_targets();
    void ensure_vbuf(u32 bytes);
    void seed_target(const snapshot &pass, const u32 *seed, u32 target_w, u32 target_h);
    VkCommandBuffer begin_cmd();
    void submit_wait(VkCommandBuffer cmd);
    void submit_frame(VkCommandBuffer cmd, std::function<void()> done = {});
    void wait_frame();
    VkFence frame_fence{};
    VkCommandBuffer frame_cb{};
    bool frame_pending{};
    std::function<void()> frame_done;
    u64 submitted_count{}, completed_count{};
    VkShaderModule load_spv(const u32 *code, size_t bytes);
    VkImageView make_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, u32 levels = 1);
    vtex make_texture(u32 w, u32 h, const u32 *pixels, u32 levels = 1);
    void upload_level(VkImage img, u32 level, u32 level_w, u32 level_h, const u32 *pixels);
    void begin_upload_batch();
    void end_upload_batch();
    VkCommandBuffer batch_cb{};
    std::vector<std::pair<VkBuffer, void *>> batch_staging;
    u64 batch_bytes{};
    void destroy_tex(vtex &tex);
    VkPipeline build_pipeline(VkShaderModule fragment_shader, VkPipelineLayout layout, bool has_vtx_input,
                              const VkPipelineColorBlendAttachmentState &blend,
                              const VkPipelineDepthStencilStateCreateInfo &depth_stencil);
    VkImage get_texture(const DREAMCAST::HOLLY::texture_source &source,
                        const DREAMCAST::HOLLY::TCW &tcw, const DREAMCAST::HOLLY::TSP_WORD &tsp,
                        VkImageView &out_view);
    VkPipeline get_translu_pipeline(u32 src_instr, u32 dst_instr);
    VkPipeline get_opaque_pipeline(u32 depth_cmp, bool depth_write);
    VkSampler get_sampler(const DREAMCAST::HOLLY::TSP_WORD &tsp, bool mipmapped);
    VkDescriptorSet tex_descriptor(VkImageView view, VkSampler smp);
    bool ensure_oit_targets();
    void free_oit_targets();
    void recompute_effective_ss();
    void reconfigure();

    static constexpr unsigned long long OIT_FRAGS_PER_PX = 32;
    unsigned long long oit_max_node_bytes{768ull * 1024 * 1024};

    vk_context *ctx{};
    VkCommandPool cmd_pool{};
    VmaAllocator allocator{};
    u32 ssaa{1};
    u32 ss_requested{1};
    bool ss_downgraded_oit{false};
    u32 alloc_w{}, alloc_h{};

    VkImage color_img{}, depth_img{}, resolve_img{};
    VkImageView color_view{}, depth_view{}, resolve_view{};
    VkImageView depth_sample_view{};
    void *color_alloc{}, *depth_alloc{}, *resolve_alloc{};
    VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageLayout resolve_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkFormat color_format{VK_FORMAT_R8G8B8A8_UNORM};
    VkFormat depth_format{VK_FORMAT_D32_SFLOAT_S8_UINT};

    VkShaderModule snap_vs{}, snap_fs{}, modvol_fs{}, modshadow_fs{}, resolve_vs{}, resolve_fs{};
    VkShaderModule snap_oit_fs{}, snap_oit_nolock_fs{}, oit_resolve_fs{};
    VkDescriptorSetLayout dsl_tex{}, dsl_oit{}, dsl_oit_resolve{};
    VkPipelineLayout pl_snap{}, pl_modvol{}, pl_modshadow{}, pl_resolve{}, pl_oit_append{}, pl_oit_resolve{};
    VkPipeline pipe_opaque{}, pipe_modvol{}, pipe_modvol_or{}, pipe_mv_incl{}, pipe_mv_excl{}, pipe_modshadow{}, pipe_bgfill{}, pipe_resolve{};
    VkPipeline pipe_oit_append{}, pipe_oit_resolve{};

    VkDescriptorPool oit_pool{};
    VkDescriptorSet oit_append_set{}, oit_resolve_set{};
    VkBuffer node_buf{}, params_buf{}, pcount_buf{};
    void *node_alloc{}, *params_alloc{}, *pcount_alloc{};
    VkImage oit_image{};
    VkImageView oit_view{};
    void *oit_alloc{};
    VkImageLayout oit_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    u32 oit_w{}, oit_h{};
    u32 oit_nodes{};
    std::unordered_map<u32, VkPipeline> translu_pipes;
    std::unordered_map<u32, VkPipeline> opaque_pipes;
    std::unordered_map<u32, VkSampler> samplers;

    VkDescriptorPool desc_pool{};
    std::map<std::pair<VkImageView, VkSampler>, VkDescriptorSet> frame_desc;
    VkBuffer fog_table_buf{};
    void *fog_table_alloc{};
    void *fog_table_map{};

    vtex white_tex{};
    VkBuffer vbuf{};
    void *vbuf_alloc{};
    void *vbuf_map{};
    u32 vbuf_cap{};
    std::vector<u32> fb_pixels;

    struct TexEntry { vtex t; u64 hash; u32 last_frame; DREAMCAST::HOLLY::core::texture_dependency dependency; rtt_view view{}; };
    std::unordered_map<u64, TexEntry> texcache;
    u32 frame_counter{};

    struct DecodeResult {
        u64 key = 0;
        u32 w = 0, h = 0, levels = 0;
        std::vector<u32> px;
        std::vector<std::vector<u32>> mips;
        u64 hash = 0;
        DREAMCAST::HOLLY::core::texture_dependency dependency{};
        bool ok = false;
    };
    DecodeResult decode_cpu(const DREAMCAST::HOLLY::texture_source &source, const DREAMCAST::HOLLY::TCW &tcw, const DREAMCAST::HOLLY::TSP_WORD &tsp);
    void prewarm_textures(const DREAMCAST::HOLLY::texture_source &source, const snapshot &pass);
    std::unique_ptr<dc_renderer> rtt_renderer;
    std::shared_ptr<std::vector<u8>> vram_store;
    std::shared_ptr<std::vector<u64>> version_store;
    const u8 *vram{};
    const u64 *vram_versions{};

    struct display_slot {
        VkImage image{};
        void *allocation{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u32 width{}, height{};
        u64 generation{};
        void *texture{};
        i32 memory_fd{-1};
        VkDeviceMemory shared_memory{};
        u64 shared_size{};
        u32 shared_type{};
        VkBuffer pixels{};
        void *pixels_allocation{};
        void *pixels_map{};
    };
    std::array<display_slot, display_slots> displays{};
    u64 display_generation{};
    VkImage small_img{};
    void *small_alloc{};
    bool make_small_image();
    void record_reduce(VkCommandBuffer cmd);
    bool make_display_image(display_slot &slot, u32 w, u32 h, bool share);
    bool make_shared_display_image(display_slot &slot, const VkImageCreateInfo &create);
    void release_display_image(display_slot &slot);
    void destroy_display(display_slot &slot);
    bool initialized{};
public:
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    u64 dbg_prewarm_ns{};
#endif
};
#endif
