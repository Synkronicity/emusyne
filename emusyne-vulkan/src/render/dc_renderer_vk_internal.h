#pragma once
#include "render/dc_renderer_vk.h"

#ifdef JSM_VULKAN
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <vector>
#include <algorithm>
#include <unordered_set>
#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

using DREAMCAST::HOLLY::POLY;
using DREAMCAST::HOLLY::MODVOL_GROUP;
using DREAMCAST::HOLLY::TCW;
using DREAMCAST::HOLLY::TSP_WORD;

namespace dc_vk {
struct snap_vtx { f32 x, y, z, w; f32 r, g, b, a; f32 uz, vz, iw; f32 ofr, ofg, ofb, foga; };
struct FSU {
#define DC_INT(name) i32 name;
#define DC_FLOAT(name) f32 name;
#include "shaders/dc_fragment_state.inc"
#undef DC_INT
#undef DC_FLOAT
};
static_assert(sizeof(FSU) == 60);


inline void img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                 VkImageLayout from, VkImageLayout to,
                 VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
                 VkAccessFlags src_access, VkAccessFlags dst_access, u32 base_level = 0, u32 levels = 1) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, base_level, levels, 0, 1};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

const VkPipelineStageFlags ALL_GFX = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;

}

using namespace dc_vk;
#endif
