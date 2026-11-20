#pragma once

#include "helpers/int.h"
#include "build.h"
#ifdef JSM_VULKAN

#include <vulkan/vulkan.h>
#include "../vendor/myimgui/imgui.h"

struct vk_context;

struct my_texture {
    struct { VkImage image{}; } tex{};
    VkImageView view{};
    VkDescriptorSet ds{}, ds_linear{};
    void *alloc{};
    u32 height{}, width{};
    u32 is_good{};
    ImVec2 uv0{}, uv1{};
    ImVec2 sz_for_display{};
    ImVec2 zoom_sz_for_display(f32 zoom) { return {sz_for_display.x * zoom, sz_for_display.y * zoom}; }
    [[nodiscard]] ImTextureRef for_image(bool nearest = true);
    vk_context *ctx{};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};

    char store_label[500]{};

    ~my_texture();
    void setup(vk_context *ctx, const char *label, u32 width, u32 height);
    void upload_data(void *source_ptr, size_t sz, u32 source_width, u32 source_height);
    void upload_region(void *source_ptr, u32 stride_px, u32 region_w, u32 region_h);
};
#endif
