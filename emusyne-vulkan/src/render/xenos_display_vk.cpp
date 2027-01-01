#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "render/vk_context.h"
#include "render/vk_external_memory.h"
#include "system/xbox360/gpu/xenos_cp.h"
#include "system/xbox360/gpu/xenos_texture.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_recorder_calls_vk.h"
#ifdef __APPLE__
#include <vulkan/vulkan_metal.h>
#endif

// The Xbox 360's scan-out composed on the GPU, as the OG Xbox's display is (nvxx_display_vk.cpp):
// the front buffer read from the renderer's own copy of its memory where it holds one (a resolve's
// destination, encoded on the GPU: memories), else from RAM's bytes, drawn through the viewport,
// the scaler and the borders into a display slot the frontend shows (or imports), and, for a frontend that
// takes pixels, copied into a host-visible buffer. A batch of its own in the renderer's ring:
// nothing waits for it; it is published at its retirement.
namespace X = XBOX360::XENOS;

namespace {
const u32 xenos_display_vs_spv[] = {
#include "xenos_display.vert.spv.inc"
};
const u32 xenos_display_fs_spv[] = {
#include "xenos_display.frag.spv.inc"
};

struct display_push {
    u32 base, limit, pitch, x, y, view_x, view_y, avail_w, avail_h, pic_x, pic_y, pic_w, pic_h;
    float h_ratio, v_ratio;
    u32 format; // present_request::format
    u32 picture, picture_at;
};

void layout_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                    VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}
} // namespace

bool xenos_renderer::make_display_pipeline() {
    if (display_pipeline) return true;
    const auto module = [&](const u32 *words, size_t bytes, VkShaderModule &out) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = words;
        return vkCreateShaderModule(device, &mi, nullptr, &out) == VK_SUCCESS;
    };
    if (!display_modules[0] && !module(xenos_display_vs_spv, sizeof xenos_display_vs_spv, display_modules[0])) return false;
    if (!display_modules[1] && !module(xenos_display_fs_spv, sizeof xenos_display_fs_spv, display_modules[1])) return false;
    if (!display_set_layout) {
        // The surface's memory (0), the display's lookup table (1) and the surface's picture (2).
        const VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                                   {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                                   {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 3;
        li.pBindings = b;
        if (vkCreateDescriptorSetLayout(device, &li, nullptr, &display_set_layout) != VK_SUCCESS) return false;
    }
    if (!display_layout) {
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(display_push)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &display_set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(device, &pli, nullptr, &display_layout) != VK_SUCCESS) return false;
    }
    const VkRenderPass pass = colour_pass(VK_FORMAT_B8G8R8A8_UNORM, 0);
    if (!pass) return false;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, display_modules[0], "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, display_modules[1], "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pDepthStencilState = &depth_stencil;
    gi.pColorBlendState = &blend;
    gi.pDynamicState = &dynamic;
    gi.layout = display_layout;
    gi.renderPass = pass;
    return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &display_pipeline) == VK_SUCCESS;
}

void xenos_renderer::release_display_image(display_slot &d) {
    if (d.framebuffer) vkDestroyFramebuffer(device, d.framebuffer, nullptr);
    if (d.view) vkDestroyImageView(device, d.view, nullptr);
    if (d.shared_memory) {
        if (d.image) vkDestroyImage(device, d.image, nullptr);
        vkFreeMemory(device, d.shared_memory, nullptr);
    } else if (d.image) {
        vmaDestroyImage(vk->allocator, d.image, d.allocation);
    }
    if (d.pixels.handle) free_buffer(d.pixels);
    const u64 generation = d.generation;
    d = {};
    d.generation = generation;
}

bool xenos_renderer::make_display_image(display_slot &d, u32 width, u32 height, bool share) {
    release_display_image(d);
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_B8G8R8A8_UNORM;
    image.extent = {width, height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#ifdef __APPLE__
    VkExportMetalObjectCreateInfoEXT export_texture{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT};
    export_texture.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    share = share && vk->metal_objects;
    if (share) image.pNext = &export_texture;
#else
    if (share && vk->external_memory_fd) {
        // An image whose memory another device imports (as nvxx_display_vk.cpp's).
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.handleTypes = vk_external_memory::handle_type();
        VkImageCreateInfo shared = image;
        shared.pNext = &external;
        if (vkCreateImage(device, &shared, nullptr, &d.image) == VK_SUCCESS) {
            VkMemoryRequirements needs{};
            vkGetImageMemoryRequirements(device, d.image, &needs);
            VkPhysicalDeviceMemoryProperties types{};
            vkGetPhysicalDeviceMemoryProperties(vk->phys, &types);
            u32 type = types.memoryTypeCount;
            for (u32 n = 0; n < types.memoryTypeCount && type == types.memoryTypeCount; ++n)
                if (((needs.memoryTypeBits >> n) & 1) && (types.memoryTypes[n].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = n;
            VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
            exported.handleTypes = vk_external_memory::handle_type();
            VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
            dedicated.pNext = &exported;
            dedicated.image = d.image;
            VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocate.pNext = &dedicated;
            allocate.allocationSize = needs.size;
            allocate.memoryTypeIndex = type;
            i32 fd = -1;
            if (type < types.memoryTypeCount && vkAllocateMemory(device, &allocate, nullptr, &d.shared_memory) == VK_SUCCESS &&
                vkBindImageMemory(device, d.image, d.shared_memory, 0) == VK_SUCCESS && vk_external_memory::get(device, d.shared_memory, fd)) {
                d.memory_fd = fd;
                d.shared_size = needs.size;
                d.shared_type = type;
            } else {
                vkDestroyImage(device, d.image, nullptr);
                if (d.shared_memory) vkFreeMemory(device, d.shared_memory, nullptr);
                d.image = VK_NULL_HANDLE;
                d.shared_memory = VK_NULL_HANDLE;
            }
        }
    }
    share = share && d.image;
#endif
    if (!d.image) {
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if (vmaCreateImage(vk->allocator, &image, &aci, &d.image, &d.allocation, nullptr) != VK_SUCCESS) {
            d.image = VK_NULL_HANDLE;
            return false;
        }
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = d.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = image.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device, &vi, nullptr, &d.view) != VK_SUCCESS) return false;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = colour_pass(VK_FORMAT_B8G8R8A8_UNORM, 0);
    fi.attachmentCount = 1;
    fi.pAttachments = &d.view;
    fi.width = width;
    fi.height = height;
    fi.layers = 1;
    if (!fi.renderPass || vkCreateFramebuffer(device, &fi, nullptr, &d.framebuffer) != VK_SUCCESS) return false;
    if (!make_buffer(VkDeviceSize{width} * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.pixels)) return false;
#ifdef __APPLE__
    if (share) {
        const auto export_objects = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(vkGetDeviceProcAddr(device, "vkExportMetalObjectsEXT"));
        VkExportMetalTextureInfoEXT texture{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
        texture.image = d.image;
        texture.plane = VK_IMAGE_ASPECT_PLANE_0_BIT;
        VkExportMetalObjectsInfoEXT objects{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT};
        objects.pNext = &texture;
        if (export_objects) export_objects(device, &objects);
        d.texture = texture.mtlTexture;
        if (!d.texture) std::fprintf(stderr, "[xenos display] the display image could not be shared\n");
    }
#endif
    d.width = width;
    d.height = height;
    d.shared = share;
    d.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    d.generation = ++display_generation;
    return true;
}

void xenos_renderer::destroy_displays() {
    for (auto &d : displays) release_display_image(d);
    if (display_pipeline) vkDestroyPipeline(device, display_pipeline, nullptr);
    if (display_layout) vkDestroyPipelineLayout(device, display_layout, nullptr);
    if (display_set_layout) vkDestroyDescriptorSetLayout(device, display_set_layout, nullptr);
    for (auto &m : display_modules)
        if (m) vkDestroyShaderModule(device, m, nullptr), m = VK_NULL_HANDLE;
    display_pipeline = VK_NULL_HANDLE;
    display_layout = VK_NULL_HANDLE;
    display_set_layout = VK_NULL_HANDLE;
}

xenos_renderer::display_image xenos_renderer::display_info(u32 slot) const {
    if (slot >= display_slots) return {};
    const display_slot &d = displays[slot];
    return {d.width, d.height, d.generation, d.texture, d.memory_fd, d.shared_size, d.shared_type, vk->device_uuid,
            d.copied ? static_cast<const u32 *>(d.pixels.mapped) : nullptr};
}

bool xenos_renderer::read_display(u32 slot, std::vector<u32> &pixels) {
    if (slot >= display_slots || !displays[slot].image || displays[slot].layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) return false;
    const display_slot &d = displays[slot];
    submit_drain();
    VkCommandBuffer cb = vk->begin_oneshot();
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {d.width, d.height, 1};
    vkCmdCopyImageToBuffer(cb, d.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.pixels.handle, 1, &copy);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    end_oneshot(cb);
    vmaInvalidateAllocation(vk->allocator, d.pixels.allocation, 0, VK_WHOLE_SIZE);
    const u32 *from = static_cast<const u32 *>(d.pixels.mapped);
    pixels.assign(from, from + size_t{d.width} * d.height);
    return true;
}

bool xenos_renderer::present(const X::present_request &r, u32 slot_index, bool share, bool pixels, std::function<void()> ready, std::string &error) {
    if (slot_index >= display_slots || !r.out_width || !r.out_height) {
        error = "xenos display: no picture to compose";
        return false;
    }
    if (!make_display_pipeline()) {
        error = "xenos display: its pipeline could not be made";
        return false;
    }
    // Batches already done retired first (the last picture's publication among them): nothing else
    // retires them while the machine draws nothing.
    complete(false);
    display_slot &d = displays[slot_index];
    if (!d.image || d.width != r.out_width || d.height != r.out_height || d.shared != share) {
        if (!make_display_image(d, r.out_width, r.out_height, share)) {
            release_display_image(d);
            error = "xenos display: its image could not be made";
            return false;
        }
    }
    // The batch slot: free once the batch that used it last has retired.
    in_flight &slot = slots[next_slot];
    if (slot.used) retire(slot);
    batch_resources &made = slot.made;
    ++batch_number;
    vkResetDescriptorPool(device, slot.pool, 0);
    const VkCommandBuffer cb = begin_batch(slot);
    // The surface's bytes: the window's rows of whole 32x32 tiles.
    const u64 aligned = (r.pitch + 31u) & ~31u, rows = (u64{r.y} + r.height + 31u) & ~u64{31};
    const u64 need = aligned * rows * 4;
    VkBuffer source = VK_NULL_HANDLE;
    u64 offset = 0, limit = 0;
    VkImageView picture = VK_NULL_HANDLE;
    display_push push{};
    // Its picture as it is, where that is what its bytes would be made of: one conversion put off writes them, the whole
    // window's. XBOX360_DISPLAY_PICTURE=0 (a test's): from the bytes always.
    static const bool from_picture = !(test_env("XBOX360_DISPLAY_PICTURE") && test_env("XBOX360_DISPLAY_PICTURE")[0] == '0');
    const auto picture_of = [&](const gpu_memory &m) {
        const deferred_encode *only = nullptr;
        for (const deferred_encode &e : m.pending)
            if (writes_pages(e, r.address >> 12, (u64{r.address} + need + 0xfff) >> 12)) {
                if (only) return;
                only = &e;
            }
        if (!only || !cut_by_pages(*only) || only->dest != r.address || ((only->pitch + 31u) & ~31u) != aligned || r.format || only->rect_x > r.x ||
            only->rect_y > r.y || only->rect_x + only->rect_w < r.x + r.width || only->rect_y + only->rect_h < r.y + r.height)
            return;
        if (!only->as_is) return;
        picture = only->picture;
        push.picture = 1u | (only->swapped ? 2u : 0u) | (only->info & 3u) << 2;
        push.picture_at = only->picture_x | only->picture_y << 16;
    };
    for (auto &[base, m] : memories)
        // (Not a kept copy of what is RAM's again: Dragon's Dogma's first front buffer was the dashboard's, cleared since, and
        // shown for 24 refreshes with the dashboard's last picture in it, read as 2:10:10:10.)
        if (base <= r.address && u64{r.address} + need <= base + m.size && !(r.in_ram && m.kept)) {
            if (from_picture) picture_of(m);
            // The put-off encodes of its bytes first (the front buffer's resolve); the copy's others stay put off.
            if (!picture && !flush_encodes(cb, slot.pool, made, m, false, r.address, u64{r.address} + need)) {
                vkEndCommandBuffer(cb);
                error = "xenos display: a put-off encode of the front buffer could not be recorded";
                return false;
            }
            source = m.bytes.handle;
            offset = r.address - base;
            limit = m.size;
            break;
        }
    if (source) {
        ++presents_from_gpu;
        presents_from_picture += picture != VK_NULL_HANDLE;
        if (!picture) census_read(r.address, static_cast<u32>(std::min<u64>(u64{r.address} + need, 0xffffffffu)), census_reads_display);
    } else {
        // RAM's bytes (a picture the CPU wrote, or one whose resolve has reached RAM).
        buffer staged;
        if (!memory || !memory->ram || !make_buffer(std::max<u64>(need, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, staged)) {
            vkEndCommandBuffer(cb);
            error = "xenos display: no memory for the picture's source";
            return false;
        }
        const u64 at = r.address % memory->ram_size, have = std::min(need, memory->ram_size - at);
        std::memcpy(staged.mapped, memory->ram + at, have);
        if (have < need) std::memset(static_cast<u8 *>(staged.mapped) + have, 0, need - have);
        vmaFlushAllocation(vk->allocator, staged.allocation, 0, VK_WHOLE_SIZE);
        made.buffers.push_back(staged);
        source = staged.handle;
        limit = need;
    }
    // Every batch before this one done writing (a resolve's encode into the copy read here).
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = slot.pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &display_set_layout;
    VkDescriptorSet set{};
    if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) {
        vkEndCommandBuffer(cb);
        error = "xenos display: no descriptor set";
        return false;
    }
    // The display's lookup table, the batch's own copy.
    buffer lut;
    if (!make_buffer(sizeof r.lut, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, lut)) {
        vkEndCommandBuffer(cb);
        error = "xenos display: no memory for the lookup table";
        return false;
    }
    std::memcpy(lut.mapped, r.lut.data(), sizeof r.lut);
    vmaFlushAllocation(vk->allocator, lut.allocation, 0, VK_WHOLE_SIZE);
    made.buffers.push_back(lut);
    // Bound from its start (a storage buffer's offset must be aligned; the surface's word is pushed).
    const VkDescriptorBufferInfo bufinfo[2] = {{source, 0, VK_WHOLE_SIZE}, {lut.handle, 0, VK_WHOLE_SIZE}};
    const VkDescriptorImageInfo picture_info{vk->sampler_nearest, picture ? picture : dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[3]{};
    for (u32 k = 0; k < 2; ++k) {
        w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[k].dstSet = set;
        w[k].dstBinding = k;
        w[k].descriptorCount = 1;
        w[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[k].pBufferInfo = &bufinfo[k];
    }
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &picture_info, nullptr, nullptr};
    vkUpdateDescriptorSets(device, 3, w, 0, nullptr);
    layout_barrier(cb, d.image, d.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = colour_pass(VK_FORMAT_B8G8R8A8_UNORM, 0);
    rbi.framebuffer = d.framebuffer;
    rbi.renderArea = {{0, 0}, {d.width, d.height}};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(d.width), static_cast<float>(d.height), 0.0f, 1.0f};
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &rbi.renderArea);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, display_pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, display_layout, 0, 1, &set, 0, nullptr);
    push.base = static_cast<u32>(offset / 4);
    push.limit = static_cast<u32>(std::min<u64>(limit / 4, 0xffffffffu));
    push.pitch = r.pitch;
    push.x = r.x;
    push.y = r.y;
    push.view_x = r.view_x;
    push.view_y = r.view_y;
    push.avail_w = r.width > r.view_x ? r.width - r.view_x : 0;
    push.avail_h = r.height > r.view_y ? r.height - r.view_y : 0;
    push.pic_x = r.pic_x;
    push.pic_y = r.pic_y;
    push.pic_w = r.pic_w;
    push.pic_h = r.pic_h;
    push.h_ratio = r.h_ratio;
    push.v_ratio = r.v_ratio;
    push.format = r.format;
    vkCmdPushConstants(cb, display_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    // Its pixels for a frontend that takes each picture's (a window not importing the image); read_display's else.
    layout_barrier(cb, d.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);
    d.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    d.copied = pixels;
    if (pixels) {
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {d.width, d.height, 1};
        vkCmdCopyImageToBuffer(cb, d.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.pixels.handle, 1, &copy);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
    }
    vkEndCommandBuffer(cb);
    if (!submit(cb, slot.fence, error)) {
        for (auto &b : made.buffers) free_buffer(b);
        made.buffers.clear();
        return false;
    }
    slot.used = true;
    slot.handed = handed;
    slot.number = ++submissions;
    slot.on_retire.push_back([this, slot_index, ready = std::move(ready)] {
        vmaInvalidateAllocation(vk->allocator, displays[slot_index].pixels.allocation, 0, VK_WHOLE_SIZE);
        if (ready) ready();
    });
    next_slot = (next_slot + 1) % in_flight_most;
    ++presents;
    return true;
}
#endif
