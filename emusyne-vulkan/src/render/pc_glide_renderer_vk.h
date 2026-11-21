#pragma once

#ifdef JSM_VULKAN
#include <memory>
#include <unordered_map>
#include <vulkan/vulkan.h>

#include "helpers/int.h"
#include "system/pc/pc_glide.h"

struct vk_context;
struct VmaAllocator_T;
using VmaAllocator = VmaAllocator_T *;

struct pc_glide_renderer {
    bool setup(vk_context *context, u32 width = 640, u32 height = 480);
    void teardown();
    void render(const PC::glide_frame &frame);
    bool read_rgba(u32 *destination);
    bool read_color_rgba(u32 *destination);
    bool write_color_rgba(const u32 *source, f32 gamma);

    [[nodiscard]] bool ready() const { return initialized; }
    [[nodiscard]] VkImageView output_view() const {
        return display_gamma_active ? display_view : color_display_view;
    }

    [[nodiscard]] VkImageView depth_output_view() const { return depth_display_view; }
    [[nodiscard]] VkImageView inspect_texture(
        const std::shared_ptr<const PC::glide_texture> &texture);
    [[nodiscard]] u32 output_width() const { return width; }
    [[nodiscard]] u32 output_height() const { return height; }
    [[nodiscard]] size_t cached_texture_count() const { return textures.size(); }
    [[nodiscard]] size_t cached_sampler_count() const { return samplers.size(); }

    bool collect_gpu_timing{};
    u64 gpu_wait_ns{};
    u64 submissions{};

private:
    struct vertex {
        f32 x, y, depth, one;
        f32 r, g, b, a;
        f32 sow, tow, oow;
        f32 fog;
        f32 depth_oow;
    };
    struct texture_key {
        u64 content_hash{};
        u32 width{}, height{}, mip_levels{};
        bool operator==(const texture_key &) const = default;
    };
    struct texture_key_hash {
        size_t operator()(const texture_key &key) const {
            u64 hash = key.content_hash;
            hash ^= static_cast<u64>(key.width) << 1;
            hash ^= static_cast<u64>(key.height) << 22;
            hash ^= static_cast<u64>(key.mip_levels) << 43;
            return static_cast<size_t>(hash ^ (hash >> 32));
        }
    };
    struct gpu_texture {
        VkImage image{};
        VkImageView view{};
        std::unordered_map<u64, VkDescriptorSet> descriptors{};
        void *allocation{};
        u64 last_used_sequence{};
        u32 width{}, height{}, mip_levels{};
    };

    VkCommandBuffer begin_command();
    void submit_and_wait(VkCommandBuffer command);
    VkShaderModule load_shader(const u32 *code, size_t bytes);
    VkImageView make_view(VkImage image, VkFormat format, VkImageAspectFlags aspect,
                          bool opaque_alpha = false, u32 mip_levels = 1);
    bool allocate_targets();
    bool setup_display();
    void teardown_display();
    void record_display_gamma(VkCommandBuffer command, f32 gamma);
    void ensure_vertex_buffer(u32 bytes);
    gpu_texture *get_texture(const std::shared_ptr<const PC::glide_texture> &texture);
    VkSampler get_sampler(const PC::glide_texture &texture,
                          const PC::glide_render_state &state);
    VkDescriptorSet get_descriptor(gpu_texture &texture,
                                   const PC::glide_texture &sampling,
                                   const PC::glide_render_state &state);
    void destroy_texture(gpu_texture &texture);
    VkPipeline get_pipeline(const PC::glide_render_state &state);
    bool read_image_rgba(
        VkImage image, VkImageLayout &layout, u32 *destination);

    vk_context *ctx{};
    VmaAllocator allocator{};
    VkCommandPool command_pool{};
    VkImage color_image{}, display_image{}, depth_image{};
    VkImageView color_view{}, display_view{}, depth_view{}, depth_display_view{};
    VkImageView color_display_view{}, display_target_view{};
    void *color_allocation{}, *display_allocation{}, *depth_allocation{};
    VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageLayout display_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageLayout depth_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkShaderModule vertex_shader{}, fragment_shader{};
    VkDescriptorSetLayout texture_layout{};
    VkDescriptorPool descriptor_pool{};
    VkPipelineLayout pipeline_layout{};
    VkPipeline pipeline{};
    std::unordered_map<u64, VkPipeline> pipelines{};
    VkBuffer vertex_buffer{};
    void *vertex_allocation{}, *vertex_map{};
    u32 vertex_capacity{};
    VkPipeline display_pipeline{};
    VkPipelineLayout display_pipeline_layout{};
    VkDescriptorSetLayout display_descriptor_layout{};
    VkDescriptorPool display_descriptor_pool{};
    VkDescriptorSet display_descriptor{};
    VkBuffer gamma_ramp_buffer{};
    void *gamma_ramp_allocation{};
    f32 last_gamma{};
    bool display_gamma_active{};
    std::shared_ptr<PC::glide_texture> white_texture{};
    std::unordered_map<texture_key, gpu_texture, texture_key_hash> textures{};
    std::unordered_map<u64, VkSampler> samplers{};
    u64 rendering_sequence{};
    u32 width{640}, height{480};
    bool initialized{};
};
#endif
