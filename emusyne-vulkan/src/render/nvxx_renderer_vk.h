#pragma once

#ifdef JSM_VULKAN
#include "render/fence_watch.h"
#include "nvxx_program_spirv.h"
#include "spirv_trim.h"
#include "helpers/render_census.h"
#include "helpers/render_scale.h"
#if defined(NVXX_KEPT_VERTICES)
#include "component/gpu/nvxx/kept_ring.h"
#include "component/gpu/nvxx/pgraph/vsh.h"
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <vulkan/vulkan.h>

#include "helpers/int.h"
#include "component/gpu/nvxx/nvxx.h"
#include "component/gpu/nvxx/primitive_faces.h"
#include "component/gpu/nvxx/render_batch.h"
#include "component/gpu/nvxx/pgraph/target_blend.h"
#include "component/gpu/nvxx/texture/format.h"

struct vk_context;
struct VmaAllocator_T;
using VmaAllocator = VmaAllocator_T *;
struct VmaPool_T;
using VmaPool = VmaPool_T *;
struct VmaAllocation_T;
using VmaAllocation = VmaAllocation_T *;
struct VmaAllocationCreateInfo;

struct NVxx_renderer {
    NVxx_renderer();
    ~NVxx_renderer();
    NVxx_renderer &operator=(NVxx_renderer &&) noexcept;
    bool setup(vk_context *context);
    void teardown();
    [[nodiscard]] bool ready() const { return initialized; }
    u32 prebuild_progress(u32 &total) const;

    void render(NVxx::render_batch &batch);
    void render(NVxx::core &gpu) {
        NVxx::render_batch taken = source.take(gpu, true);
        render(taken);
    }
    bool read_rgba(u32 *destination);
    [[nodiscard]] VkImageView output_view() const { return display_view; }
    [[nodiscard]] u32 output_width() const { return display_width; }
    [[nodiscard]] u32 output_height() const { return display_height; }
    bool read_surface_rgba(u32 address, std::vector<u32> &destination,
                           u32 &width, u32 &height);
    void forget_images();
    void take_textures(NVxx::render_batch &batch);
    struct target_info {
        u32 color_offset{}, zeta_offset{}, pitch{}, zeta_pitch{}, format{}, type{}, width{}, height{};
        bool operator==(const target_info &) const = default;
    };
    [[nodiscard]] std::vector<target_info> held_targets() const;
    bool read_target_rgba(const target_info &target, std::vector<u32> &destination);
    // The same target's image at the scale it was drawn at, its own pixels.
    bool read_target_whole(const target_info &target, std::vector<u32> &destination, u32 &width, u32 &height);
    bool read_latest_target(u32 color_offset, target_info &target, std::vector<u32> &destination);
    bool seed_target(const target_info &target, const std::vector<u32> &pixels);
    bool read_depth_stencil(u32 zeta_offset, u32 zeta_pitch, std::vector<f32> &depth, std::vector<u8> &stencil,
                            u32 &width, u32 &height);

    void read_targets(NVxx::render_batch &batch, std::shared_ptr<std::vector<NVxx::stored_target>> stores);
    void draw_to_memory(NVxx::render_batch &batch, std::shared_ptr<std::vector<NVxx::stored_target>> stores,
                        bool full_precision);

    void complete(bool wait);
    void complete_within(u64 timeout_ns);
    // The oldest submission's fence waited for on `fences`' thread (render_worker's sleep); false where none is out.
    bool watch_oldest();
    std::unique_ptr<fence_watch> fences = std::make_unique<fence_watch>();
    // The GPU time of each render, timestamps around it, as NVXX_GPU_TIMING has; set before setup.
    bool gpu_timing{};
    // draw()'s own time in draw_cpu_ns.
    bool cpu_timing{};
    // The folder of the game's shader pack: what made each specialized pipeline its draws asked for, in this
    // run and the ones before, whose pipelines are built again at low priority as the machine starts; set
    // before setup. Empty: none.
    void set_shader_pack(std::string folder) { shader_pack_folder = std::move(folder); }
    [[nodiscard]] f64 timed_gpu_ms() const { return timed_ms_total; }
    [[nodiscard]] u64 timed_renders() const { return timed_renders_total; }
    // Pipelines asked for and not yet built.
    [[nodiscard]] bool compiling() const;
    [[nodiscard]] u64 submissions_made() const { return submitted_count; }
    [[nodiscard]] u64 submissions_completed() const { return completed_count; }
    [[nodiscard]] bool busy() const { return !submissions.empty() || !ready_work.empty(); }
    struct counter {
        std::atomic<u64> value{};
        std::atomic<u64> *census{};
        counter() = default;
        explicit counter(std::atomic<u64> &shown) : census(&shown) {}
        counter(const counter &other) : value(other.value.load(std::memory_order_relaxed)), census(other.census) {}
        counter &operator=(const counter &other) {
            value.store(other.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
            census = other.census;
            return *this;
        }

        void add(u64 n) {
            value.fetch_add(n, std::memory_order_relaxed);
            if (census) census->fetch_add(n, std::memory_order_relaxed);
        }

        [[nodiscard]] u64 load() const { return value.load(std::memory_order_relaxed); }
    };
    counter gpu_wait_ns{jsm::render_census.gpu_wait_ns}, pipeline_ns{jsm::render_census.pipeline_ns},
        pipeline_count{jsm::render_census.pipelines};
    void set_gpu_timing(bool on) { busy_timing = on; }
    counter gpu_busy_ns, gpu_timed_renders;
    // draw()'s own time while cpu_timing is set, its waits on the GPU left out.
    counter draw_cpu_ns;
    counter generic_pipeline_ns{jsm::render_census.generic_pipeline_ns},
        generic_pipeline_count{jsm::render_census.generic_pipelines};
    counter own_pipeline_ns{}, own_pipeline_count{}; // a draw's own, built while it waited (get_pipeline)
    // Texture switches (switch_textures), and those to bytes an image kept from an earlier one holds.
    counter switched_textures, reused_versions;
    // MoltenVK compiles under its pipeline cache's lock, so the threads that build specialized pipelines
    // have caches of their own there (pipeline_compiler::kind); elsewhere all three are the one.
    VkPipelineCache pipeline_cache{}, compile_caches[2]{};
    std::string pipeline_cache_path;
    size_t pipeline_cache_kept{}; // the file's bytes: the caches holding as many hold nothing new
    // Written once the start's pipelines are built, for a run that never reaches teardown (48 s of them on an Intel UHD 630),
    // and at teardown.
    void open_pipeline_cache();
    void save_pipeline_cache();
    void close_pipeline_cache();
    // The shader pack's file (set_shader_pack), read at setup and written at teardown, and by a compile thread
    // that has had nothing to build for a while when draws asked for pipelines the file lacks.
    std::string shader_pack_folder, shader_pack_path;
    void open_shader_pack();
    void queue_shader_pack();
    void help_shader_pack();
    void save_shader_pack();
    void close_shader_pack();
    struct timed_ns {
        counter &total; std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
        ~timed_ns() {
            total.add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started) .count()));
        }
    };
    struct own_time_ns {
        counter &total, &waits;
        u64 waited;
        std::chrono::steady_clock::time_point started;
        own_time_ns(counter &total, counter &waits)
            : total(total), waits(waits), waited(waits.load()), started(std::chrono::steady_clock::now()) {}
        ~own_time_ns() {
            const u64 elapsed = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count());
            total.add(elapsed - std::min(elapsed, waits.load() - waited));
        }
    };

    // Each image is B8G8R8A8, so its pixels read back as the machine's display buffer holds them:
    // X8R8G8B8 words.
    static constexpr u32 display_slots = 6;
    bool compose_display(const NVxx::display_frame &frame, u32 slot, bool share, std::function<void()> ready);
    struct display_image {
        u32 width{}, height{};
        u32 frame_width{}, frame_height{};
        u32 sixths{scale_one};
        u64 generation{};
        void *texture{};
        i32 memory_fd{-1};
        u64 memory_size{};
        u32 memory_type{};
        std::array<u8, 32> device_uuid{};
        const u32 *pixels{};
        const u32 *right_pixels{};
    };
    [[nodiscard]] display_image display_info(u32 slot) const;
    // A slot's picture at the size it was rendered, copied for a screenshot alone, as X8R8G8B8 words. `copied` runs once
    // `read` holds it, until drop_display_read. Whoever asks holds the slot, so that it is not composed meanwhile.
    struct display_read {
        const u32 *pixels{};
        u32 width{}, height{}; // the picture's, scaled
        void *buffer{}, *allocation{};
    };
    bool read_display(u32 slot, display_read &read, std::function<void()> copied);
    void drop_display_read(display_read &read);

    struct vertex {
        std::array<f32, 4> position{}, diffuse{}, specular{}, fog{};
        std::array<std::array<f32, 4>, 4> tex{};
    };
    // fog: oFog of a program that does not write it.
    using vertex_attributes = std::array<std::array<f32, 4>, 16>;
    static vertex transform_vertex(const NVxx::graphics::draw_capture_t &draw, u32 record, f32 fog = 0.f, bool back = false);
    // loaded: a core with the draw's constants (load_constants), kept for all of the draw's vertices.
    static vertex transform_vertex(const NVxx::graphics::draw_capture_t &draw, const vertex_attributes &attributes, f32 fog = 0.f,
                                   bool back = false, NVxx::VSH::core *loaded = nullptr);
    static void load_constants(const NVxx::graphics::draw_capture_t &draw, NVxx::VSH::core &vsh);
    bool batch_attributes(const NVxx::graphics::draw_capture_t &draw, u32 record, vertex_attributes &attributes) const;
    bool screen_shape_draw(const NVxx::graphics::draw_capture_t &draw);
    // One shape of three to six vertices at one depth, whatever its w (Dead to Rights II shrinks its scene by a rectangle of
    // w 0.1), and the pixels it spans: left, top, right, bottom.
    bool flat_pass(const NVxx::graphics::draw_capture_t &draw, std::array<f32, 4> &box);
    static NVxx::flat_quads flat_quads_of(const NVxx::graphics::draw_capture_t &draw);
    struct screen_shape_key {
        const void *program{}, *fixed{}, *constants{};
        u32 start{};
        bool operator==(const screen_shape_key &) const = default;
    };
    struct screen_shape_hash {
        size_t operator()(const screen_shape_key &k) const {
            return std::hash<const void *>{}(k.program) ^ std::hash<const void *>{}(k.constants) * 31 ^
                   std::hash<const void *>{}(k.fixed) * 131 ^ k.start;
        }
    };
    std::unordered_map<screen_shape_key, bool, screen_shape_hash> screen_shapes; // a batch's (draw: cleared each batch)
    void set_fog_carry(f32 fog);

    void publish_reports_to(NVxx::report_ring *ring) { reports = ring; }

    static constexpr u32 scale_one = scales::one, scale_most = scales::most;
    void set_render_scale(u32 sixths) { requested_sixths = std::clamp<u32>(sixths, scale_one, scale_most); }
    // Above 1x, each small target also drawn at the console's size and read so where it is drawn back (gpu_surface
    // twin), with every target at the render scale; from the next batch.
    void set_tiny_draw_both(bool on) { requested_draw_both = on; }
    // Above 1x, every target at the render scale, and a pass of a glow's or a blur's chain reads its source shrunk to the
    // console's size (reads_shrunk), so its steps and its filter weigh the console's texels; from the next batch.
    void set_tiny_shrunk(bool on) { requested_shrunk = on; }
    void set_pool_targets(bool on);
    static constexpr u32 scaled(u32 samples, u32 sixths) { return scales::scaled(samples, sixths); }
    // IEEE arithmetic rather than Metal's fast math, which rounds the same arithmetic differently
    // in each pipeline it compiles.
    void set_precise_math(bool on) { precise_math = on; }
    // Above 1x, a clip's edges sampled as at 1x (nvxx_stage.glsl texture_stage), in every pipeline: "Precise shader
    // math", or a title that needs it. Before setup().
    void set_exact_edges(bool on) { exact_edges = on; }
    void set_stereo(bool on) { stereo = on; }
    [[nodiscard]] bool stereo_on() const { return stereo; }
    void set_stereo_view(f32 separation, f32 convergence) {
        eye_separation = separation;
        eye_convergence = convergence;
    }

    enum class colour_write : u8 { none, written, read };

private:
    struct host_buffer {
        VkBuffer buffer{};
        void *allocation{}, *map{};
        size_t capacity{};
    };
    VkCommandBuffer begin_command();
    // `before`: command buffers recorded and ended, submitted ahead of `command`.
    void submit_and_wait(VkCommandBuffer command, std::vector<VkCommandBuffer> before = {});
    VkShaderModule load_shader(const u32 *code, size_t bytes);
    VkImageView make_view(VkImage image, VkFormat format, VkImageAspectFlags aspect,
                          VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D,
                          u32 layers = 1, u32 levels = 1, u32 first_layer = 0);
    void image_barrier(VkCommandBuffer command, VkImage image,
                       VkImageAspectFlags aspect, VkImageLayout &layout,
                       VkImageLayout destination);
    bool ensure_buffer(host_buffer &buffer, size_t bytes, VkBufferUsageFlags usage, bool readback = false,
                       bool device = false);
    void destroy_buffer(host_buffer &buffer);
    static u64 hash_memory(const u8 *memory, u64 memory_size, u64 offset, u64 bytes, u64 hash) {
        return NVxx::hash_memory(memory, memory_size, offset, bytes, hash);
    }
    NVxx::render_source source;
    vk_context *ctx{};
    VmaAllocator allocator{};
    // With render scale Auto following the GPU's load, render targets come out of pooled blocks that are kept, so a
    // scale change remakes them without a device allocation each.
    std::unordered_map<u32, VmaPool> target_pools;
    bool pool_targets{};
    VmaPool target_pool(const VkImageCreateInfo &image);
    // Textures' images up to pooled_texture_most bytes, by memory type (make_texture_image).
    std::unordered_map<u32, VmaPool> texture_pools;
    static constexpr VkDeviceSize pooled_texture_most = VkDeviceSize{4} << 20, pooled_texture_block = VkDeviceSize{32} << 20;
    VmaPool texture_pool(const VkImageCreateInfo &image);
    // The pools keep the blocks they hold now, so the next scale change finds them (returns their bytes).
    u64 hold_target_pools();
    VkResult create_target_image(const VkImageCreateInfo &image, const VmaAllocationCreateInfo &allocation, VkImage &made,
                                 VmaAllocation &memory);
    VkCommandPool command_pool{};
    bool initialized{};

    static constexpr u32 stage_eye_layer = 32u;
    // tex_info[2]: the stage picks its texel as the card's nearest filter does, in the shader (nearest_texel).
    static constexpr u32 stage_nearest = 1u << 24;
    // A stage whose MIN filter reads mipmap levels of a texture that has them (nvxx_stage.glsl: a sprite is read at its
    // pixel's centre only without them).
    static constexpr u32 stage_mipmapped = 1u << 20;
    // A cube map with a border of its own (texture_layout::border): tex_info's size is the texture's, the image's the
    // stored one.
    static constexpr u32 stage_border = 1u << 21;
    // Bits 23:22: the convolution filter's kernel (convolution_kernel), whose texels the shader weighs.
    static constexpr u32 stage_kernel_shift = 22;
    // And the image it reads may have more texels than the console's texture: above 1x, bits 25-31 hold the scale the
    // image was drawn at, in sixths (one for a texture of the console's size). A target drawn at 13/6 is 1387 texels
    // for the console's 640 (whole pixels), but its picture lies at 13/6 of a texel per the console's: read by its
    // texels over the console's, a copy drifted a pixel across the picture (Splinter Cell: Double Agent).
    static constexpr u32 stage_finer_shift = 25, stage_finer_mask = 0x7fu << stage_finer_shift;
    // The scale of the image a finer stage reads: a target's, or a copy cut from it at its scale.
    static void set_drawn_scale(std::array<u32, 4> &info, u32 sixths) {
        if (info[2] & stage_finer_mask) info[2] = (info[2] & ~stage_finer_mask) | sixths << stage_finer_shift;
    }
    // The convolution filters (MAG 4, MIN 7), with their kernel in FILTER bits 15:13: 1 quincunx, 2 gaussian, or 0 for a
    // stage that has none of the two. They weigh whole texels, at the spacing of the texture's own whatever its size on the
    // screen (measured on a console: nvxx_stage.glsl kernel_texels). A linear texture takes its MAG filter at any
    // footprint; a swizzled one switches between the two, so it has a kernel where both ask for it. Color textures of
    // one level in 2D, of unsigned bytes, with no border color; read by PROJECT2D and PROJECT3D (nvxx_stage.glsl). Direct3D resolves a supersampled picture through it: the dashboard's 1280x1152 into 640x576.
    static u32 convolution_kernel(const NVxx::graphics::tex_stage_t &tex) {
        const u32 color = (tex.format >> 8) & 0xff, kernel = tex.filter >> 13 & 7;
        if ((tex.filter >> 24 & 0xf) != 4 || kernel - 1 > 1 || (tex.format & 4u) || ((tex.format >> 4) & 0xf) == 3 ||
            NVxx::depth_texture_bits(color) || NVxx::texture_words(color) || (tex.filter >> 28) || (tex.address & 0xf) == 4 ||
            (tex.address >> 8 & 0xf) == 4)
            return 0;
        return NVxx::linear_format(color) || ((tex.filter >> 16 & 0x3f) == 7 && ((tex.format >> 16) & 0xf) <= 1) ? kernel : 0;
    }
    // A stage that reads one texel through the nearest filter: a linear texture whose MAG filter is nearest (it filters
    // so at any footprint), or a 2D swizzled color texture of one level whose MAG and MIN filters are both nearest.
    // Cubes, volumes, depth textures and mipmaps keep the host sampler's choice.
    static bool nearest_reads(const NVxx::graphics::tex_stage_t &tex) {
        if (convolution_kernel(tex)) return true; // the kernel's middle texel
        if ((tex.filter >> 24 & 0xf) != 1) return false;
        const u32 color = (tex.format >> 8) & 0xff, minify = tex.filter >> 16 & 0x3f;
        if (NVxx::linear_format(color)) return true;
        return !(tex.format & 4u) && ((tex.format >> 4) & 0xf) != 3 && ((tex.format >> 16) & 0xf) <= 1 &&
               (minify == 1 || minify == 3 || minify == 5) && !NVxx::depth_texture_bits(color);
    }
    // The same of a mipmapped swizzled texture read by its first level alone: MAG nearest, MIN 1 (nearest, no mipmaps).
    static bool first_level_nearest(const NVxx::graphics::tex_stage_t &tex) {
        const u32 color = (tex.format >> 8) & 0xff;
        return (tex.filter >> 24 & 0xf) == 1 && (tex.filter >> 16 & 0x3f) == 1 && !NVxx::linear_format(color) &&
               !(tex.format & 4u) && ((tex.format >> 4) & 0xf) != 3 && !NVxx::depth_texture_bits(color);
    }
    struct alignas(16) draw_state_gpu {
        std::array<u32, 8> color_icw{}, color_ocw{}, alpha_icw{}, alpha_ocw{};
        std::array<u32, 8> factor0{}, factor1{};
        std::array<u32, 16> params{};
        std::array<std::array<u32, 4>, 4> tex_info{};
        std::array<u32, 32> shader{};
        std::array<u32, 20> window{};
        std::array<u32, 8> color_key{};
        // A border colour no sampler gives: MoltenVK has transparent black, opaque black and white.
        std::array<u32, 8> border{};
    };
    static_assert(sizeof(draw_state_gpu) == 592);
    // The rasteriser cannot draw lines wider than one of the image's pixels.
    enum class topology : u8 { triangles, points, lines, line_quads };
    struct prepared_draw {
        const NVxx::graphics::draw_capture_t *command{};
        u32 first_index{}, index_count{}, state_index{}, vertex_state{}, vertex_base{};
        u32 first_part{}, part_count{};
        topology assembly{};
        bool alone{}; // not for one draw with the next: back faces' vertices
        u8 scaled_stages{}; // stages whose sampler adds the render scale's LOD bias (add_scale_lod_biases)
        u16 wrap{}; // the cylinder-wrapped coordinates (make_state), 4 bits a stage: s, t, r, q
        u32 back_records{}; // that many after the front ones'
        bool screen_shape{}; // above 1x, drawn in the screen's own pixels (screen_shape_draw): its own pipelines
    };
    using finish_step = void (NVxx_renderer::*)(NVxx::render_batch &batch, VkCommandBuffer command);
    void draw(NVxx::render_batch &work, finish_step finish);
    draw_state_gpu make_state(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);
    void ensure_state_buffer(size_t bytes);
    struct fragment_words {
        std::array<u32, 43> words{};
        bool operator==(const fragment_words &) const = default;
    };
    static fragment_words fragment_words_of(const draw_state_gpu &state);
    static void add_lod_biases(draw_state_gpu &state, const NVxx::graphics::draw_capture_t &draw);
    void add_scale_lod_biases(const NVxx::render_batch &work, std::vector<draw_state_gpu> &states,
                              std::vector<prepared_draw> &draws, i32 scale_bias);
    VkPipeline get_generic_pipeline(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend,
                                    u32 features);
    VkPipeline get_pipeline(const NVxx::graphics::render_state_t &state, topology assembly,
                            const fragment_words *fragment = nullptr,
                            NVxx::target_blend blend = NVxx::target_blend::none, bool *reads = nullptr,
                            bool blender = false);
    void set_raster_state(VkCommandBuffer command, const NVxx::graphics::render_state_t &state, topology assembly,
                          NVxx::target_blend blend);
    // MoltenVK records, encodes and frees every command.
    struct raster_values {
        u32 compare_mask{}, write_mask{}, reference{};
        u32 blend_enable{}, channels{};
        std::array<u32, 6> equation{};
        u32 cull{}, front{}, polygon{}, bias_enable{}, clamp{}, depth_test{}, depth_write{}, depth_op{}, stencil_test{};
        std::array<u32, 4> stencil_ops{};
    };
    struct pass_state {
        bool known{};
        raster_values raster;
        VkViewport viewport{};
        VkRect2D scissor{};
        VkPipeline pipeline{};
        f32 bias_slope{};
        std::array<f32, 4> blend_constants{};
    } in_pass;
    u64 generic_key(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend,
                    bool blender = false) const;
    u32 fragment_variant(const NVxx::graphics::render_state_t &state, NVxx::target_blend blend) const;
    // The batch being recorded: its draws, their states and the next draw's place (look_ahead).
    struct {
        const std::vector<prepared_draw> *draws;
        const std::vector<draw_state_gpu> *states;
        const size_t *next;
    } recording{};
    struct generic_form {
        NVxx::graphics::render_state_t state;
        topology assembly;
        u32 features;
    };
    generic_form generic_form_of(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend, u32 features) const;
    // A generic pipeline's key in `pipelines`, and whether it is built.
    u64 generic_place(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend, u32 features) const;
    bool generic_built(const NVxx::graphics::render_state_t &state, topology assembly, NVxx::target_blend blend, u32 features);
    void prebuild_generic();
    struct generic_prebuild;
    std::unique_ptr<generic_prebuild> prebuild;
    void adopt_prebuild();
    VkPipeline build_pipeline(const NVxx::graphics::render_state_t &state, topology assembly,
                              const fragment_words *fragment, NVxx::target_blend target, bool blender = false,
                              u32 extra = 0);
    struct specialized_key {
        u64 state{};
        fragment_words fragment{};
        bool operator==(const specialized_key &) const = default;
    };
    struct specialized_key_hash {
        size_t operator()(const specialized_key &key) const {
            u64 h = key.state;
            for (u32 word : key.fragment.words) h = (h ^ word) * 0x100000001b3ull;
            return static_cast<size_t>(h ^ (h >> 29));
        }
    };
    struct pipeline_compiler {
        struct job {
            specialized_key key{};
            NVxx::graphics::render_state_t state{};
            topology assembly{};
            std::vector<u32> program{};
            NVxx::target_blend blend{};
            bool blender{};
        };
        // Stacks large enough for the shader translator's recursion.
        enum kind { draws, transforms };
        pthread_t threads[2]{};
        bool started[2]{};
        std::mutex lock{};
        std::condition_variable wake[2]{};
        bool stopping{};
        std::deque<job> jobs[2]{};
        u32 building{}; // jobs taken from the queues and not yet built
        std::unordered_set<specialized_key, specialized_key_hash> asked{};
        std::set<std::vector<u32>> asked_transforms{};
        std::vector<std::pair<specialized_key, VkPipeline>> built{};
        std::vector<std::pair<std::vector<u32>, VkPipeline>> built_transforms{};
        bool unsaved[2]{};
        std::atomic<bool> failed{}; // a pipeline could not be made
        std::mutex saving{};
        // A draw's pipeline as the shader pack's file holds it: what makes it on any device, which keys it
        // with its own generic_key.
        struct pack_draw {
            NVxx::graphics::render_state_t state{};
            u8 assembly{}, blend{}, blender{}, unused{}; // topology, target_blend, bool, 0
            fragment_words fragment{};
        };
        // The pack's pipelines, taken only while no draw's own job waits, from when queue_shader_pack opens
        // them. A draw asking for one first queues its own job, and the pack's is dropped as it comes up:
        // whichever is taken first claims the key in asked (asked_transforms).
        std::deque<job> preload[2]{};
        bool preloading{};
        size_t preload_left{};
        // The machine starts once the pack is built (prebuild_progress counts it: preload_total of its pipelines on this
        // device), so its draws' pipelines are built by these threads as well as the draws' own.
        size_t preload_total{};
        std::vector<pthread_t> helpers{};
        std::mutex generating{}; // one transform module made at a time (build_program)
        std::chrono::steady_clock::time_point preload_started{};
        // What the file holds (pack_draws, pack_transforms: under pack_saving), what draws asked for since
        // (new_draws, new_transforms), the keys on this device of both (each held once), and how many of
        // each the pack holds.
        std::vector<pack_draw> pack_draws{}, new_draws{};
        std::vector<std::vector<u32>> pack_transforms{}, new_transforms{};
        std::unordered_set<specialized_key, specialized_key_hash> packed{};
        std::set<std::vector<u32>> packed_transforms{};
        size_t pack_entries[2]{};
        std::mutex pack_saving{};
        // Jobs queued for draws, those for pipelines the pack lacked, and the pack's jobs built and dropped.
        u64 asked_count[2]{}, new_count[2]{}, preload_built[2]{}, preload_dropped[2]{};
    };
    std::unique_ptr<pipeline_compiler> compiler{std::make_unique<pipeline_compiler>()};
    // Draws' own pipelines built while the draw waits: those the batch's draws to come lack too, and the building.
    void look_ahead(std::vector<pipeline_compiler::job> &jobs);
    void build_own(const std::vector<pipeline_compiler::job> &jobs);
    std::unordered_map<specialized_key, VkPipeline, specialized_key_hash> specialized{};
    bool specializing{true};
    // A specialized pipeline takes the color keys' modes as constants too, except on Adreno, whose
    // compiler, folding them, fails some pipelines and builds others wrong.
    bool fold_key_modes{true};
    void start_compiling(pipeline_compiler::kind kind);
    void enqueue_compile(pipeline_compiler::job &&job);
    void note_in_pack(const pipeline_compiler::job &job, pipeline_compiler::kind kind);
    void preload_finished(pipeline_compiler::kind kind, bool built);
    void compile_specialized(pipeline_compiler::kind kind);
    void stop_compiler();
    VkDescriptorSet make_descriptor(
        const std::array<VkImageView, 4> &views, const std::array<VkImageView, 4> &volumes,
        const std::array<VkImageView, 4> &signed_views, const std::array<VkSampler, 4> &samplers);
    bool add_descriptor_pool();
    VkShaderModule vertex_shader{}, fragment_shader{}, depth_fragment_shader{};
    VkShaderModule blend_fragment_shader{}, blend_depth_fragment_shader{};
    // The generic pipelines', by fragment_variant: each taking from the draw's state what its own have as constants; and, where the
    // GPU sets no blend while drawing, those that blend by a blender with one setting (uber_state).
    std::array<VkShaderModule, 8> uber_shaders{};
    std::array<VkShaderModule, 2> dual_shaders{};
    VkShaderModule reads_fragment_shader{}, reads_depth_fragment_shader{};
    // Where w_plane, for the draws to a w-buffer: the vertex stage giving the fragment stage each vertex's place
    // and 1/w, and the fragment variants taking w from them.
    VkShaderModule plane_vertex_shader{}, depth_plane_fragment_shader{}, blend_depth_plane_fragment_shader{},
                   reads_depth_plane_fragment_shader{};
    // The vertex stage for the triangle draws with cylinder-wrapped texture coordinates (make_state), and with the plane.
    VkShaderModule wrap_vertex_shader{}, plane_wrap_vertex_shader{};
    [[nodiscard]] bool shader_blends() const { return reads_fragment_shader && reads_depth_fragment_shader; }
    bool precise_math{};
    bool exact_edges{};
    // A w-buffer's depth from the plane of each triangle's own vertices (nvxx.frag pixel_w), not the
    // interpolated w.
    bool w_plane{};
    bool range_by_pixel{}; // NVIDIA, Intel: depth outside the range is culled by the shader, never clipped (setup)
    bool w_past_far{true}; // a w-buffer's draws past the far plane of z are drawn, as on the console
    // The values a draw hands its pixels are interpolated through the position's w and not straight across the screen: push flag
    // bit 29 (nvxx.vert), or 0.
    u32 through_w{};
    [[nodiscard]] bool plane_depth(const NVxx::graphics::render_state_t &state) const { return w_plane && state.w_buffer; }
    bool stereo{};
    bool flat_2d{true};
    f32 eye_separation{0.04f}, eye_convergence{1.f};
    [[nodiscard]] u32 eye_layers() const { return stereo ? 2u : 1u; }
    struct shown_colour {
        u32 offset{~0u}, frame{};
    };
    static constexpr u32 shown_frames = 4;
    std::array<shown_colour, 8> shown_colours{};
    u32 shown_clock{};
    [[nodiscard]] bool shown_lately(u32 color_offset) const;
    void note_shown(u32 color_offset);
    VkShaderModule load_draw_shader(const u32 *code, size_t bytes);
    std::vector<u32> shader_words(const u32 *code, size_t bytes, bool precise) const;
    VkShaderModule create_shader(const u32 *code, size_t bytes);
    bool local_read_ordered();
    [[nodiscard]] bool blends_in_shader(NVxx::target_blend target, bool blender = false) const;
    [[nodiscard]] colour_write writing_of(const NVxx::graphics::render_state_t &state, NVxx::target_blend target,
                                          bool blender = false) const;
    struct fixed_set {
        // Four quarters (fixed_index): plain, cylinder-wrapped coordinates (triangles), nearest texels picked in the
        // shader, and both.
        static constexpr u32 count = 4 * 2 * 2 * 2 * 2 * 2 * 2, quarter = count / 4;
        enum : u8 { waiting, building, built };
        std::array<std::atomic<u8>, count> progress{};
        std::array<VkPipeline, count> pipelines{};
        std::mutex lock{};
        std::condition_variable done{};
        std::atomic<bool> stopping{};
        std::vector<u32> order{};
        u32 counted{}; // of these, what a start waits for
        std::vector<pthread_t> threads{};
        std::chrono::steady_clock::time_point started{};
        std::atomic<u32> finished{};
    };
    std::unique_ptr<fixed_set> fixed{};
    u32 fixed_index(const NVxx::graphics::render_state_t &state, topology assembly, colour_write writing, bool biased,
                    bool wrap, bool snap) const;
    VkPipeline fixed_pipeline(u32 index);
    void build_fixed(u32 index);
    void start_fixed();
    void stop_fixed();
    void warm_transforms();
    VkDescriptorSetLayout pixel_layout{};
    std::vector<VkDescriptorPool> pixel_pools{};
    NVxx::target_blend target_blend_for(const NVxx::graphics::draw_capture_t &draw, u32 stage,
                                        const fragment_words &fragment, u32 &kind);
    // Kinds of draw reading their own target (target_blend_for), each a bit the GPU sets when one reads away from its
    // pixel. Past the limit a kind would be drawn as no target read at all, changing pictures with a session's
    // length: room for far more kinds than a game makes (Riddick, a hundred in its first minutes).
    static constexpr u32 target_kind_limit = 65536;
    host_buffer far_reads{};
    std::unordered_map<u64, u32> target_kinds{};
    std::vector<bool> far_kinds{};
    struct blend_inputs {
        std::array<u32, 70> words{};
        bool operator==(const blend_inputs &) const = default;
    };
    struct blend_inputs_hash {
        size_t operator()(const blend_inputs &inputs) const {
            u64 hash = 0xcbf29ce484222325ull;
            for (const u32 word : inputs.words) hash = (hash ^ word) * 0x100000001b3ull;
            return static_cast<size_t>(hash ^ hash >> 29);
        }
    };
    std::unordered_map<blend_inputs, NVxx::target_blend, blend_inputs_hash> target_blends{};
    void note_far_reads();
    // A clear of some colour channels only, CLEAR_SURFACE's R/G/B/A bits short of all four, which an
    // attachment clear cannot mask.
    VkShaderModule clear_vertex{}, clear_fragment{};
    VkPipelineLayout clear_layout{};
    std::array<VkPipeline, 16> clear_pipelines{};
    VkPipeline get_clear_pipeline(u32 channels);
    // A zeta buffer and the colour memory at its offset are the same words, Z24S8 as A8R8G8B8.
    // Mercenaries copies its multisampled depth into a 1x zeta buffer that way, drawn as colour.
    // A 2D blit that blends, or whose surface format fixes the alpha, is drawn the same way.
    VkShaderModule blit_fragment{}, zeta_colour_fragment{}, colour_zeta_fragment{}, zeta_y16_fragment{}, zeta_form_fragment{};
    static constexpr u32 zeta_set = 3;
    static constexpr VkShaderStageFlags zeta_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayout zeta_set_layout{};
    VkPipelineLayout zeta_layout{};
    VkPipeline blit_pipeline{}, colour_zeta_stencil_pipeline{};
    std::array<VkPipeline, 2> zeta_colour_pipeline{}, colour_zeta_depth_pipeline{}; // Z24S8, F24S8
    std::array<VkPipeline, 2> zeta_y16_pipeline{}; // Z24S8, F24S8
    std::array<bool, 2> zeta_y16_tried{};
    std::array<VkPipeline, 4> zeta_form_pipeline{}; // from Z24S8, F24S8, Z16, F16
    VkSampler zeta_sampler{};
    // forms: the one that turns a buffer of that format into the other number format instead, z16 or z24.
    bool make_zeta_pipelines(bool floating = false, bool forms = false, bool z16 = false);
    VkDescriptorSet make_zeta_descriptor(VkImageView first, VkImageView second);
    struct draw_push {
        f32 size[2];
        u32 state;
        f32 depth_scale;
        u32 vertex_base;
        f32 depth_bias, clip_min, clip_max, depth_factor;
        u32 flags;
        f32 point_size;
        f32 line_width;
        u32 target_key;
        f32 eye_shift, convergence;
        f32 depth_rcp; // 1 / depth_scale, rounded once, for the vertex stage's exact depth quotient
        f32 viewport[2];
        // A triangle draw's cylinder-wrapped coordinates, 4 bits a stage, and its first index, for nvxx.vert's variant
        // (NVXX_CYLINDER_WRAP); edges is a vec4 in nvxx.frag, 16-byte aligned.
        u32 wrap, wrap_first;
        // Above 1x, the clip's edges in the image's pixels and half a sample at 1x (nvxx_stage.glsl texture_stage).
        f32 edges[4];
        f32 edge_half;
        // Above 1x, for a pass that reads render targets (nvxx.vert pass_coordinates): each stage's, width, height << 16 and
        // bit 31 for coordinates in texels; 0 for a stage that reads none. Pushed for such a pass only.
        u32 pass_sizes[4];
    };
    // nvxx.vert's and nvxx.frag's explicit offsets.
    static_assert(offsetof(draw_push, depth_rcp) == 60 && offsetof(draw_push, viewport) == 64 && offsetof(draw_push, wrap) == 72 &&
                  offsetof(draw_push, edges) == 80);
    void set_depth(draw_push &push, const NVxx::graphics::draw_capture_t &draw,
                   const NVxx::graphics::render_state_t &state, VkCommandBuffer command);
    VkDescriptorSetLayout descriptor_layout{};
    std::vector<VkDescriptorPool> descriptor_pools{};
    size_t descriptor_pool_in_use{};
    struct texture_binding {
        std::array<VkImageView, 4> views{}, volumes{}, signed_views{};
        std::array<VkSampler, 4> samplers{};
        bool operator==(const texture_binding &) const = default;
    };
    // The handles' own bits, mixed: libc++'s std::hash of a pointer runs CityHash over its bytes, 16 of them a draw.
    struct texture_binding_hash {
        size_t operator()(const texture_binding &b) const {
            u64 h = 0;
            const auto mix = [&h](const void *handle) { h = (h ^ reinterpret_cast<uintptr_t>(handle)) * 0x9e3779b97f4a7c15ull; };
            for (VkImageView view : b.views) mix(view);
            for (VkImageView view : b.volumes) mix(view);
            for (VkImageView view : b.signed_views) mix(view);
            for (VkSampler sampler : b.samplers) mix(sampler);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };
    // The last binding make_descriptor answered, and its set: consecutive draws with the same textures (a batch's
    // descriptor sets go at its start, the last one with them).
    texture_binding last_binding{};
    VkDescriptorSet last_binding_set{};
    std::unordered_map<texture_binding, VkDescriptorSet, texture_binding_hash> descriptor_sets{};
    VkPipelineLayout pipeline_layout{};
    std::unordered_map<u64, VkPipeline> pipelines{};
    VkBuffer state_buffer{};
    void *state_allocation{};
    void *state_map{};
    size_t state_capacity{};
    // Each draw's state starts at a multiple of the device's uniform buffer offset alignment: a draw
    // binds its own as a dynamic offset.
    size_t state_stride{sizeof(draw_state_gpu)};
    u64 render_generation{};
    u64 undrawn_depth_render{}; // the last render that read a depth texture nothing drew,
    u32 undrawn_depth_renders{}; // and how many have (get_texture)
#if defined(NVXX_KEPT_VERTICES)
    host_buffer raw_arena{};
    NVxx::kept_ring raw_ring{u32{32} << 20};
    const NVxx::graphics::raw_run_table *raw_table{};
    u64 raw_serial{};
    void place_raw(const NVxx::graphics::draw_capture_t &inputs, u32 at);
    bool keep_raw(u64 id, const u8 *bytes, u32 size, u32 &offset);
    void gather_kept_raw(VkCommandBuffer command, VkDescriptorSet vertex_set);
    VkShaderModule gather_shader{};
    VkPipeline gather_pipeline{};
#endif

    struct alignas(16) vertex_state_gpu {
        std::array<u32, 4> control{}, record{};
        std::array<i32, 16> slot{};
        std::array<std::array<f32, 4>, 16> constant_attribute{};
        // SET_POINT_PARAMS, eight floats: the fixed function's point size from the eye distance.
        std::array<f32, 8> point_params{};
        std::array<u32, 4> point{};
        std::array<u32, 4> raw{};
        std::array<u32, 16> raw_at{}, raw_format{};
    };
    static_assert(sizeof(vertex_state_gpu) == 544);
    static constexpr u32 vertex_outputs = 9;
    struct alignas(16) fixed_state_gpu {
        std::array<std::array<std::array<f32, 4>, 8>, 8> lights{};
        std::array<u32, 4> control{};
        std::array<f32, 4> scene{}, factor{}, eye{};
        std::array<std::array<u32, 4>, 4> texgen{};
        std::array<std::array<f32, 4>, 16> texgen_plane{};
        std::array<u32, 4> texture_matrix_enable{};
        std::array<std::array<f32, 4>, 16> texture_matrix{};
        std::array<u32, 4> fog{};
        std::array<f32, 4> fog_coefficients{};
        std::array<f32, 4> fog_plane{};
        std::array<f32, 4> shininess{}, local_shininess{};
    };
    static_assert(sizeof(fixed_state_gpu) == 1760);
    struct vertex_program {
        u32 first{}, count{};
        bool writes_fog{};
    };
    // What a draw's vertices are transformed with, found once in a batch for a program, where it starts and the
    // fixed-function state.
    struct vertex_setup {
        u32 program{}, instructions{}, fixed{};
        std::vector<std::array<u32, 4>> *group{};
    };
    // Draws that want more of one than that are not in setups but in odd_setups.
    // specular: what leaves in v1, what the pipeline makes (kept), that with alpha 1, or black with alpha 1, which
    // the fixed function's draws have as their vertices' (hides_specular).
    enum class specular_kind : u8 { kept, opaque, black };
    struct odd_setup : vertex_setup {
        specular_kind specular{};
        bool carries_fog{}, two_side{}, hides_specular{};
        bool odd() const { return carries_fog || two_side || hides_specular; }
    };
    struct setup_key {
        const void *program{}, *fixed{}; // no program: the fixed function
        u32 start{};
        bool operator==(const setup_key &) const = default;
    };
    struct setup_key_hash {
        size_t operator()(const setup_key &key) const {
            const u64 h = (std::bit_cast<u64>(key.program) * 0x9e3779b97f4a7c15ull ^ std::bit_cast<u64>(key.fixed)) * 0x9e3779b97f4a7c15ull ^ key.start;
            return static_cast<size_t>(h ^ h >> 29);
        }
    };
    struct vertex_batch {
        std::vector<std::array<f32, 4>> inputs;
        std::vector<vertex_state_gpu> states;
        std::vector<std::array<u32, 4>> programs;
        std::vector<std::array<f32, 4>> constants;
        std::vector<fixed_state_gpu> fixed;
        std::vector<std::array<u32, 4>> chunks, workgroups;
        // Dispatches on one encoder run in turn.
        struct transform_dispatch {
            VkPipeline pipeline{};
            u32 first{}, count{};
        };
        std::vector<transform_dispatch> dispatches;
        std::map<std::pair<u32, u32>, std::vector<std::array<u32, 4>>> grouping;
        std::vector<u32> indices;
        std::vector<std::array<u32, 2>> segments;
        std::vector<u32> parts;
        NVxx::raw_layout raw;
#if defined(NVXX_KEPT_VERTICES)
        std::vector<std::tuple<const u8 *, u32, u32>> raw_copies;
        std::vector<VkBufferCopy> raw_regions;
#else
        std::vector<std::pair<const std::vector<u8> *, u32>> raw_copies;
#endif
        u32 raw_bytes{};
        std::vector<std::array<u32, 4>> decode_chunks;
        u32 decode_count{};
#if defined(NVXX_KEPT_VERTICES)
        u32 first_region{};
#endif
        std::vector<u32> raw_states;
        u32 raw_inputs{};
        u32 index_end{}, gpu_triangles{};
        bool wraps{}; // a draw whose coordinates wrap around a cylinder, its vertex stage reading the indices (make_state)
        struct index_run { u32 at, from, count; };
        std::vector<index_run> index_runs;
        std::vector<std::array<u32, 8>> index_records;
        std::vector<u32> index_elements, expected;
        u32 vertices{};
        std::unordered_map<const void *, u32> constants_at;
        std::unordered_map<setup_key, vertex_setup, setup_key_hash> setups;
        std::unordered_map<setup_key, odd_setup, setup_key_hash> odd_setups;
        std::unordered_map<const void *, u32> fixed_at;
        std::map<std::pair<const void *, u32>, vertex_program> program_at;
        std::vector<std::vector<std::array<u32, 4>> *> fog_groups; // of the programs that write oFog
        u32 fog_seen{}; // the last of their states looked at, and one
        std::unordered_map<u32, u32> back_programs;
        std::unordered_map<const void *, u32> fixed_back_at;
        std::vector<std::array<u32, 4>> general_chunks; // general_transform()'s
        std::map<std::pair<const void *, u32>, u32> fixed_carrying;
        std::unordered_map<u32, f32> carried;
        void clear();
    };
    vertex_program decode_program(const NVxx::VSH::program_words &words, u32 start, specular_kind specular);
    std::pair<u32, u32> back_program(std::pair<u32, u32> front, specular_kind specular);
    void add_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, vertex_state_gpu &state,
                      const vertex_setup &setup);
    void add_odd_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, vertex_state_gpu &state,
                          const setup_key &key);
    odd_setup make_setup(const NVxx::graphics::draw_capture_t &draw, const setup_key &key);
    u32 fixed_with_fog(const NVxx::fixed_function_state &state, u32 fixed);
    void add_back_faces(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, specular_kind specular);
    static fixed_state_gpu fixed_to_gpu(const NVxx::fixed_function_state &front, bool back = false);
    template<bool debug, bool check> bool prepare_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);
    template<typename T>
    static u32 share(std::vector<T> &pool, std::unordered_map<const void *, u32> &at, const void *block, size_t count);
    VkDescriptorSet upload_vertices();
    std::vector<u32> transform_words(std::pair<u32, u32> program) const;
    VkPipeline specialized_transform(const std::vector<u32> &words);
    VkPipeline build_transform(const std::vector<u32> *words, VkShaderModule module, VkPipelineCache into = {});
    VkPipeline build_program(const std::vector<u32> &words);
    std::map<std::vector<u32>, VkPipeline> specialized_transforms{};
    void transform_vertices(VkCommandBuffer command, VkDescriptorSet vertex_set);
    void compare_vertices(const std::vector<prepared_draw> &draws);
    // The vertex unit's oFog, kept between vertices, draws and frames: a program that does not write it gives
    // its vertices what the last one to write it did. pending_fog is what that one's last vertex ran with: it does
    // not run until a draw wants the value.
    f32 carried_fog();
    void find_fog_writer();
    std::vector<prepared_draw> prepared_draws;
    struct {
        std::shared_ptr<const NVxx::VSH::program_words> program;
        std::shared_ptr<const NVxx::graphics::constant_block> constants;
        std::array<std::array<f32, 4>, 16> attributes{};
        u32 start{};
    } pending_fog;
    f32 fog_carry{};
    vertex_batch batch;
    host_buffer vertex_inputs, vertex_states, vertex_programs, vertex_constants, fixed_states, vertex_chunks,
        transformed, index_buffer, segment_buffer, vertex_raw, vertex_of, index_record_buffer,
        index_element_buffer, decode_chunk_buffer;
    static constexpr VkBufferUsageFlags raw_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
#if defined(NVXX_KEPT_VERTICES)
    static constexpr size_t vertex_set_buffers = 15;
#else
    static constexpr size_t vertex_set_buffers = 14;
#endif
    VkDescriptorSetLayout vertex_layout{};
    VkDescriptorPool vertex_pool{};
    VkShaderModule transform_shader{}, general_transform_shader{};
    static constexpr u32 transform_slots[4] = {16, 32, 64, 96};
    VkShaderModule transform_specialized_shaders[4]{};
    static i32 transform_slots_class(u32 length) {
        for (i32 n = 0; n < 4; ++n)
            if (length <= transform_slots[n]) return n;
        return -1;
    }
    // Qualcomm's Adreno: first builds of the 64- and 96-slot modules took the Quest 3 21 s and 47 s
    // and raised the process's peak memory by 0.6 and 1 GB.
    u32 transform_slots_max{96};
    std::unique_ptr<nvxx_program_generator> transform_generator;
    bool generate_transforms{}, trim_draws{};
    i64 transform_words_most{-1};
    VkPipelineLayout transform_layout{};
    VkPipeline transform_pipeline{}, general_transform_pipeline{};
    VkPipeline general_transform();
    bool vertex_check{};
    u64 checked_renders{}, checked_vertices{}, check_mismatches{};

    // A zeta buffer: the depth and stencil every colour target bound with it draws against. The card
    // keeps one in memory at its offset whichever colour surface goes with it: a double-buffering
    // driver binds both back buffers to one and clears it while either is bound.
    struct depth_target {
        VkImage image{};
        VkImageView view{}, sample_view{}, stencil_view{};
        VkImageView eyes_view{};
        void *allocation{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u32 zeta_offset{}, zeta_pitch{}, width{}, height{}, sixths{scale_one};
        bool z24{}, floating{}; // Z24S8, F24S8
        bool under_colour{}; // a gpu_surface has its offset and pitch
        bool two_forms{}; // another target is the same memory in the other number format (take_other_form)
        u64 written{};
        VkImage colour{};
        VkImageView colour_view{};
        std::array<VkImageView, 5> colour_sample_views{};
        void *colour_allocation{};
        VkImageLayout colour_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u64 colour_written{};
        u32 colour_x{}, colour_y{}; // the colour image holds the words from there on: a texture inside the buffer
        // Its words as a linear Y16 texture twice as wide, two 16-bit halves each.
        VkImage y16{};
        VkImageView y16_view{}, y16_sample_view{};
        void *y16_allocation{};
        VkImageLayout y16_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u64 y16_written{};
        // The depths of a smaller linear depth texture's rows and columns, at the texture's size (depth_corner).
        VkImage corner{};
        VkImageView corner_view{};
        void *corner_allocation{};
        VkImageLayout corner_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u32 corner_width{}, corner_height{};
        u64 corner_written{};
    };
    struct gpu_surface {
        u32 color_offset{}, zeta_offset{}, width{}, height{}, pitch{}, type{}, format{}, sixths{scale_one};
        VkImage color{};
        VkImageView color_view{}, color_sample_view{};
        VkImageView color_eyes_view{}, color_right_view{};
        std::array<VkImageView, 6> color_order_views{};
        void *color_allocation{};
        VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkDescriptorSet pixel_set{};
        VkDescriptorPool pixel_pool{};
        depth_target *depth{};
        u64 drawn{};
        // "Tiny blur targets" Draw both: a small target's console-size copy, drawn by each of its draws
        // after the full-scale one (draw's mirror pass), read where a rectangle draws it back into a larger target
        // and by the CPU (twin_read); twin_valid while every write since it was made reached both.
        gpu_surface *twin{};
        bool twin_valid{}, is_twin{};
        // The console-size picture a shrinking read of it takes (wide_view), and the halving steps between.
        VkImage wide{}, wide_steps{};
        void *wide_allocation{}, *wide_steps_allocation{};
        VkImageLayout wide_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u32 wide_step_count{};
        u64 wide_drawn{};
        // Shrinking: console_made while a chain's step (console_step) shows in it, each of the card's pixels one color: every
        // smooth read then takes the console-size picture, not those blocks. console_pure while nothing finer was drawn since:
        // it shrinks exactly, by the middle of each pixel; mixed with finer drawing it is averaged.
        bool console_made{}, console_pure{};
        std::array<VkImageView, 6> wide_views{};
        static constexpr u32 every_channel = 0x01010101;
        u32 channels{}; // written, as SET_COLOR_MASK has them, since it last held a zeta buffer's words
        bool over_zeta{}; // a depth_target has its offset and pitch
        bool smaller_alias{}; // a larger target lays out its offset, pitch and format alike (layout_aliases)
        bool format_alias{}; // a linear target of another format has its offset and pitch
        bool row_inner{}; // it starts inside a larger linear target's rows, of its pitch and format (row_holder)
        bool pixel_read{};
        VkImage resolve{};
        void *resolve_allocation{};
        VkImageLayout resolve_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        // An R8G8B8A8_SNORM view, which the target's image, not MUTABLE_FORMAT, cannot have.
        VkImage copy{};
        void *copy_allocation{};
        VkImageLayout copy_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u64 copy_drawn{};
        std::array<VkImageView, 6> copy_views{}, copy_signed_views{};
        u32 copy_width{}, copy_height{};
        VkImageView copy_store_view{};
        VkImage check{};
        void *check_allocation{};
        VkImageLayout check_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkImageView check_view{};
        VkDescriptorSet box_set{};
        VkImageView box_view{};
        u64 other_writes{};
        struct written_box {
            bool open{};
            u64 batch{}, other{};
            size_t first{};
        } box;
        // Sub-rectangles of it pitch-linear textures read inside its memory, at its pitch:
        // Prince of Persia's glow chain draws each smaller image below the last in one target and
        // reads it back so. And its pixels in the top-left corner of a swizzled texture larger than
        // its clip, the rest clear.
        struct region {
            u32 x{}, y{}, width{}, height{};
            VkImage image{};
            void *allocation{};
            VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
            u64 copied{};
            std::array<VkImageView, 6> views{};
        };
        std::vector<region> regions{};
    };
    VkDescriptorSet pixel_set_of(gpu_surface &target);
    // A draw of particles that each draw into a scratch corner of the target and then read it (plan_scratch): a particle's
    // triangles of the two kinds, and its slot's offset from the corner, in 1x pixels.
    struct scratch_particle {
        u32 corner_first, corner_end, read_first, read_end;
        i32 to_x, to_y;
    };
    // Particles [first, end), and what the batch before drew, for the target's copy.
    struct scratch_batch {
        u32 first, end, copies_first, copies_end;
    };
    struct scratch_shift {
        u32 record, count;
        i32 dx, dy;
    };
    struct {
        std::vector<scratch_particle> particles;
        std::vector<scratch_batch> batches;
        std::vector<scratch_shift> shifts;
        std::vector<VkImageCopy> copies, regions;
        std::array<i32, 4> corner{}; // x0, y0, x1, y1
        gpu_surface slots{};
        depth_target depth{};
        VkShaderModule shader{};
        VkPipelineLayout layout{};
        VkPipeline pipeline{};
        u64 draws{}, batches_drawn{};
    } scratch;
    void make_scratch();
    void destroy_scratch();
    bool ensure_scratch_slots(const gpu_surface &target);
    bool plan_scratch(const NVxx::graphics::draw_capture_t &draw, u32 stage, const gpu_surface &target, bool window_clipped);
    void shift_scratch_reads(u32 vertex_base, u32 stage, u32 sixths);
    VkRect2D scratch_corner(const gpu_surface &target, i32 around) const;
    void leave_scratch_corner(VkCommandBuffer command, const gpu_surface &target, u32 end, VkImage image, VkImageLayout &layout);
    void draw_scratch_quads(VkCommandBuffer command, gpu_surface &target, const scratch_batch &batch, u32 first_index,
                            VkImageLayout drawn_layout);
    struct surface_key {
        u32 color{}, zeta{}, width{}, height{}, pitch{}, zeta_pitch{}, format{}, type{};
        bool operator==(const surface_key &) const = default;
    };
    struct surface_key_hash {
        size_t operator()(const surface_key &key) const {
            u64 hash = 1469598103934665603ull;
            for (u32 value : {key.color, key.zeta, key.width, key.height, key.pitch,
                              key.zeta_pitch, key.format, key.type}) {
                hash ^= value;
                hash *= 1099511628211ull;
            }
            return static_cast<size_t>(hash ^ (hash >> 32));
        }
    };
    gpu_surface *get_surface(const NVxx::graphics::surface_t &state);
    void lay_out(gpu_surface &surface, u32 type);
    // The last surface get_surface found for a key and the state's size: each command asks for its target twice,
    // nearly always the one before's. Forgotten whenever surfaces or surface_extents change.
    surface_key last_surface_key{};
    u32 last_surface_width{}, last_surface_height{};
    gpu_surface *last_surface{};
    gpu_surface *latest_alias(gpu_surface *surface);
    void take_alias_colour(VkCommandBuffer command, gpu_surface *target);
    static bool layout_aliases(const gpu_surface &a, const gpu_surface &b);
    void note_alias_sizes(u32 offset);
    void give_larger_aliases(VkCommandBuffer command, gpu_surface &drawn);
    gpu_surface *row_holder(const gpu_surface &inner, u32 &x, u32 &y);
    void note_row_aliases();
    void copy_rows(VkCommandBuffer command, gpu_surface &from, u32 from_x, u32 from_y, gpu_surface &to, u32 to_x,
                   u32 to_y, u32 width, u32 height);
    void take_row_holder(VkCommandBuffer command, gpu_surface &inner);
    void give_row_holder(VkCommandBuffer command, gpu_surface &inner);
    void copy_blit(VkCommandBuffer command, gpu_surface &target, const NVxx::graphics::blit_capture_t &blit);
    bool draw_blit(VkCommandBuffer command, gpu_surface &source, gpu_surface &target, const VkRect2D &from,
                   const VkRect2D &to, u32 beta, u32 alpha);
    // x, y: where in the zeta buffer the texture starts, in its pixels; left out, only a texture at its start.
    depth_target *zeta_read_as_colour(const NVxx::graphics::tex_stage_t &stage, u32 *x = nullptr, u32 *y = nullptr);
    bool zeta_as_colour(VkCommandBuffer command, depth_target &depth, u32 x = 0, u32 y = 0);
    bool zeta_as_y16(VkCommandBuffer command, depth_target &depth);
    bool depth_corner(VkCommandBuffer command, depth_target &depth, u32 width, u32 height);
    bool draw_zeta_words(VkCommandBuffer command, depth_target &depth, VkImage into, VkImageLayout &layout,
                         VkImageView view, VkExtent2D extent, bool argb, bool y16 = false, u32 x = 0, u32 y = 0);
    void take_zeta_colour(VkCommandBuffer command, gpu_surface &target);
    void find_zeta_pairs();
    [[nodiscard]] bool zeta_pairs_with(const depth_target &depth, const gpu_surface &colour) const;
    VkImageView zeta_colour_view(depth_target &depth, u32 color);
    VkImageView surface_sample_view(gpu_surface &surface, u32 color);
    VkImageView sample_copy_view(VkCommandBuffer command, gpu_surface &surface, u32 color, bool signed_channels,
                                 size_t through);
    gpu_surface *region_surface(const NVxx::graphics::tex_stage_t &stage, u32 &x, u32 &y);
    bool region_stale(const gpu_surface &surface, u32 x, u32 y, u32 width, u32 height) const;
    // A small target: at most 320x256 pixels and no zeta buffer, as a glow's, a bloom's or a blur's are.
    static bool tiny_size(u32 width, u32 height, u32 zeta_offset) {
        return !zeta_offset && static_cast<u64>(width) * height <= 320u * 256u;
    }
    bool shares_memory(const gpu_surface &surface) const;
    // A linear read of a target above 1x into a small target's console-size copy at least 1.9 times smaller across or down: the console
    // weighs whole texels of its own size, so the read takes the target's picture at that size (wide_view).
    bool reads_wide(const gpu_surface &source, const gpu_surface &target, const NVxx::graphics::tex_stage_t &stage) const {
        const u32 minify = stage.filter >> 16 & 0x3f;
        return source.sixths != scale_one && target.sixths == scale_one && target.is_twin &&
               (minify == 2 || minify == 4 || minify == 6) &&
               (static_cast<u64>(source.width) * 10 >= static_cast<u64>(target.width) * 19 ||
                static_cast<u64>(source.height) * 10 >= static_cast<u64>(target.height) * 19);
    }
    static bool wide_stale(const gpu_surface &surface) { return !surface.wide || surface.wide_drawn != surface.drawn; }
    VkImageView wide_view(VkCommandBuffer command, gpu_surface &surface, u32 color);
    VkImageView region_copy_view(VkCommandBuffer command, gpu_surface &surface, u32 x, u32 y, u32 width, u32 height,
                                 u32 color);
    void destroy_sample_copy(gpu_surface &surface);
    static void forget_sample_copy(gpu_surface &surface);
    static constexpr u32 copy_box_slots = 16384;
    struct box_push {
        u32 mode, slot, margin, total;
        u32 width, height;
        f32 scale_x, scale_y;
        u32 range[12][2];
    };
    VkShaderModule copy_box_shader{}, copy_bounds_shader{};
    VkDescriptorSetLayout copy_box_set_layout{}, copy_bounds_set_layout{};
    VkPipelineLayout copy_box_layout{}, copy_bounds_layout{};
    VkPipeline copy_box_pipeline{}, copy_bounds_pipeline{};
    VkDescriptorPool copy_box_pool{};
    VkDescriptorSet copy_bounds_set{};
    host_buffer copy_boxes{};
    u32 copy_box_next{};
    VkDescriptorSet batch_vertex_set{};
    VkCommandBuffer bounds_command{};
    bool bounds_recorded{};
    bool copy_box_check{};
    u64 box_copies{}, box_checks{}, whole_copies[5]{};
    void make_copy_box();
    bool make_box_set(gpu_surface &surface);
    std::vector<std::pair<u32, u32>> box_ranges;
    bool copy_by_box(VkCommandBuffer command, gpu_surface &surface, size_t through);
    VkImageView make_swizzled_view(VkImage image, VkFormat format, VkComponentMapping components, u32 layers = 1);
    gpu_surface *colour_over_zeta(depth_target &depth);
    void take_other_form(VkCommandBuffer command, depth_target &depth);
    void colour_as_zeta(VkCommandBuffer command, depth_target &depth, gpu_surface &colour);
    // Z format (SET_SURFACE_FORMAT bits 7:4). Multisampling (bits 15:12) is how a target views the
    // memory, not other memory: a view of 320x240 pixels at four samples and one of 640x480 at one
    // are the same buffer. Doom 3 draws its shadow volumes, stencil only, through such a view of
    // the zeta buffer its lights test.
    struct depth_key {
        u32 zeta{}, pitch{}, format{};
        bool operator==(const depth_key &) const = default;
    };
    struct depth_key_hash {
        size_t operator()(const depth_key &key) const {
            u64 hash = 1469598103934665603ull;
            for (u32 value : {key.zeta, key.pitch, key.format}) {
                hash ^= value;
                hash *= 1099511628211ull;
            }
            return static_cast<size_t>(hash ^ (hash >> 32));
        }
    };
    depth_target *get_depth(const NVxx::graphics::surface_t &state, u32 width, u32 height);
    bool make_depth_image(depth_target &depth, VkCommandBuffer into = VK_NULL_HANDLE);
    void destroy_depth(depth_target &depth);
    bool fits_device(VkExtent3D extent) const;
    bool make_color_image(gpu_surface &surface, u32 width, u32 height, u32 sixths);
    u32 render_sixths{scale_one}, requested_sixths{scale_one};
    bool draw_both{}, requested_draw_both{};
    bool shrunk{}, requested_shrunk{};
    bool shrinking() const { return shrunk && render_sixths != scale_one; }
    static bool smooth_read(const NVxx::graphics::tex_stage_t &stage) {
        const u32 minify = stage.filter >> 16 & 0x3f;
        return minify == 2 || minify == 4 || minify == 6;
    }
    // Shrinking: whether a screen-shaped pass into target reads source at the console's size. A small target always (the
    // chain's next step, or the draw back over the scene); a larger one only as the chain's first step takes it, into a small
    // target at least 1.9 times smaller across or down. A copy of the scene at its own size stays at the render scale, and so
    // does a read through the nearest filter: it may take data packed in colors (Need for Speed: Most Wanted's depths), of
    // which no average means anything.
    bool reads_shrunk(const gpu_surface &source, const gpu_surface &target, const NVxx::graphics::tex_stage_t &stage) const {
        if (source.sixths == scale_one || &source == &target || !smooth_read(stage)) return false;
        if (twin_candidate(source)) return true;
        return twin_candidate(target) && (static_cast<u64>(source.width) * 10 >= static_cast<u64>(target.width) * 19 ||
                                          static_cast<u64>(source.height) * 10 >= static_cast<u64>(target.height) * 19);
    }
    bool mirroring() const { return draw_both && render_sixths != scale_one; }
    // A target a console-size copy is kept for: tiny_size, and no other target or zeta buffer in its memory.
    bool twin_candidate(const gpu_surface &surface) const {
        return tiny_size(surface.width, surface.height, surface.zeta_offset) && !surface.format_alias && !surface.row_inner &&
               !surface.smaller_alias && !surface.over_zeta && !shares_memory(surface);
    }
    bool twin_levels(const NVxx::graphics::tex_stage_t &stage, const gpu_surface &base);
    u32 mip_chain_key(const NVxx::graphics::tex_stage_t &stage);
    gpu_surface *ensure_twin(gpu_surface &surface);
    void resync_twin(VkCommandBuffer command, gpu_surface &surface); // the copy from the full-scale picture, shrunk
    void drop_twins();
    gpu_surface *held_target(const target_info &target);
    // What sampled_surface gives for a target with a current copy: the copy in a mirror pass, and in a draw back
    // by a rectangle into a larger target that is not itself mirrored (twin_reader_area, its size).
    enum class twin_read : u8 { none, mirror, composite };
    twin_read twin_reads{};
    u64 twin_reader_area{};
    void render_scale_now();
    // maxImageDimension2D: 16384 on Apple's GPUs, 32768 on desktop NVIDIA and AMD ones.
    u32 fit_sixths{scale_most};
    void fit_commands(const std::vector<NVxx::graphics::render_command> &commands);
    bool make_resolve_image(gpu_surface &surface);
    bool resolve_surface(VkCommandBuffer command, gpu_surface &surface);
    bool load_surface_rgba(gpu_surface &surface, const u32 *pixels);
    bool read_surface_pixels(gpu_surface &surface, u32 *destination);
    static u32 rgba_from_surface(u32 format, u32 value);
    static u32 surface_pixel_bytes(u32 format);
    gpu_surface *find_color_surface(u32 address, u32 width = 0, u32 height = 0);
    gpu_surface *latest_drawn(u32 offset);
    gpu_surface *sampled_surface(const NVxx::graphics::tex_stage_t &stage);
    // A mipmapped texture over a render target whose smaller levels are render targets too, each drawn where the
    // texture's layout puts that level (Halo's water draws its ripple normal map's levels one by one): the levels
    // copied into one image, current while each level's target is the one copied, as drawn then.
    struct mip_chain {
        VkImage image{};
        void *allocation{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        VkImageView view{};
        u32 width{}, height{}, levels{}, sixths{};
        std::array<VkImage, 13> sources{};
        std::array<u64, 13> drawn{};
    };
    std::unordered_map<u32, mip_chain> mip_chains;
    u32 chain_levels(const NVxx::graphics::tex_stage_t &stage, u32 color, std::array<gpu_surface *, 13> &levels);
    mip_chain *current_mip_chain(const NVxx::graphics::tex_stage_t &stage, u32 color);
    void make_mip_chain(VkCommandBuffer command, const NVxx::graphics::tex_stage_t &stage, u32 color);
    void destroy_mip_chains();
    // A cube map whose six faces are render targets, each drawn where the texture's layout puts that face (Project
    // Gotham Racing 2's car reflections, drawn every frame): the faces copied into the layers of one image, current
    // while each face's target is the one copied, as drawn then.
    struct cube_image {
        VkImage image{};
        void *allocation{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        std::array<VkImageView, 6> views{}; // by surface_sample_view's channel order
        u32 width{}, height{}, sixths{}, format{}; // the faces' SET_SURFACE_FORMAT bits 3:0
        std::array<VkImage, 6> sources{};
        std::array<u64, 6> drawn{};
    };
    std::unordered_map<u32, cube_image> cube_images;
    bool cube_faces(const NVxx::graphics::tex_stage_t &stage, u32 color, std::array<gpu_surface *, 6> &faces);
    cube_image *current_cube(const NVxx::graphics::tex_stage_t &stage, u32 color);
    void make_cube(VkCommandBuffer command, const NVxx::graphics::tex_stage_t &stage, u32 color);
    VkImageView cube_view(cube_image &cube, u32 color);
    void destroy_cube_images();
    void mark_brought(const NVxx::render_batch &batch, gpu_surface &surface);
    u64 draw_serial{};
    depth_target *find_depth_target(u32 address, u32 width = 0, u32 height = 0);
    void destroy_surface(gpu_surface &surface);
    void measure_surfaces(const std::vector<NVxx::graphics::render_command> &commands);
    bool read_image_rgba(VkImage image, VkImageLayout &layout,
                         u32 width, u32 height, u32 *destination);
    bool write_image_rgba(VkImage image, VkImageLayout &layout,
                          u32 width, u32 height, const u32 *source, u32 layers = 1);
    // A desktop driver clips each clear to a band of the same surface.
    std::unordered_map<surface_key, gpu_surface, surface_key_hash> surfaces{};
    std::unordered_map<depth_key, depth_target, depth_key_hash> depth_targets{};
    std::unordered_map<surface_key, std::pair<u32, u32>, surface_key_hash> surface_extents{};

    struct gpu_texture {
        VkImage image{};
        VkImageView view{};
        void *allocation{};
        u32 width{}, height{}, layers{}, levels{}, depth{};
        VkFormat format{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        bool volume{};
        bool own_image{};
        VkImageView signed_view{};
        std::vector<u8> source;
        VkDeviceSize staged_offset{};
        size_t staged_bytes{};
        bool staged_on_gpu{};
        bool undecodable{};
        bool blocks{};
        // Memory without the targets drawn over it composed in: no draw of its batch reads it (find_unread_textures).
        bool uncomposed{};
    };
    // A stage switched off (CONTROL0 bit 30), of no size or larger than 4096 texels a side samples white.
    static bool samples_white(const NVxx::graphics::tex_stage_t &stage, const NVxx::texture_layout &layout) {
        return !(stage.control0 & (1u << 30)) || !layout.width || !layout.height || layout.width > 4096 ||
               layout.height > 4096;
    }
    gpu_texture *get_texture(const NVxx::graphics::tex_stage_t &stage, draw_state_gpu &state, u32 slot,
                             bool sampled);
    gpu_texture *decode_volume(gpu_texture &texture, const NVxx::texture_layout &layout,
                               const NVxx::graphics::tex_stage_t &stage);
    void apply_textures(NVxx::render_batch &batch);
    // The batch's texture switches at the command next names (render_batch::texture_switches); the command of the
    // switches after them, or none.
    const NVxx::graphics::render_command *switch_textures(NVxx::render_batch &batch, size_t &next);
    // The images switches replaced, by texture and bytes, for a later switch to the same bytes: a game that writes
    // each sprite into one texture before it draws it (SNK vs. Capcom: SVC Chaos) writes the same pixels there again
    // and again. The least recently switched to go once they pass the budget.
    struct version_key {
        NVxx::texture_key key;
        NVxx::texture_content content;
        bool operator==(const version_key &) const = default;
    };
    struct version_key_hash {
        size_t operator()(const version_key &v) const {
            return NVxx::texture_key_hash{}(v.key) ^ static_cast<size_t>(v.content.low);
        }
    };
    struct kept_version {
        gpu_texture texture;
        u64 used{};
    };
    std::unordered_map<version_key, kept_version, version_key_hash> kept_versions;
    // The content a switch gave a texture, while it holds it.
    std::unordered_map<NVxx::texture_key, NVxx::texture_content, NVxx::texture_key_hash> switched_content;
    size_t kept_version_bytes{};
    u64 version_serial{};
    // Kept versions are capped by count as well as bytes: each is an image of its own, and a driver allows a
    // process a few thousand device memory allocations (4096 on AMD's Windows driver).
    static constexpr size_t version_budget = static_cast<size_t>(64) << 20, version_count_budget = 1024;
    void keep_version(const version_key &version, gpu_texture &&texture);
    void stage_textures(const NVxx::render_batch &batch);
    gpu_texture make_texture(u32 width, u32 height, u32 layers,
                             const std::vector<u8> &rgba, u32 levels = 1, u32 depth = 0,
                             VkFormat format = VK_FORMAT_R8G8B8A8_UNORM);
    gpu_texture make_texture_image(u32 width, u32 height, u32 layers, u32 levels, u32 depth,
                                   VkFormat format = VK_FORMAT_R8G8B8A8_UNORM);
    // Images of textures the GPU is done with, for the next of the same size and format: AMD's driver gives each its own
    // memory, an allocation from the OS.
    std::vector<gpu_texture> spare_images;
    size_t spare_image_bytes{};
    static size_t texture_image_bytes(const gpu_texture &texture);
    void destroy_spare_images();
    gpu_texture make_block_texture(const NVxx::texture_layout &layout, const u8 *bytes);
    void upload_texture(gpu_texture &texture, const u8 *bytes, size_t size, const std::vector<VkBufferImageCopy> &copies);
    static std::vector<VkBufferImageCopy> texture_copies(u32 width, u32 height, u32 layers, u32 levels, u32 depth,
                                                         VkDeviceSize offset, u32 texel = 4);
    VkImageView texture_view(const gpu_texture &texture, bool signed_channels);
    // Y16 (32h, 35h) as R16 images of its words, where the device has them (make_texture_decode).
    bool y16_words{};
    u32 texel_words(u32 color) const { return y16_words ? NVxx::texture_words(color) : 0; }
    // S3TC decoded to R8G8B8A8 where the device samples BC images too (test_env NVXX_DECODE_BLOCKS).
    bool decode_blocks{};
    // The sampler a texture stage's WRAP, FILTER and CONTROL0 LOD clamps describe.
    VkSampler get_sampler(const NVxx::graphics::tex_stage_t &stage) { return get_sampler_biased(stage, stage.filter & 0x1fff); }
    VkSampler get_sampler(const NVxx::graphics::tex_stage_t &stage, i32 scale_bias);
    VkSampler get_sampler_biased(const NVxx::graphics::tex_stage_t &stage, u32 bias_bits);
    // A border colour the device's samplers cannot give: all but transparent black, opaque black
    // and white.
    static bool custom_border(u32 color) { return color != 0 && color != 0xff000000u && color != 0xffffffffu; }
    void destroy_texture(gpu_texture &texture);
    std::unordered_map<NVxx::texture_key, gpu_texture, NVxx::texture_key_hash> textures{};
    std::unordered_map<u64, VkSampler> samplers{};
    gpu_texture white_texture{}, white_volume{};
    bool recording_render{};
    VkCommandBuffer upload_command{};
    std::vector<std::pair<VkBuffer, void *>> upload_staging;
    struct upload_ring {
        VkBuffer buffer{};
        void *allocation{};
        u8 *map{};
        size_t size{};
        size_t head{}, tail{}, used{}, pending{};
        bool take(size_t bytes, VkDeviceSize &offset);
    };
    static constexpr size_t staging_ring_bytes = static_cast<size_t>(32) << 20, decode_ring_bytes = static_cast<size_t>(64) << 20;
    upload_ring staging_ring, decode_ring;
    upload_ring &ring_of(i32 which) { return which ? decode_ring : staging_ring; }
    std::vector<NVxx::texture_key> ring_staged;
    bool make_ring(upload_ring &ring, size_t bytes, bool host);
    void destroy_ring(upload_ring &ring);
    u8 *ring_take(size_t bytes, VkDeviceSize &offset);
    void upload_from_ring(gpu_texture &texture, const upload_ring &ring, VkDeviceSize offset, size_t size,
                          std::vector<VkBufferImageCopy> copies);
    struct texture_push {
        u32 source, palette, palette_entries, pixels, width, height, pitch, color, swizzled, mask_x, mask_y, order;
    };
    VkShaderModule decode_shader{};
    VkDescriptorSetLayout decode_set_layout{};
    VkPipelineLayout decode_layout{};
    VkPipeline decode_pipeline{};
    VkDescriptorPool decode_pool{};
    VkDescriptorSet decode_set{};
    bool texture_gpu{true};
    i32 raw_fetch{1};
    bool raw_batch{};
public:
    size_t queued_behind{};
private:
    bool gpu_indices{true}, index_check{};
    bool debug_batch{};
    VkShaderModule index_shader{};
    VkPipelineLayout index_layout{};
    VkPipeline index_pipeline{};
    std::vector<u32> index_expected;
    u64 index_checked{}, index_mismatches{};
    void assemble_indices(VkCommandBuffer command, VkDescriptorSet vertex_set);
    VkShaderModule raw_shader{};
    VkPipeline raw_pipeline{};
    void decode_raw(VkCommandBuffer command, VkDescriptorSet vertex_set);
    void compare_indices();
    void make_texture_decode();
    bool decode_on_gpu(VkCommandBuffer command, const NVxx::texture_layout &layout, u32 palette_entries,
                       VkDeviceSize source, VkDeviceSize pixels);
    void check_texture_decode();
    // The z-pass pixel count: the samples that pass the depth and stencil tests in each draw.
    // CLEAR_REPORT_VALUE zeroes the count and GET_REPORT publishes it.
    struct report_step {
        enum class kind : u8 { samples, clear, publish } what{};
        u32 value{};
        u32 sixths_squared{scale_one * scale_one};
        u32 views{1};
    };
    void settle_reports(const std::vector<report_step> &steps, const u64 *samples);
    NVxx::report_ring *reports{};
    VkQueryPool occlusion_pool{};
    u32 occlusion_capacity{};
    std::vector<report_step> report_steps;
    u64 zpass_count{};
    struct compose_buffer {
        VkBuffer buffer{};
        void *allocation{}, *mapped{};
        VkDeviceSize bytes{};
        bool load{};
    };
    struct submission {
        u64 number{};
        VkFence fence{};
        VkCommandBuffer commands{}, uploads{}, before{};
        std::vector<std::pair<VkBuffer, void *>> staging;
        size_t ring_end[2]{}, ring_bytes[2]{};
        std::vector<VkDescriptorSet> overlay_sets;
        std::vector<compose_buffer> composed;
        bool timed{};
        std::vector<report_step> reports;
        std::function<void()> ready;
        VkQueryPool occlusion{};
        u32 busy_slot{~0u};
        bool busy_uploads{};
    };
    std::deque<submission> submissions;
    std::deque<std::pair<u64, std::function<void()>>> ready_work;
    std::vector<VkFence> spare_fences;
    u64 submitted_count{}, completed_count{};
    std::function<void()> render_ready;
    void submit(VkCommandBuffer commands, VkCommandBuffer uploads, std::function<void()> ready,
                VkCommandBuffer before = VK_NULL_HANDLE);
    void submit_transfer(VkCommandBuffer command, VkBuffer staging = VK_NULL_HANDLE, void *allocation = nullptr);
    void retire(submission &done);
    void finish_render();
    struct frame_set {
        host_buffer vertex_inputs, vertex_states, vertex_programs, vertex_constants, fixed_states, vertex_chunks,
            transformed, index_buffer, segment_buffer, vertex_raw, vertex_of, index_record_buffer,
        index_element_buffer, decode_chunk_buffer;
        VkDescriptorPool vertex_pool{};
        std::vector<VkDescriptorPool> descriptor_pools;
        size_t descriptor_pool_in_use{};
        std::unordered_map<texture_binding, VkDescriptorSet, texture_binding_hash> descriptor_sets;
        VkBuffer state_buffer{};
        void *state_allocation{}, *state_map{};
        size_t state_capacity{};
        VkQueryPool occlusion_pool{};
        u32 occlusion_capacity{};
    };
    size_t renders_in_flight{6};
    std::vector<frame_set> frame_sets;
    std::vector<u64> frame_last;
    size_t frame_index{};
    u32 vertex_binding_count{};
    void exchange_frame(frame_set &saved);
    void preallocate_frame();
    void begin_frame();
    void destroy_frame_resources();
    void wait_through(u64 through);
    std::deque<std::pair<u64, std::function<void()>>> deferred_destroys;
    // What a batch being recorded may use, until its submission.
    std::vector<std::function<void()>> recorded_destroys;
    u64 retired_through{};
    void defer_destroy(std::function<void()> destroy);
    void collect_retired();
    // A lost device draws nothing more: MoltenVK loses one whose command buffer faulted, or that
    // had work in flight while another process's faulted.
    bool failed{};
    void check(VkResult result, const char *what);
    VkQueryPool timing_pool{};
    bool timing_pending{};
    f64 timing_ms{};
    f64 timed_ms_total{};
    u64 timed_renders_total{};
    f64 tmp_transform_ms{}; u64 tmp_passes{}, tmp_draws{}, tmp_vertices{};
    u64 timing_renders{};
    static constexpr u32 busy_slots = 32;
    bool busy_timing{}, busy_unavailable{}, busy_uploads{};
    VkQueryPool busy_pool{};
    VkCommandBuffer busy_command{};
    u32 busy_slot{~0u}, busy_next{};
    u64 busy_valid{}, busy_end{};
    bool arm_busy_timing();
    void stamp_uploads(VkCommandBuffer uploads);
    void count_busy(u64 start, u64 end);

    void select_display(NVxx::render_batch &batch, VkCommandBuffer command);
    static bool composes_display(const gpu_surface &target);
    gpu_surface *display_candidate{};
    gpu_surface *display_surface{};
    gpu_surface scanout{};
    std::vector<u8> display_memory;
    NVxx::scanout_geometry display_geometry{};
    u64 display_version{}, scanout_version{};
    gpu_surface *scan_out_memory();
    VkImageView display_view{};
    u32 display_width{640}, display_height{480};

    struct display_slot {
        VkImage image{};
        VkImageView view{};
        void *allocation{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u32 width{}, height{}, sixths{scale_one};
        u32 frame_width{}, frame_height{};
        VkImage small{};
        void *small_allocation{};
        VkImageLayout small_layout{VK_IMAGE_LAYOUT_UNDEFINED};
        u64 generation{};
        void *texture{};
        i32 memory_fd{-1};
        VkDeviceMemory shared_memory{};
        u64 shared_size{};
        u32 shared_type{};
        host_buffer pixels, memory, overlay;
        VkDescriptorSet set{};
        host_buffer right_pixels;
        VkDescriptorSet right_set{};
        bool right_shown{};
        std::array<VkDescriptorSet, NVxx::display_frame::max_layers> layer_sets{}, right_layer_sets{};
    };
    std::array<display_slot, display_slots> displays{};
    u64 display_generation{};
    VkShaderModule display_vertex{}, display_fragment{};
    VkDescriptorSetLayout display_layout{};
    VkDescriptorPool display_pool{};
    VkPipelineLayout display_pipeline_layout{};
    VkPipeline display_pipeline{};
    VkSampler display_sampler{};
    VkImage display_blank{};
    VkImageView display_blank_view{};
    void *display_blank_allocation{};
    bool make_display_pipeline();
    bool make_display_image(display_slot &slot, u32 width, u32 height, u32 sixths, bool share);
    bool make_shared_display_image(display_slot &slot, const VkImageCreateInfo &create);
    void release_display_image(display_slot &slot);
    void destroy_display(display_slot &slot);

    struct readback {
        NVxx::graphics::surface_t state{};
        u32 width{}, height{}, bytes{};
        bool dithered{};
        VkBuffer buffer{};
        void *allocation{}, *mapped{};
        VkDeviceSize capacity{};
    };
    struct readback_set {
        std::vector<readback> targets;
        std::shared_ptr<std::vector<NVxx::stored_target>> stores;
        bool full_precision{};
    };
    std::vector<readback> spare_readbacks;
    std::shared_ptr<readback_set> recording_readbacks;
    bool take_readback(readback &buffer, VkDeviceSize bytes);
    void convert_readbacks(readback_set &set);
    void record_readbacks(NVxx::render_batch &batch, VkCommandBuffer command);
    void apply_overlays(NVxx::render_batch &batch);
    static void rgba_row_from_surface(u32 format, u32 bytes, const u8 *row, u32 width, u32 *out);
    VkShaderModule overlay_shader{};
    VkDescriptorSetLayout overlay_set_layout{};
    VkPipelineLayout overlay_layout{};
    VkPipeline overlay_pipeline{};
    VkDescriptorPool overlay_pool{};
    bool overlay_gpu{true}, overlay_check{};
    u64 overlay_checked{}, overlay_mismatches{};
    struct overlay_push {
        u32 mode, memory, memory_bytes;
        i32 base;
        u32 pixels, width, height, pitch, format, flags, mask_x, mask_y, first, count, rows, order, depth, levels, faces,
            face_bytes;
    };
    // How a texture's image is made from its composed memory, as get_texture makes it from the bytes: none when it
    // samples white whatever the memory holds, an I8 texture's palette looked up on the CPU, R8G8B8A8 texels, Y16's
    // words, or S3TC's blocks as they are.
    enum class composed_image : u8 { none, cpu, texels, words, blocks };
    composed_image composed_image_of(const NVxx::texture_layout &layout, size_t bytes, bool signed_read) const;
    struct composed_target {
        size_t target{};
        u32 memory_word{}, memory_bytes{};
        VkDescriptorSet set{};
        std::vector<u8> checked;
    };
    struct composed_load {
        size_t target{};
        compose_buffer made;
    };
    struct composed_texture {
        size_t texture{};
        u32 memory_word{}, output_word{};
        composed_image image{};
    };
    struct overlay_compose {
        compose_buffer made;
        VkDescriptorSet set{};
        std::vector<composed_target> targets;
        std::vector<composed_load> loads;
        std::vector<composed_texture> texture_words;
        std::vector<std::pair<NVxx::texture_key, gpu_texture>> textures;
        std::vector<NVxx::texture_key> unread;
    } composing;
    // A driver allocates and frees a buffer this large in the kernel, a millisecond and more.
    static constexpr VkDeviceSize spare_compose_bytes = static_cast<VkDeviceSize>(96) << 20;
    std::vector<compose_buffer> spare_composes;
    bool take_compose_buffer(VkDeviceSize bytes, bool load, compose_buffer &made);
    void keep_compose_buffer(const compose_buffer &made);
    gpu_surface *find_surface(const NVxx::graphics::surface_t &state);
    void find_unread_textures(const NVxx::render_batch &batch, std::vector<u8> &unread, std::vector<u8> &signed_reads);
    bool compose_overlays(NVxx::render_batch &batch, std::vector<u8> &target_on_gpu, std::vector<u8> &texture_on_gpu,
                          const std::vector<u8> &signed_reads);
    bool load_composed_target(size_t index, const NVxx::render_batch::target &target, gpu_surface &surface,
                              composed_target &composed, VkCommandBuffer &loads);
    void check_composed(NVxx::render_batch &batch, std::vector<std::vector<u8>> &cpu_targets,
                        const std::vector<std::vector<u8>> &cpu_textures);
    void check_composed_loads(NVxx::render_batch &batch);
    void check_unread_textures();
    void release_compose();
    void drop_composed_textures();
    void dispatch_overlay(VkCommandBuffer command, const overlay_push &push, u32 width, u32 height);
    void dispatch_overlay_words(VkCommandBuffer command, const overlay_push &push);
};
#endif
