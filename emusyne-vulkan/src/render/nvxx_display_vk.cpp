#include "render/nvxx_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
#include "helpers/test_env.h"
#include "render/vk_context.h"
#include "render/vk_external_memory.h"
#include "vma/vk_mem_alloc.h"
#ifdef __APPLE__
#include <vulkan/vulkan_metal.h>
#endif

// The retail boot animation clears PCRTC.START after programming scanout.

bool NVxx_renderer::composes_display(const gpu_surface &target) {
    return target.width == 640 && target.height == 480 && target.pitch >= 640 * 4;
}

bool NVxx_renderer::shown_lately(u32 color_offset) const {
    for (const shown_colour &shown : shown_colours)
        if (shown.offset == color_offset) return shown_clock - shown.frame <= shown_frames;
    return false;
}

void NVxx_renderer::note_shown(u32 color_offset) {
    shown_colour *entry = &shown_colours[0];
    for (shown_colour &shown : shown_colours) {
        if (shown.offset == color_offset) {
            entry = &shown;
            break;
        }
        if (shown.frame < entry->frame) entry = &shown;
    }
    *entry = {color_offset, shown_clock};
}

NVxx_renderer::gpu_surface *NVxx_renderer::scan_out_memory() {
    const NVxx::scanout_geometry &s = display_geometry;
    const u32 bytes = s.bpp / 8;
    if ((s.bpp != 16 && s.bpp != 32) || !s.width || !s.height || s.pitch < s.width * bytes) return nullptr;
    const u64 length = static_cast<u64>(s.pitch) * (s.height - 1) + static_cast<u64>(s.width) * bytes;
    if (display_memory.size() < length) return nullptr;
    // The surface format that stores the scanout's pixels: X8R8G8B8, R5G6B5 or X1R5G5B5.
    const u32 format = s.bpp == 32 ? 5 : s.rgb565 ? 3 : 1;
    if (scanout.color && scanout_version == display_version) return &scanout;
    if (!scanout.color || scanout.width != s.width || scanout.height != s.height) {
        if (display_surface == &scanout) { display_surface = nullptr; display_view = VK_NULL_HANDLE; }
        if (scanout.color) defer_destroy([this, old = scanout]() mutable { destroy_surface(old); });
        scanout = {};
        if (!make_color_image(scanout, s.width, s.height, 1)) return nullptr;
    }
    std::vector<u32> pixels(static_cast<size_t>(s.width) * s.height);
    for (u32 y = 0; y < s.height; ++y)
        for (u32 x = 0; x < s.width; ++x) {
            u32 value = 0;
            std::memcpy(&value, display_memory.data() + static_cast<u64>(y) * s.pitch + static_cast<u64>(x) * bytes, bytes);
            pixels[static_cast<size_t>(y) * s.width + x] = rgba_from_surface(format, value);
        }
    if (!write_image_rgba(scanout.color, scanout.color_layout, s.width, s.height, pixels.data())) return nullptr;
    scanout.color_offset = s.start;
    scanout.pitch = s.pitch;
    scanout.format = format;
    scanout_version = display_version;
    return &scanout;
}

void NVxx_renderer::select_display(NVxx::render_batch &batch, VkCommandBuffer command_buffer) {
    auto &d = batch.display;
    if (d.memory_changed) {
        display_memory = std::move(d.memory);
        display_geometry = d.geometry;
        ++display_version;
    }
    const auto &g = d.geometry, &m = display_geometry;
    const bool memory_matches = g.start == m.start && g.pitch == m.pitch && g.width == m.width &&
                                g.height == m.height && g.bpp == m.bpp && g.rgb565 == m.rgb565;
    const u32 scanout_start = d.start;
    gpu_surface *next_display = scanout_start ? find_color_surface(scanout_start) : nullptr;
    if (!next_display && scanout_start && memory_matches) next_display = scan_out_memory();
    if (!next_display) next_display = display_candidate;
    if (!next_display && !display_surface)
        next_display = get_surface(d.surface);
    if (next_display) {
        display_surface = next_display;
        image_barrier(command_buffer, display_surface->color, VK_IMAGE_ASPECT_COLOR_BIT,
                      display_surface->color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        display_view = display_surface->color_view;
        display_width = display_surface->width;
        display_height = display_surface->height;
    }
}

bool NVxx_renderer::read_rgba(u32 *destination) {
    finish_render();
    return display_surface && read_surface_pixels(*display_surface, destination);
}

namespace {
const u32 nvxx_display_vertex_spv[] = {
#include "nvxx_display.vert.spv.inc"
};
const u32 nvxx_display_fragment_spv[] = {
#include "nvxx_display.frag.spv.inc"
};
struct display_parameters {
    u32 source, target_w, target_h, quantize, dither;
    u32 memory_format, memory_stride;
    u32 overlay_flags, out_x, out_y, out_w, out_h, key;
    u32 source_stride, source_bytes, source_offset;
    u32 sixths, target_sixths;
    u32 ramp_offset;
    u32 layer;
    i32 layer_x, layer_y;
};
}

bool NVxx_renderer::make_display_pipeline() {
    if (display_pipeline) return true;
    display_vertex = load_shader(nvxx_display_vertex_spv, sizeof nvxx_display_vertex_spv);
    display_fragment = load_shader(nvxx_display_fragment_spv, sizeof nvxx_display_fragment_spv);
    if (!display_vertex || !display_fragment) return false;
    const std::array<VkDescriptorSetLayoutBinding, 3> bindings{{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    }};
    VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = static_cast<u32>(bindings.size());
    layout.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(ctx->device, &layout, nullptr, &display_layout) != VK_SUCCESS) return false;
    const u32 sets = display_slots * eye_layers() * (1 + NVxx::display_frame::max_layers);
    const std::array<VkDescriptorPoolSize, 2> sizes{{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * sets},
    }};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = sets;
    pool.poolSizeCount = static_cast<u32>(sizes.size());
    pool.pPoolSizes = sizes.data();
    if (vkCreateDescriptorPool(ctx->device, &pool, nullptr, &display_pool) != VK_SUCCESS) return false;
    const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(display_parameters)};
    VkPipelineLayoutCreateInfo pipeline_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout_info.setLayoutCount = 1;
    pipeline_layout_info.pSetLayouts = &display_layout;
    pipeline_layout_info.pushConstantRangeCount = 1;
    pipeline_layout_info.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(ctx->device, &pipeline_layout_info, nullptr, &display_pipeline_layout) != VK_SUCCESS)
        return false;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(ctx->device, &sampler, nullptr, &display_sampler) != VK_SUCCESS) return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = display_vertex;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = display_fragment;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vertices{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamics;
    const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2;
    create.pStages = stages;
    create.pVertexInputState = &vertices;
    create.pInputAssemblyState = &assembly;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &multisample;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = display_pipeline_layout;
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &create, nullptr, &display_pipeline) != VK_SUCCESS) {
        display_pipeline = VK_NULL_HANDLE;
        return false;
    }
    VkImageCreateInfo blank{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    blank.imageType = VK_IMAGE_TYPE_2D;
    blank.format = VK_FORMAT_R8G8B8A8_UNORM;
    blank.extent = {1, 1, 1};
    blank.mipLevels = blank.arrayLayers = 1;
    blank.samples = VK_SAMPLE_COUNT_1_BIT;
    blank.tiling = VK_IMAGE_TILING_OPTIMAL;
    blank.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation made{};
    if (vmaCreateImage(allocator, &blank, &allocation, &display_blank, &made, nullptr) != VK_SUCCESS) return false;
    display_blank_allocation = made;
    display_blank_view = make_view(display_blank, blank.format, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageLayout blank_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    const u32 black = 0xff000000u;
    return write_image_rgba(display_blank, blank_layout, 1, 1, &black);
}

void NVxx_renderer::release_display_image(display_slot &slot) {
    if (slot.view) vkDestroyImageView(ctx->device, slot.view, nullptr);
    vk_external_memory::close(slot.memory_fd);
    if (slot.shared_memory) {
        if (slot.image) vkDestroyImage(ctx->device, slot.image, nullptr);
        vkFreeMemory(ctx->device, slot.shared_memory, nullptr);
    } else if (slot.image) vmaDestroyImage(allocator, slot.image, static_cast<VmaAllocation>(slot.allocation));
    if (slot.small) vmaDestroyImage(allocator, slot.small, static_cast<VmaAllocation>(slot.small_allocation));
    slot.memory_fd = -1;
    slot.shared_memory = VK_NULL_HANDLE;
}

bool NVxx_renderer::make_shared_display_image(display_slot &slot, const VkImageCreateInfo &create) {
    if (!ctx->external_memory_fd) return false;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = vk_external_memory::handle_type();
    VkImageCreateInfo image = create;
    image.pNext = &external;
    VkImage made{};
    if (vkCreateImage(ctx->device, &image, nullptr, &made) != VK_SUCCESS) return false;
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(ctx->device, made, &needs);
    VkPhysicalDeviceMemoryProperties types{};
    vkGetPhysicalDeviceMemoryProperties(ctx->phys, &types);
    u32 type = types.memoryTypeCount;
    for (u32 n = 0; n < types.memoryTypeCount && type == types.memoryTypeCount; ++n)
        if (((needs.memoryTypeBits >> n) & 1) && (types.memoryTypes[n].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = n;
    VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exported.handleTypes = vk_external_memory::handle_type();
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &exported;
    dedicated.image = made;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &dedicated;
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = type;
    VkDeviceMemory memory{};
    i32 fd = -1;
    if (type == types.memoryTypeCount || vkAllocateMemory(ctx->device, &allocate, nullptr, &memory) != VK_SUCCESS) {
        vkDestroyImage(ctx->device, made, nullptr);
        return false;
    }
    if (vkBindImageMemory(ctx->device, made, memory, 0) != VK_SUCCESS || !vk_external_memory::get(ctx->device, memory, fd)) {
        vkDestroyImage(ctx->device, made, nullptr);
        vkFreeMemory(ctx->device, memory, nullptr);
        return false;
    }
    slot.image = made;
    slot.shared_memory = memory;
    slot.memory_fd = fd;
    slot.shared_size = needs.size;
    slot.shared_type = type;
    return true;
}

bool NVxx_renderer::make_display_image(display_slot &slot, u32 width, u32 height, u32 sixths, bool share) {
    release_display_image(slot);
    slot.image = slot.small = VK_NULL_HANDLE;
    slot.view = VK_NULL_HANDLE;
    slot.texture = nullptr;
    slot.layout = slot.small_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_B8G8R8A8_UNORM;
    image.extent = {scaled(width, sixths), scaled(height, sixths), 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#ifdef __APPLE__
    VkExportMetalObjectCreateInfoEXT export_texture{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT};
    export_texture.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    share = share && ctx->metal_objects;
    if (share) image.pNext = &export_texture;
#else
    share = share && make_shared_display_image(slot, image);
#endif
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    VmaAllocation made{};
    if (!slot.image) {
        if (vmaCreateImage(allocator, &image, &allocation, &slot.image, &made, nullptr) != VK_SUCCESS) {
            slot.image = VK_NULL_HANDLE;
            return false;
        }
    }
    slot.allocation = made;
    slot.view = make_view(slot.image, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
    slot.width = scaled(width, sixths);
    slot.height = scaled(height, sixths);
    slot.frame_width = width;
    slot.frame_height = height;
    slot.sixths = sixths;
    slot.generation = ++display_generation;
    if (sixths != scale_one) {
        VkImageCreateInfo small = image;
        small.pNext = nullptr;
        small.extent = {width, height, 1};
        small.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo small_allocation{};
        small_allocation.usage = VMA_MEMORY_USAGE_AUTO;
        VmaAllocation small_made{};
        if (vmaCreateImage(allocator, &small, &small_allocation, &slot.small, &small_made, nullptr) != VK_SUCCESS) {
            slot.small = VK_NULL_HANDLE;
            return false;
        }
        slot.small_allocation = small_made;
    }
#ifdef __APPLE__
    if (share) {
        const auto export_objects = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
            vkGetDeviceProcAddr(ctx->device, "vkExportMetalObjectsEXT"));
        VkExportMetalTextureInfoEXT texture{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
        texture.image = slot.image;
        texture.plane = VK_IMAGE_ASPECT_PLANE_0_BIT;
        VkExportMetalObjectsInfoEXT objects{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT};
        objects.pNext = &texture;
        if (export_objects) export_objects(ctx->device, &objects);
        slot.texture = texture.mtlTexture;
        if (!slot.texture) std::fprintf(stderr, "[nvxx] the display image could not be shared\n");
    }
#endif
    return true;
}

void NVxx_renderer::destroy_display(display_slot &slot) {
    release_display_image(slot);
    destroy_buffer(slot.pixels);
    destroy_buffer(slot.memory);
    destroy_buffer(slot.overlay);
    destroy_buffer(slot.right_pixels);
    slot = {};
}

NVxx_renderer::display_image NVxx_renderer::display_info(u32 slot) const {
    if (slot >= display_slots) return {};
    const display_slot &d = displays[slot];
    return {d.width, d.height, d.frame_width, d.frame_height, d.sixths, d.generation, d.texture, d.memory_fd, d.shared_size,
            d.shared_type, ctx->device_uuid, static_cast<const u32 *>(d.pixels.map),
            d.right_shown ? static_cast<const u32 *>(d.right_pixels.map) : nullptr};
}

bool NVxx_renderer::read_display(u32 slot, display_read &read, std::function<void()> copied) {
    if (!initialized || slot >= display_slots || !displays[slot].image) return false;
    static const bool fails = test_env("EMUSYNE_TEST_NO_DISPLAY_READ") != nullptr; // test builds: as out of memory
    if (fails) return false;
    display_slot &d = displays[slot];
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = static_cast<VkDeviceSize>(d.width) * d.height * 4;
    create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocate{};
    allocate.usage = VMA_MEMORY_USAGE_AUTO;
    allocate.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &create, &allocate, &buffer, &allocation, &info) != VK_SUCCESS) return false;
    read = {static_cast<const u32 *>(info.pMappedData), d.width, d.height, buffer, allocation};
    VkCommandBuffer command = begin_command();
    // A shared slot was released to the window's device as a copy's source (compose_display): taken back as that, and
    // released again alike, as the window's own copy does.
    const bool shared = d.memory_fd >= 0;
    const VkImageLayout shown = shared ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : d.layout;
    VkImageMemoryBarrier image{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    image.oldLayout = shown;
    image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    image.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    image.srcQueueFamilyIndex = shared ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
    image.dstQueueFamilyIndex = shared ? ctx->queue_family : VK_QUEUE_FAMILY_IGNORED;
    image.image = d.image;
    image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &image);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {d.width, d.height, 1};
    vkCmdCopyImageToBuffer(command, d.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    std::swap(image.oldLayout, image.newLayout);
    std::swap(image.srcQueueFamilyIndex, image.dstQueueFamilyIndex);
    image.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    image.dstAccessMask = shared ? 0 : VK_ACCESS_SHADER_READ_BIT;
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = buffer;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host, 1, &image);
    submit(command, VK_NULL_HANDLE, [this, allocation, copied = std::move(copied)] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        copied();
    });
    return true;
}

void NVxx_renderer::drop_display_read(display_read &read) {
    if (read.buffer) vmaDestroyBuffer(allocator, static_cast<VkBuffer>(read.buffer), static_cast<VmaAllocation>(read.allocation));
    read = {};
}

bool NVxx_renderer::compose_display(const NVxx::display_frame &frame, u32 slot, bool share,
                                    std::function<void()> ready) {
    if (!initialized || slot >= display_slots || !make_display_pipeline()) return false;
    if (frame.sequence != usage_sequence) {
        usage_sequence = frame.sequence;
        end_usage_frame();
    }
    display_slot &d = displays[slot];
    const u32 width = std::clamp<u32>(frame.geometry.width, 1, 4096);
    const u32 height = std::clamp<u32>(frame.geometry.height, 1, 4096);
    const u32 sixths = std::max<u32>(scale_one, std::min(render_sixths, static_cast<u32>(static_cast<u64>(ctx->props.limits.maxImageDimension2D) *
                                                                             scale_one / std::max(width, height))));
    if ((!d.image || d.width != scaled(width, sixths) || d.height != scaled(height, sixths) || d.sixths != sixths ||
         (share && ctx->metal_objects && !d.texture) || (share && ctx->external_memory_fd && d.memory_fd < 0)) &&
        !make_display_image(d, width, height, sixths, share))
        return false;
    display_parameters parameters{};
    gpu_surface *target = nullptr;
    if (frame.from_target) {
        const auto &state = frame.target;
        const surface_key key{state.color_offset, state.zeta_offset, 0, 0, state.pitch, state.zeta_pitch,
                              NVxx::target_format(state.format), 0};
        if (auto found = surfaces.find(key); found != surfaces.end()) target = &found->second;
        parameters.source = target ? 1 : 0;
        parameters.target_w = target ? target->width : 0;
        parameters.target_h = target ? target->height : 0;
        parameters.target_sixths = target ? target->sixths : scale_one;
        parameters.quantize = frame.quantize ? state.format & 0xf : 0;
        parameters.dither = frame.dithered;
    } else if (!frame.memory.empty()) {
        parameters.source = 2;
        parameters.memory_format = frame.geometry.bpp == 32 ? 32 : frame.geometry.rgb565 ? 16 : 15;
        parameters.memory_stride = frame.memory_stride;
    }
    parameters.sixths = sixths;
    struct layer_pass {
        gpu_surface *surface;
        const NVxx::display_frame::layer *layer;
    };
    std::array<layer_pass, NVxx::display_frame::max_layers> layers{};
    u32 layer_count = 0;
    for (const auto &layer : frame.layers) {
        if (layer_count == layers.size()) break;
        const auto &state = layer.target;
        const surface_key key{state.color_offset, state.zeta_offset, 0, 0, state.pitch, state.zeta_pitch,
                              NVxx::target_format(state.format), 0};
        if (auto found = surfaces.find(key); found != surfaces.end()) layers[layer_count++] = {&found->second, &layer};
    }
    const bool both_eyes = stereo && target && target->color_right_view;
    if (both_eyes) note_shown(target->color_offset);
    if (both_eyes)
        for (u32 i = 0; i < layer_count; ++i)
            if (layers[i].surface->color_right_view) note_shown(layers[i].surface->color_offset);
    if (stereo) ++shown_clock;
    if (both_eyes && !ensure_buffer(d.right_pixels, static_cast<size_t>(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true))
        return false;
    d.right_shown = both_eyes;
    const auto &overlay = frame.overlay;
    const size_t tables = overlay.shown ? overlay.columns.size() + overlay.rows.size() : 0;
    const size_t image_words = tables + (overlay.source.size() + 3) / 4 + 1;
    const size_t overlay_words = image_words + (frame.ramp_on ? 256 : 0);
    if (!ensure_buffer(d.pixels, static_cast<size_t>(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true) ||
        !ensure_buffer(d.memory, std::max<size_t>(frame.memory.size(), 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !ensure_buffer(d.overlay, overlay_words * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        return false;
    if (!frame.memory.empty()) std::memcpy(d.memory.map, frame.memory.data(), frame.memory.size());
    if (overlay.shown) {
        u32 *words = static_cast<u32 *>(d.overlay.map);
        std::memcpy(words, overlay.columns.data(), overlay.columns.size() * 4);
        std::memcpy(words + overlay.columns.size(), overlay.rows.data(), overlay.rows.size() * 4);
        std::memset(words + tables, 0, (image_words - tables) * 4);
        std::memcpy(words + tables, overlay.source.data(), overlay.source.size());
        parameters.overlay_flags = 1 | (((overlay.format >> 16) & 3) == 1 ? 2 : 0) |
                                   ((overlay.format >> 20) & 1 ? 4 : 0) | ((overlay.format >> 24) & 1 ? 8 : 0);
        parameters.out_x = overlay.out_x;
        parameters.out_y = overlay.out_y;
        parameters.out_w = overlay.out_w;
        parameters.out_h = overlay.out_h;
        parameters.key = overlay.color_key;
        parameters.source_stride = overlay.source_stride;
        parameters.source_bytes = overlay.source_bytes;
        parameters.source_offset = static_cast<u32>(tables);
    }
    if (frame.ramp_on) {
        u32 *ramp = static_cast<u32 *>(d.overlay.map) + image_words;
        for (u32 n = 0; n < 256; ++n)
            ramp[n] = static_cast<u32>(frame.ramp[n * 3]) | static_cast<u32>(frame.ramp[n * 3 + 1]) << 8 | static_cast<u32>(frame.ramp[n * 3 + 2]) << 16;
        parameters.overlay_flags |= 16;
        parameters.ramp_offset = static_cast<u32>(image_words);
    }
    for (host_buffer *buffer : {&d.memory, &d.overlay})
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(buffer->allocation), 0, VK_WHOLE_SIZE);
    const auto write_set = [&](VkDescriptorSet &set, VkImageView view) {
        if (!set) {
            VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocate.descriptorPool = display_pool;
            allocate.descriptorSetCount = 1;
            allocate.pSetLayouts = &display_layout;
            if (vkAllocateDescriptorSets(ctx->device, &allocate, &set) != VK_SUCCESS) return false;
        }
        const VkDescriptorImageInfo image{display_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorBufferInfo memory{d.memory.buffer, 0, VK_WHOLE_SIZE}, overlay_buffer{d.overlay.buffer, 0,
                                                                                            VK_WHOLE_SIZE};
        std::array<VkWriteDescriptorSet, 3> writes{};
        for (u32 i = 0; i < 3; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
        }
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &image;
        writes[1].descriptorType = writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &memory;
        writes[2].pBufferInfo = &overlay_buffer;
        vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
        return true;
    };
    if (!write_set(d.set, target ? target->color_view : display_blank_view)) return false;
    if (both_eyes && !write_set(d.right_set, target->color_right_view)) return false;
    for (u32 i = 0; i < layer_count; ++i) {
        const gpu_surface &surface = *layers[i].surface;
        if (!write_set(d.layer_sets[i], surface.color_view)) return false;
        if (both_eyes && !write_set(d.right_layer_sets[i],
                                    surface.color_right_view ? surface.color_right_view : surface.color_view))
            return false;
    }

    VkCommandBuffer command = begin_command();
    if (target)
        image_barrier(command, target->color, VK_IMAGE_ASPECT_COLOR_BIT, target->color_layout,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    for (u32 i = 0; i < layer_count; ++i)
        image_barrier(command, layers[i].surface->color, VK_IMAGE_ASPECT_COLOR_BIT, layers[i].surface->color_layout,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto compose = [&](VkDescriptorSet set, host_buffer &out, bool right) {
        image_barrier(command, d.image, VK_IMAGE_ASPECT_COLOR_BIT, d.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo colour{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colour.imageView = d.view;
        colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = {d.width, d.height};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colour;
        ctx->CmdBeginRendering(command, &rendering);
        const VkViewport viewport{0, 0, static_cast<f32>(d.width), static_cast<f32>(d.height), 0, 1};
        const VkRect2D scissor{{0, 0}, {d.width, d.height}};
        vkCmdSetViewport(command, 0, 1, &viewport);
        vkCmdSetScissor(command, 0, 1, &scissor);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, display_pipeline);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, display_pipeline_layout, 0, 1, &set, 0,
                                nullptr);
        vkCmdPushConstants(command, display_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof parameters,
                           &parameters);
        vkCmdDraw(command, 3, 1, 0, 0);
        for (u32 i = 0; i < layer_count; ++i) {
            const gpu_surface &surface = *layers[i].surface;
            const auto &layer = *layers[i].layer;
            const i64 x0 = std::max<i64>(0, static_cast<i64>(layer.x) * sixths / scale_one - 1);
            const i64 y0 = std::max<i64>(0, static_cast<i64>(layer.y) * sixths / scale_one - 1);
            const i64 x1 = std::min<i64>(d.width, (static_cast<i64>(layer.x) + surface.width) * sixths / scale_one + 2);
            const i64 y1 = std::min<i64>(d.height, (static_cast<i64>(layer.y) + surface.height) * sixths / scale_one + 2);
            if (x1 <= x0 || y1 <= y0) continue;
            display_parameters over = parameters;
            over.source = 1;
            over.target_w = surface.width;
            over.target_h = surface.height;
            over.target_sixths = surface.sixths;
            over.quantize = frame.quantize ? layer.target.format & 0xf : 0;
            over.dither = layer.dithered;
            over.layer = 1;
            over.layer_x = layer.x;
            over.layer_y = layer.y;
            const VkRect2D area{{static_cast<i32>(x0), static_cast<i32>(y0)}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
            vkCmdSetScissor(command, 0, 1, &area);
            const VkDescriptorSet layer_set = right ? d.right_layer_sets[i] : d.layer_sets[i];
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, display_pipeline_layout, 0, 1, &layer_set,
                                    0, nullptr);
            vkCmdPushConstants(command, display_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof over, &over);
            vkCmdDraw(command, 3, 1, 0, 0);
        }
        ctx->CmdEndRendering(command);
        image_barrier(command, d.image, VK_IMAGE_ASPECT_COLOR_BIT, d.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImage pixels_from = d.image;
        if (d.small) {
            image_barrier(command, d.small, VK_IMAGE_ASPECT_COLOR_BIT, d.small_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit blit{};
            blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {static_cast<i32>(d.width), static_cast<i32>(d.height), 1};
            blit.dstOffsets[1] = {static_cast<i32>(width), static_cast<i32>(height), 1};
            vkCmdBlitImage(command, d.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.small, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
            image_barrier(command, d.small, VK_IMAGE_ASPECT_COLOR_BIT, d.small_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            pixels_from = d.small;
        }
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(command, pixels_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &region);
        VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = out.buffer;
        host.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                             &host, 0, nullptr);
    };
    if (both_eyes) compose(d.right_set, d.right_pixels, true);
    compose(d.set, d.pixels, false);
    if (d.memory_fd >= 0) {
        VkImageMemoryBarrier release{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        release.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        release.oldLayout = release.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        release.srcQueueFamilyIndex = ctx->queue_family;
        release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        release.image = d.image;
        release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &release);
        d.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    } else {
        image_barrier(command, d.image, VK_IMAGE_ASPECT_COLOR_BIT, d.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    VmaAllocation pixels = static_cast<VmaAllocation>(d.pixels.allocation);
    VmaAllocation right = both_eyes ? static_cast<VmaAllocation>(d.right_pixels.allocation) : nullptr;
    submit(command, VK_NULL_HANDLE, [this, pixels, right, ready = std::move(ready)] {
        vmaInvalidateAllocation(allocator, pixels, 0, VK_WHOLE_SIZE);
        if (right) vmaInvalidateAllocation(allocator, right, 0, VK_WHOLE_SIZE);
        if (ready) ready();
    });
    return true;
}
#endif
