#include "render/nvxx_renderer_vk.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "component/gpu/nvxx/texture/swizzle.h"
#include "component/gpu/nvxx/texture/format.h"
#include "helpers/work_pool.h"
#include "helpers/render_census.h"
#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

// Small textures' images come out of shared blocks. Without them a driver may give each image a device memory of its
// own (VMA does once a heap is full), and Vulkan promises a process only 4096 of those (maxMemoryAllocationCount).
VmaPool NVxx_renderer::texture_pool(const VkImageCreateInfo &image) {
    VmaAllocationCreateInfo want{};
    want.usage = VMA_MEMORY_USAGE_AUTO;
    u32 type = 0;
    if (vmaFindMemoryTypeIndexForImageInfo(allocator, &image, &want, &type) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (const auto it = texture_pools.find(type); it != texture_pools.end()) return it->second;
    VmaPoolCreateInfo info{};
    info.memoryTypeIndex = type;
    info.blockSize = pooled_texture_block;
    VmaPool pool{};
    if (vmaCreatePool(allocator, &info, &pool) != VK_SUCCESS) pool = VK_NULL_HANDLE;
    texture_pools[type] = pool;
    return pool;
}

NVxx_renderer::gpu_texture NVxx_renderer::make_texture_image(u32 width, u32 height, u32 layers, u32 levels, u32 depth,
                                                             VkFormat format) {
    for (auto it = spare_images.rbegin(); it != spare_images.rend(); ++it)
        if (it->width == width && it->height == height && it->layers == layers && it->levels == levels && it->depth == depth &&
            it->format == format) {
            gpu_texture texture = std::move(*it);
            spare_images.erase(std::next(it).base());
            spare_image_bytes -= texture_image_bytes(texture);
            return texture;
        }
    gpu_texture texture{};
    const bool volume = depth != 0;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    image.extent = {width, height, volume ? depth : 1};
    image.mipLevels = levels;
    image.arrayLayers = layers;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.format = format;
    const bool rgba = format == VK_FORMAT_R8G8B8A8_UNORM, words = format == VK_FORMAT_R16_UNORM || format == VK_FORMAT_R16G16_UNORM;
    if (rgba || words) image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VmaAllocation ia{};
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * std::max(layers, 1u) * (levels > 1 ? 2 : 1) *
                               (format == VK_FORMAT_R16_UNORM ? 2 : 4);
    const auto create = [&] {
        if (VmaPool pool = !volume && bytes <= pooled_texture_most ? texture_pool(image) : VK_NULL_HANDLE) {
            VmaAllocationCreateInfo in_pool = allocation;
            in_pool.pool = pool;
            if (vmaCreateImage(allocator, &image, &in_pool, &texture.image, &ia, nullptr) == VK_SUCCESS) return VK_SUCCESS;
        }
        return vmaCreateImage(allocator, &image, &allocation, &texture.image, &ia, nullptr);
    };
    VkResult made = create();
    if (made != VK_SUCCESS && !spare_images.empty()) { // the spares' memory back, then once more
        destroy_spare_images();
        made = create();
    }
    if (made != VK_SUCCESS) return {};
    texture.allocation = ia;
    texture.width = width;
    texture.height = height;
    texture.layers = layers;
    texture.levels = levels;
    texture.depth = depth;
    texture.format = format;
    texture.volume = volume;
    texture.own_image = rgba || words;
    texture.view = words ? texture_view(texture, false)
                         : make_view(texture.image, image.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                     volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY, layers, levels);
    return texture;
}

// A view of an image of the renderer's own, unsigned or signed. Of one of words, each channel is the word whose byte the
// texel shows there (nvxx.frag word_texel).
VkImageView NVxx_renderer::texture_view(const gpu_texture &texture, bool signed_channels) {
    const bool pairs = texture.format == VK_FORMAT_R16G16_UNORM;
    if (texture.format != VK_FORMAT_R16_UNORM && !pairs)
        return make_view(texture.image, signed_channels ? VK_FORMAT_R8G8B8A8_SNORM : texture.format, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_VIEW_TYPE_2D_ARRAY, texture.layers, texture.levels);
    VkImageViewCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    create.image = texture.image;
    create.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    create.format = pairs ? (signed_channels ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM)
                          : signed_channels ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM;
    if (pairs) create.components = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
    else create.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
    create.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, texture.levels, 0, texture.layers};
    VkImageView view{};
    vkCreateImageView(ctx->device, &create, nullptr, &view);
    return view;
}

std::vector<VkBufferImageCopy> NVxx_renderer::texture_copies(u32 width, u32 height, u32 layers, u32 levels, u32 depth,
                                                             VkDeviceSize offset, u32 texel) {
    const auto slices = [&](u32 level) { return depth ? std::max(depth >> level, 1u) : 1u; };
    std::vector<VkBufferImageCopy> copies;
    for (u32 layer = 0; layer < layers; ++layer)
        for (u32 level = 0; level < levels; ++level) {
            const u32 w = std::max(width >> level, 1u), h = std::max(height >> level, 1u), d = slices(level);
            VkBufferImageCopy copy{};
            copy.bufferOffset = offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
            copy.imageExtent = {w, h, d};
            copies.push_back(copy);
            offset += static_cast<VkDeviceSize>(w) * h * d * texel;
        }
    return copies;
}

NVxx_renderer::gpu_texture NVxx_renderer::make_texture(
    u32 width, u32 height, u32 layers, const std::vector<u8> &rgba, u32 levels, u32 depth, VkFormat format) {
    const u32 texel = format == VK_FORMAT_R16_UNORM ? 2 : 4;
    levels = std::max(levels, 1u);
    const bool volume = depth != 0;
    if (volume) layers = 1;
    const auto slices = [&](u32 level) { return volume ? std::max(depth >> level, 1u) : 1u; };
    size_t layer_texels = 0;
    for (u32 level = 0; level < levels; ++level)
        layer_texels += static_cast<size_t>(std::max(width >> level, 1u)) * std::max(height >> level, 1u) * slices(level);
    if (!width || !height || !layers || rgba.size() < layer_texels * layers * texel)
        return {};
    gpu_texture texture = make_texture_image(width, height, layers, levels, depth, format);
    if (!texture.image) return {};
    upload_texture(texture, rgba.data(), rgba.size(), texture_copies(width, height, layers, levels, depth, 0, texel));
    return texture;
}

// S3TC's blocks, the Xbox's DXT1, DXT2/3 and DXT4/5 being BC1, BC2 and BC3. Each face's levels
// lie one after the other, as memory holds them.
NVxx_renderer::gpu_texture NVxx_renderer::make_block_texture(const NVxx::texture_layout &layout, const u8 *bytes) {
    const VkFormat format = layout.color == 0x0c ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                            : layout.color == 0x0e                   ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    gpu_texture texture = make_texture_image(layout.width, layout.height, layout.faces, layout.levels, 0, format);
    if (!texture.image) return {};
    std::vector<VkBufferImageCopy> copies;
    for (u32 face = 0; face < layout.faces; ++face) {
        VkDeviceSize offset = layout.face_bytes * face;
        for (u32 level = 0; level < layout.levels; ++level) {
            VkBufferImageCopy copy{};
            copy.bufferOffset = offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
            copy.imageExtent = {std::max(layout.width >> level, 1u), std::max(layout.height >> level, 1u), 1};
            copies.push_back(copy);
            offset += layout.level_bytes(level);
        }
    }
    upload_texture(texture, bytes, layout.face_bytes * layout.faces, copies);
    return texture;
}

bool NVxx_renderer::make_ring(upload_ring &ring, size_t bytes, bool host) {
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo use{};
    use.usage = host ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) use.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VmaAllocation allocation{};
    if (vmaCreateBuffer(allocator, &buffer, &use, &ring.buffer, &allocation, &info) != VK_SUCCESS ||
        (host && !info.pMappedData)) {
        ring.buffer = VK_NULL_HANDLE;
        return false;
    }
    ring.allocation = allocation;
    ring.size = bytes;
    if (host) {
        ring.map = static_cast<u8 *>(info.pMappedData);
        std::memset(ring.map, 0, bytes);
        vmaFlushAllocation(allocator, allocation, 0, bytes);
    }
    return true;
}

void NVxx_renderer::destroy_ring(upload_ring &ring) {
    if (ring.buffer) vmaDestroyBuffer(allocator, ring.buffer, static_cast<VmaAllocation>(ring.allocation));
    ring = {};
}

bool NVxx_renderer::upload_ring::take(size_t bytes, VkDeviceSize &offset) {
    const size_t need = (bytes + 255) & ~static_cast<size_t>(255); // copies' offsets: a texel's size and the copy alignment
    if (!buffer || !need || need > size / 2 || used + need > size) return false;
    if (!used) head = tail = 0;
    size_t at;
    if (head >= tail) {
        if (head + need <= size) {
            at = head;
        } else if (need <= tail) {
            const size_t skipped = size - head;
            if (used + skipped + need > size) return false;
            used += skipped;
            pending += skipped;
            at = 0;
        } else {
            return false;
        }
    } else if (head + need <= tail) {
        at = head;
    } else {
        return false;
    }
    head = at + need;
    used += need;
    pending += need;
    offset = at;
    return true;
}

u8 *NVxx_renderer::ring_take(size_t bytes, VkDeviceSize &offset) {
    return staging_ring.map && staging_ring.take(bytes, offset) ? staging_ring.map + offset : nullptr;
}

void NVxx_renderer::upload_from_ring(gpu_texture &texture, const upload_ring &ring, VkDeviceSize offset, size_t size,
                                     std::vector<VkBufferImageCopy> copies) {
    if (ring.map) vmaFlushAllocation(allocator, static_cast<VmaAllocation>(ring.allocation), offset, size);
    for (auto &copy : copies) copy.bufferOffset += offset;
    if (!upload_command) {
        upload_command = begin_command();
        stamp_uploads(upload_command);
    }
    image_barrier(upload_command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT, texture.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(upload_command, ring.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<u32>(copies.size()), copies.data());
    image_barrier(upload_command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT, texture.layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void NVxx_renderer::upload_texture(gpu_texture &texture, const u8 *bytes, size_t size,
                                   const std::vector<VkBufferImageCopy> &copies) {
    VkDeviceSize at = 0;
    if (recording_render)
        if (u8 *to = ring_take(size, at)) {
            std::memcpy(to, bytes, size);
            upload_from_ring(texture, staging_ring, at, size, copies);
            return;
        }
    VkBuffer staging{};
    VmaAllocation staging_allocation{};
    VmaAllocationInfo staging_info{};
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = size;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo host{};
    host.usage = VMA_MEMORY_USAGE_AUTO;
    host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (vmaCreateBuffer(allocator, &buffer, &host, &staging,
                        &staging_allocation, &staging_info) != VK_SUCCESS) {
        destroy_texture(texture);
        return;
    }
    std::memcpy(staging_info.pMappedData, bytes, size);
    vmaFlushAllocation(allocator, staging_allocation, 0, size);
    if (recording_render && !upload_command) {
        upload_command = begin_command();
        stamp_uploads(upload_command);
    }
    VkCommandBuffer command = recording_render ? upload_command : begin_command();
    image_barrier(command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  texture.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(command, staging, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<u32>(copies.size()), copies.data());
    image_barrier(command, texture.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  texture.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (recording_render) {
        upload_staging.emplace_back(staging, staging_allocation);
        return;
    }
    submit_and_wait(command);
    vmaDestroyBuffer(allocator, staging, staging_allocation);
}

size_t NVxx_renderer::texture_image_bytes(const gpu_texture &texture) {
    // BC1 is 8 bytes and BC2/BC3 16 bytes a 4x4 block.
    const size_t texels = static_cast<size_t>(texture.width) * texture.height * std::max(texture.layers, 1u) *
                          std::max(texture.depth, 1u) * (texture.levels > 1 ? 2 : 1);
    switch (texture.format) {
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return texels / 2;
        case VK_FORMAT_BC2_UNORM_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK: return texels;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_UNORM: return texels * 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return texels * 16;
        case VK_FORMAT_R16_UNORM: return texels * 2;
        default: return texels * 4;
    }
}

void NVxx_renderer::destroy_spare_images() {
    for (auto &spare : spare_images) {
        spare.levels = 0;
        destroy_texture(spare);
    }
    spare_images.clear();
    spare_image_bytes = 0;
}

void NVxx_renderer::destroy_texture(gpu_texture &texture) {
    if (texture.signed_view) vkDestroyImageView(ctx->device, texture.signed_view, nullptr);
    if (texture.image && texture.view && texture.levels) {
        constexpr size_t most = static_cast<size_t>(96) << 20;
        gpu_texture spare{};
        spare.image = texture.image;
        spare.view = texture.view;
        spare.allocation = texture.allocation;
        spare.width = texture.width;
        spare.height = texture.height;
        spare.layers = texture.layers;
        spare.levels = texture.levels;
        spare.depth = texture.depth;
        spare.format = texture.format;
        spare.volume = texture.volume;
        spare.own_image = texture.own_image;
        spare_image_bytes += texture_image_bytes(spare);
        spare_images.push_back(std::move(spare));
        while (spare_image_bytes > most || spare_images.size() > 64) {
            gpu_texture &oldest = spare_images.front();
            spare_image_bytes -= texture_image_bytes(oldest);
            oldest.levels = 0;
            destroy_texture(oldest);
            spare_images.erase(spare_images.begin());
        }
        texture = {};
        return;
    }
    if (texture.view) vkDestroyImageView(ctx->device, texture.view, nullptr);
    if (texture.image)
        vmaDestroyImage(allocator, texture.image,
                        static_cast<VmaAllocation>(texture.allocation));
    texture = {};
}

namespace {
// words: 0 for A8R8G8B8 texels, else the 16-bit words of one (texel_words); texel: its bytes, 4 or the words'.
size_t decoded_bytes(const NVxx::texture_layout &layout, u32 texel = 4) {
    size_t layer_texels = 0;
    for (u32 level = 0; level < layout.levels; ++level)
        layer_texels += static_cast<size_t>(std::max(layout.width >> level, 1u)) * std::max(layout.height >> level, 1u);
    return layer_texels * layout.faces * texel;
}

bool decode_faces(const NVxx::texture_layout &layout, u32 palette_entries, const std::vector<u8> &source, u8 *pixels,
                  u32 words = 0) {
    const u32 texel = words ? words * 2 : 4;
    const u32 width = layout.width, height = layout.height, layers = layout.faces, levels = layout.levels;
    const bool indexed = layout.color == 0x0b;
    const size_t image_bytes = layout.face_bytes * layers;
    size_t written = 0;
    const u8 *const bytes = source.data();
    for (u32 face = 0; face < layers; ++face) {
        size_t read = layout.face_bytes * face;
        for (u32 level = 0; level < levels; ++level) {
            const u32 w = std::max(width >> level, 1u), h = std::max(height >> level, 1u);
            if (words ? !NVxx::decode_words(words, layout.linear, layout.pitch, bytes + read, w, h, pixels + written)
                           : !NVxx::decode_texels(layout.color, layout.linear, layout.pitch, bytes + read, w, h,
                                                  indexed ? bytes + image_bytes : nullptr, palette_entries, pixels + written))
                return false;
            read += layout.level_bytes(level);
            written += static_cast<size_t>(w) * h * texel;
        }
    }
    return true;
}
}

static const u32 nvxx_texture_spv[] = {
#include "nvxx_texture.comp.spv.inc"
};

static bool gpu_decodes(const NVxx::texture_layout &layout) {
    switch (layout.color) {
        case 0x06: case 0x07: case 0x3a: case 0x3b: case 0x3c: case 0x12: case 0x1e: case 0x3f: case 0x40: case 0x41:
        case 0x0b: case 0x00: case 0x01: case 0x13: case 0x19: case 0x1a: case 0x1b: case 0x1f: case 0x20:
        case 0x17: case 0x28: case 0x29: case 0x27: case 0x24: case 0x25:
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1c: case 0x1d:
            break;
        default:
            return false;
    }
    if (!layout.linear) return true;
    const u32 width = layout.color == 0x24 || layout.color == 0x25 ? (layout.width + 1) & ~1u : layout.width;
    return layout.pitch >= width * NVxx::texel_bytes(layout.color);
}

void NVxx_renderer::make_texture_decode() {
    // Y16 keeps its 16 bits where the device samples and filters 16-bit images, unsigned and signed; else it is
    // decoded to 8 bits a channel.
    const auto samples = [&](VkFormat format) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(ctx->phys, format, &properties);
        const VkFormatFeatureFlags wanted = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        return (properties.optimalTilingFeatures & wanted) == wanted;
    };
    y16_words = samples(VK_FORMAT_R16_UNORM) && samples(VK_FORMAT_R16_SNORM) && samples(VK_FORMAT_R16G16_UNORM) &&
                samples(VK_FORMAT_R16G16_SNORM) && test_env("NVXX_Y16_BYTES") == nullptr;
    if (const char *value = test_env("NVXX_TEXTURE_GPU"); value && std::atoi(value) == 0) texture_gpu = false;
    decode_blocks = test_env("NVXX_DECODE_BLOCKS") != nullptr;
    if (!staging_ring.buffer || !decode_ring.buffer) return;
    decode_shader = load_shader(nvxx_texture_spv, sizeof nvxx_texture_spv);
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    for (u32 i = 0; i < bindings.size(); ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = static_cast<u32>(bindings.size());
    set_info.pBindings = bindings.data();
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(texture_push)};
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &decode_set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &range;
    const VkDescriptorPoolSize sizes{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &sizes;
    if (!decode_shader || vkCreateDescriptorSetLayout(ctx->device, &set_info, nullptr, &decode_set_layout) != VK_SUCCESS ||
        vkCreatePipelineLayout(ctx->device, &layout_info, nullptr, &decode_layout) != VK_SUCCESS ||
        vkCreateDescriptorPool(ctx->device, &pool_info, nullptr, &decode_pool) != VK_SUCCESS)
        return;
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = decode_pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &decode_set_layout;
    if (vkAllocateDescriptorSets(ctx->device, &allocate, &decode_set) != VK_SUCCESS) return;
    const VkDescriptorBufferInfo buffers[2] = {{staging_ring.buffer, 0, VK_WHOLE_SIZE}, {decode_ring.buffer, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[2]{};
    for (u32 i = 0; i < 2; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = decode_set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &buffers[i];
    }
    vkUpdateDescriptorSets(ctx->device, 2, writes, 0, nullptr);
    VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compute.stage.module = decode_shader;
    compute.stage.pName = "main";
    compute.layout = decode_layout;
    if (vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &decode_pipeline) != VK_SUCCESS)
        decode_pipeline = VK_NULL_HANDLE;
    if (decode_pipeline && std::getenv("NVXX_TEXTURE_CHECK")) check_texture_decode();
}

bool NVxx_renderer::decode_on_gpu(VkCommandBuffer command, const NVxx::texture_layout &layout, u32 palette_entries,
                                  VkDeviceSize source, VkDeviceSize pixels) {
    texture_push push{};
    u8 byte_of[4]{};
    if (NVxx::texel_byte_order(layout.color, byte_of))
        push.order = static_cast<u32>(byte_of[0]) | static_cast<u32>(byte_of[1]) << 8 | static_cast<u32>(byte_of[2]) << 16 | static_cast<u32>(byte_of[3]) << 24;
    push.palette = static_cast<u32>(source + layout.face_bytes * layout.faces);
    push.palette_entries = palette_entries;
    push.pitch = layout.pitch;
    push.color = layout.color;
    push.swizzled = !layout.linear;
    size_t written = static_cast<size_t>(pixels / 4);
    for (u32 face = 0; face < layout.faces; ++face) {
        size_t read = layout.face_bytes * face;
        for (u32 level = 0; level < layout.levels; ++level) {
            const u32 w = std::max(layout.width >> level, 1u), h = std::max(layout.height >> level, 1u);
            const NVxx::swizzle_masks masks = NVxx::swizzle_for(w, h);
            push.source = static_cast<u32>(source + read);
            push.pixels = static_cast<u32>(written);
            push.width = w;
            push.height = h;
            push.mask_x = masks.x;
            push.mask_y = masks.y;
            vkCmdPushConstants(command, decode_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(command, (w + 63) / 64, h, 1);
            read += layout.level_bytes(level);
            written += static_cast<size_t>(w) * h;
        }
    }
    return true;
}

void NVxx_renderer::check_texture_decode() {
    struct test { NVxx::texture_layout layout; u32 palette_entries; VkDeviceSize source, pixels; size_t bytes; std::vector<u8> texels; };
    std::vector<test> tests;
    u32 seed = 0x2545f491u;
    const auto next = [&seed] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    const u32 colors[] = {0x06, 0x07, 0x3a, 0x3b, 0x3c, 0x12, 0x1e, 0x3f, 0x40, 0x41, 0x0b, 0x00, 0x01, 0x13, 0x19,
                          0x1a, 0x1b, 0x1f, 0x20, 0x17, 0x28, 0x29, 0x27, 0x24, 0x25, 0x02, 0x03, 0x04, 0x05, 0x10,
                          0x11, 0x1c, 0x1d};
    const u32 swizzled_sizes[][3] = {{0, 0, 1}, {1, 3, 4}, {3, 0, 4}, {4, 4, 5}, {6, 2, 7}, {7, 7, 3}}; // log2 u, v, levels
    const u32 linear_sizes[][2] = {{1, 1}, {3, 5}, {17, 9}, {64, 32}, {320, 7}};
    VkCommandBuffer command = begin_command();
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, decode_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, decode_layout, 0, 1, &decode_set, 0, nullptr);
    const auto add = [&](const NVxx::graphics::tex_stage_t &stage) {
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        if (!gpu_decodes(layout)) return;
        test t{layout, 256u >> ((stage.palette >> 2) & 3)};
        t.texels.resize(layout.face_bytes * layout.faces + (layout.color == 0x0b ? t.palette_entries * 4 : 0));
        for (auto &byte : t.texels) byte = static_cast<u8>(next() >> 24);
        t.bytes = decoded_bytes(layout);
        u8 *to = ring_take(t.texels.size(), t.source);
        if (!to || !decode_ring.take(t.bytes, t.pixels)) return;
        std::memcpy(to, t.texels.data(), t.texels.size());
        decode_on_gpu(command, layout, t.palette_entries, t.source, t.pixels);
        tests.push_back(std::move(t));
    };
    for (const u32 color : colors) {
        NVxx::graphics::tex_stage_t stage{};
        if (NVxx::linear_format(color)) {
            for (const auto &size : linear_sizes) {
                const u32 width = color == 0x24 || color == 0x25 ? (size[0] + 1) & ~1u : size[0];
                stage.format = color << 8 | 2u << 4 | 1u << 16;
                stage.image_rect = size[0] << 16 | size[1];
                stage.control1 = ((width * NVxx::texel_bytes(color) + 63) & ~63u) << 16;
                add(stage);
            }
            continue;
        }
        for (const auto &size : swizzled_sizes)
            for (u32 cube = 0; cube < 2; ++cube) {
                if (cube && size[0] != size[1]) continue;
                stage.format = color << 8 | cube << 2 | 1u << 3 | 2u << 4 | size[2] << 16 | size[0] << 20 | size[1] << 24;
                stage.palette = (next() & 1) ? 3u << 2 : 0; // 32 entries, or 256
                add(stage);
            }
    }
    size_t total = 0;
    for (const auto &t : tests) total += t.bytes;
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0,
                         nullptr, 0, nullptr);
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = std::max<size_t>(total, 4);
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo use{};
    use.usage = VMA_MEMORY_USAGE_AUTO;
    use.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer readback{};
    VmaAllocation readback_allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer, &use, &readback, &readback_allocation, &info) != VK_SUCCESS) {
        vkEndCommandBuffer(command);
        vkFreeCommandBuffers(ctx->device, command_pool, 1, &command);
        std::fprintf(stderr, "\n[texture-check] no readback buffer\n");
        return;
    }
    size_t at = 0;
    for (const auto &t : tests) {
        const VkBufferCopy copy{t.pixels, at, t.bytes};
        vkCmdCopyBuffer(command, decode_ring.buffer, readback, 1, &copy);
        at += t.bytes;
    }
    submit_and_wait(command);
    vmaInvalidateAllocation(allocator, readback_allocation, 0, VK_WHOLE_SIZE);
    const u8 *gpu = static_cast<const u8 *>(info.pMappedData);
    u32 failed = 0;
    std::vector<u8> cpu;
    at = 0;
    for (const auto &t : tests) {
        cpu.assign(t.bytes, 0);
        const bool decoded = decode_faces(t.layout, t.palette_entries, t.texels, cpu.data());
        size_t first = t.bytes;
        for (size_t i = 0; i < t.bytes && decoded; ++i)
            if (cpu[i] != gpu[at + i]) { first = i; break; }
        if (!decoded || first < t.bytes) {
            ++failed;
            std::fprintf(stderr, "[texture-check] FAIL color %02x %ux%u levels %u faces %u pitch %u%s", t.layout.color,
                         t.layout.width, t.layout.height, t.layout.levels, t.layout.faces, t.layout.pitch,
                         decoded ? "" : " (the CPU doesn't decode it)\n");
            if (decoded)
                std::fprintf(stderr, " byte %zu: cpu %02x gpu %02x\n", first, cpu[first], gpu[at + first]);
        }
        at += t.bytes;
    }
    std::fprintf(stderr, "\n[texture-check] %zu textures, %u differ\n", tests.size(), failed);
    vmaDestroyBuffer(allocator, readback, readback_allocation);
    for (i32 which = 0; which < 2; ++which) {
        upload_ring &ring = ring_of(which);
        ring.head = ring.tail = ring.used = ring.pending = 0;
    }
}

void NVxx_renderer::stage_textures(const NVxx::render_batch &batch) {
    if (!staging_ring.map || batch.textures.empty()) return;
    struct work { gpu_texture *texture; NVxx::texture_layout layout; u32 palette_entries; u8 *to; u32 words; };
    thread_local std::vector<work> todo;
    todo.clear();
    bool decoding = false;
    for (const auto &image : batch.textures) {
        const auto found = textures.find(image.key);
        if (found == textures.end()) continue;
        gpu_texture &texture = found->second;
        if (texture.view || texture.undecodable || texture.source.empty() || texture.staged_bytes || texture.uncomposed)
            continue;
        NVxx::graphics::tex_stage_t stage{};
        stage.offset = image.key.offset;
        stage.format = image.key.format;
        stage.control1 = image.key.control1;
        stage.image_rect = image.key.image_rect;
        stage.palette = image.key.palette;
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        if (layout.volume || NVxx::depth_texture_bits(layout.color) || !layout.width || !layout.height ||
            layout.width > 4096 || layout.height > 4096 || (layout.block && ctx->texture_compression_bc))
            continue;
        const u32 palette_entries = 256u >> ((stage.palette >> 2) & 3);
        if (texture.source.size() < layout.face_bytes * layout.faces + (layout.color == 0x0b ? palette_entries * 4 : 0)) continue;
        const u32 words = texel_words(layout.color), texel = words ? words * 2 : 4;
        const size_t bytes = decoded_bytes(layout, texel);
        if (texture_gpu && decode_pipeline && gpu_decodes(layout)) {
            VkDeviceSize source = 0, pixels = 0;
            u8 *const to = ring_take(texture.source.size(), source);
            if (!to || !decode_ring.take(bytes, pixels)) break;
            std::memcpy(to, texture.source.data(), texture.source.size());
            vmaFlushAllocation(allocator, static_cast<VmaAllocation>(staging_ring.allocation), source, texture.source.size());
            if (!upload_command) {
                upload_command = begin_command();
                stamp_uploads(upload_command);
            }
            if (!decoding) {
                vkCmdBindPipeline(upload_command, VK_PIPELINE_BIND_POINT_COMPUTE, decode_pipeline);
                vkCmdBindDescriptorSets(upload_command, VK_PIPELINE_BIND_POINT_COMPUTE, decode_layout, 0, 1, &decode_set,
                                        0, nullptr);
                decoding = true;
            }
            decode_on_gpu(upload_command, layout, palette_entries, source, pixels);
            texture.staged_offset = pixels;
            texture.staged_bytes = bytes;
            texture.staged_on_gpu = true;
            ring_staged.push_back(image.key);
            continue;
        }
        VkDeviceSize at = 0;
        u8 *const to = ring_take(bytes, at);
        if (!to) break;
        texture.staged_offset = at;
        texture.staged_bytes = bytes;
        texture.staged_on_gpu = false;
        ring_staged.push_back(image.key);
        todo.push_back({&texture, layout, palette_entries, to, words});
    }
    if (decoding) {
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(upload_command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                             &barrier, 0, nullptr, 0, nullptr);
    }
    if (todo.empty()) return;
    std::vector<work> &list = todo;
    const auto decode = [&list](i32 n) {
        auto &w = list[static_cast<size_t>(n)];
        if (!decode_faces(w.layout, w.palette_entries, w.texture->source, w.to, w.words)) w.texture->staged_bytes = 0;
    };
    if (list.size() > 1) g_work_pool.parallel_for(static_cast<i32>(list.size()), decode);
    else decode(0);
}

void NVxx_renderer::apply_textures(NVxx::render_batch &batch) {
    const auto retire_texture = [&](gpu_texture &texture) {
        if (texture.image || texture.view) defer_destroy([this, old = texture]() mutable { destroy_texture(old); });
        texture = {};
    };
    for (const NVxx::texture_key &key : batch.evictions)
        if (auto found = textures.find(key); found != textures.end()) {
            retire_texture(found->second);
            textures.erase(found);
            switched_content.erase(key);
        }
    for (auto &image : batch.textures) {
        gpu_texture &texture = textures[image.key];
        retire_texture(texture);
        if (!switched_content.empty()) switched_content.erase(image.key);
        const auto made = std::find_if(composing.textures.begin(), composing.textures.end(),
                                       [&](const auto &composed) { return composed.first == image.key; });
        if (made != composing.textures.end()) {
            texture = std::exchange(made->second, gpu_texture{});
            composing.textures.erase(made);
            continue;
        }
        texture.source = std::move(image.bytes);
        texture.uncomposed = std::find(composing.unread.begin(), composing.unread.end(), image.key) != composing.unread.end();
    }
}

const NVxx::graphics::render_command *NVxx_renderer::switch_textures(NVxx::render_batch &batch, size_t &next) {
    auto &switches = batch.texture_switches;
    const u32 command = switches[next].command;
    for (; next < switches.size() && switches[next].command == command; ++next) {
        auto &image = switches[next].image;
        const NVxx::texture_content content = switches[next].content;
        gpu_texture &texture = textures[image.key];
        // The draws recorded before still sample the old image.
        const auto [was, added] = switched_content.try_emplace(image.key, content);
        if (!added && texture.view && !texture.undecodable) keep_version({image.key, was->second}, std::move(texture));
        else if (texture.image || texture.view) defer_destroy([this, old = texture]() mutable { destroy_texture(old); });
        texture = {};
        switched_textures.add(1);
        was->second = content;
        if (const auto kept = kept_versions.find({image.key, content}); kept != kept_versions.end()) {
            texture = std::move(kept->second.texture);
            kept_version_bytes -= texture_image_bytes(texture);
            kept_versions.erase(kept);
            reused_versions.add(1);
        } else {
            texture.source = std::move(image.bytes);
        }
    }
    if (kept_version_bytes > version_budget || kept_versions.size() > version_count_budget) {
        std::vector<std::pair<u64, version_key>> by_use;
        by_use.reserve(kept_versions.size());
        for (const auto &[key, version] : kept_versions) by_use.emplace_back(version.used, key);
        std::sort(by_use.begin(), by_use.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &[used, key] : by_use) {
            if (kept_version_bytes <= version_budget / 4 * 3 && kept_versions.size() <= version_count_budget / 4 * 3) break;
            const auto found = kept_versions.find(key);
            kept_version_bytes -= texture_image_bytes(found->second.texture);
            defer_destroy([this, old = found->second.texture]() mutable { destroy_texture(old); });
            kept_versions.erase(found);
        }
    }
    return next < switches.size() ? batch.commands.data() + switches[next].command : nullptr;
}

void NVxx_renderer::keep_version(const version_key &version, gpu_texture &&texture) {
    auto [at, added] = kept_versions.try_emplace(version);
    if (!added) {
        kept_version_bytes -= texture_image_bytes(at->second.texture);
        defer_destroy([this, old = at->second.texture]() mutable { destroy_texture(old); });
    }
    kept_version_bytes += texture_image_bytes(texture);
    at->second.texture = std::move(texture);
    at->second.used = ++version_serial;
}

NVxx_renderer::gpu_texture *NVxx_renderer::get_texture(const NVxx::graphics::tex_stage_t &stage,
                                                       draw_state_gpu &state, u32 slot, bool sampled) {
    const NVxx::texture_layout layout = NVxx::layout_of(stage);
    const u32 color = layout.color, width = layout.width, height = layout.height;
    const u32 depth_bits = NVxx::depth_texture_bits(color);
    state.tex_info[slot] = {width, height,
        (layout.linear ? 1u : 0u) | (layout.cube ? 2u : 0u) | (depth_bits ? 4u : 0u) | (depth_bits == 24 ? 8u : 0u) |
            (NVxx::depth_texture_floating(color) ? 64u : 0u) |
            (depth_bits && ((stage.filter >> 24) & 15) != 1 ? 128u : 0u) | // a shadow map's MAG filter is not nearest
            (layout.volume ? 16u | (stage.format >> 28) << 16 : 0u) | // a volume's log2 depth
            (nearest_reads(stage) ? stage_nearest : 0u) | (render_sixths != scale_one ? scale_one << stage_finer_shift : 0u) |
            (((stage.filter >> 16) & 0x3f) >= 3 && ((stage.format >> 16) & 0xf) > 1 ? stage_mipmapped : 0u) |
            convolution_kernel(stage) << stage_kernel_shift,
        color};
    if (layout.border) [[unlikely]] {
        state.tex_info[slot][0] = layout.inner_width;
        state.tex_info[slot][1] = layout.inner_height;
        state.tex_info[slot][2] |= stage_border;
    }
    const auto drawn_at = [&](u32 sixths) { set_drawn_scale(state.tex_info[slot], sixths); };
    // find_unread_textures foresees which stages come to memory below; the two choose alike.
    if (samples_white(stage, layout)) return &white_texture;

    if (depth_bits) {
        depth_target *depth = find_depth_target(stage.offset, width, height);
        if (!depth) {
            // The console's start-up animation binds its shadow maps once before it draws them: said of one read on and on.
            if (undrawn_depth_render != render_generation && ++undrawn_depth_renders == 8)
                report_unmodelled("NVxx renderer", "a depth texture that no draw or clear made (the farthest depth)", color);
            undrawn_depth_render = render_generation;
            return &white_texture;
        }
        static gpu_texture rendered;
        rendered = {depth->image, depth->sample_view, nullptr, depth->width, depth->height, 1, depth->layout};
        // The image holds the zeta as drawn, which can be larger than the texture that reads it (Group S
        // Challenge's shadow strip: a 2048x128 texture in a 2048x256 zeta): a linear texture's texel coordinates
        // are then that image's.
        if (layout.linear) {
            state.tex_info[slot][0] = depth->width;
            state.tex_info[slot][1] = depth->height;
        }
        drawn_at(depth->sixths);
        if (stereo) state.tex_info[slot][2] |= stage_eye_layer;
        return &rendered;
    }
    if (depth_target *zeta = sampled && color == 0x35 ? zeta_read_as_colour(stage) : nullptr;
        zeta && zeta->y16 && zeta->y16_written == zeta->written) {
        const gpu_surface *drawn = sampled_surface(stage);
        if (!drawn || zeta->written > drawn->drawn) {
            static gpu_texture rendered;
            rendered = {zeta->y16, zeta->y16_sample_view, nullptr, zeta->width * 2, zeta->height, 1, zeta->y16_layout};
            state.tex_info[slot][0] = zeta->width * 2;
            state.tex_info[slot][1] = zeta->height;
            drawn_at(zeta->sixths);
            if (stereo) state.tex_info[slot][2] |= stage_eye_layer;
            return &rendered;
        }
    }
    u32 zeta_x = 0, zeta_y = 0;
    if (depth_target *zeta = sampled ? zeta_read_as_colour(stage, &zeta_x, &zeta_y) : nullptr;
        zeta && zeta->colour && zeta->colour_written == zeta->written && zeta->colour_x == zeta_x &&
        zeta->colour_y == zeta_y) {
        const gpu_surface *drawn = sampled_surface(stage);
        const VkImageView view = zeta_colour_view(*zeta, color);
        if (view && (!drawn || zeta->written > drawn->drawn)) {
            static gpu_texture rendered;
            rendered = {zeta->colour, view, nullptr, zeta->width, zeta->height, 1, zeta->colour_layout};
            state.tex_info[slot][0] = zeta->width;
            state.tex_info[slot][1] = zeta->height;
            drawn_at(zeta->sixths);
            if (stereo) state.tex_info[slot][2] |= stage_eye_layer;
            return &rendered;
        }
    }
    if (cube_image *cube = sampled && layout.cube ? current_cube(stage, color) : nullptr) {
        static gpu_texture rendered;
        rendered = {cube->image, cube_view(*cube, color), nullptr, cube->width, cube->height, 1, cube->layout};
        state.tex_info[slot][0] = cube->width;
        state.tex_info[slot][1] = cube->height;
        return &rendered;
    }
    if (gpu_surface *surface = sampled ? sampled_surface(stage) : nullptr) {
        static gpu_texture rendered;
        if (layout.levels > 1)
            if (const mip_chain *chain = current_mip_chain(stage, color)) {
                rendered = {chain->image, chain->view, nullptr, surface->width, surface->height, 1, chain->layout};
                state.tex_info[slot][0] = surface->width;
                state.tex_info[slot][1] = surface->height;
                if (stereo) state.tex_info[slot][2] |= stage_eye_layer;
                return &rendered;
            }
        rendered = {surface->color, surface_sample_view(*surface, color), nullptr,
                    surface->width, surface->height, 1, surface->color_layout};
        state.tex_info[slot][0] = surface->width;
        state.tex_info[slot][1] = surface->height;
        drawn_at(surface->sixths);
        if (stereo) state.tex_info[slot][2] |= stage_eye_layer;
        return &rendered;
    }

    const auto found = textures.find(NVxx::texture_key_of(stage));
    if (found == textures.end()) return &white_texture;
    gpu_texture &texture = found->second;
    const bool signed_channels = (stage.filter >> 28) != 0;
    if (texture.view && !(texture.blocks && signed_channels)) return &texture;
    if (texture.undecodable) return &white_texture;
#if defined(XBOX_DIAG)
    struct timed_making {
        size_t bytes;
        std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
        ~timed_making() {
            jsm::render_census.textures.fetch_add(1, std::memory_order_relaxed);
            jsm::render_census.texture_bytes.fetch_add(bytes, std::memory_order_relaxed);
            jsm::render_census.texture_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - began) .count()), std::memory_order_relaxed);
        }
    } timing{texture.source.size()};
#endif
    if (texture.view) {
        std::vector<u8> bytes = std::move(texture.source);
        defer_destroy([this, old = texture]() mutable { destroy_texture(old); });
        texture = {};
        texture.source = std::move(bytes);
    }
    if (layout.volume) return decode_volume(texture, layout, stage);
    const u32 layers = layout.faces, levels = layout.levels;
    const u32 palette_entries = 256u >> ((stage.palette >> 2) & 3);
    const size_t image_bytes = layout.face_bytes * layers;
    const bool indexed = color == 0x0b;
    const auto fail = [&] {
        texture.undecodable = true;
        texture.source = {};
        return &white_texture;
    };
    if (texture.source.size() < image_bytes + (indexed ? palette_entries * 4 : 0)) {
        report_unmodelled("NVxx renderer", "texture memory shorter than its layout (colour format)", color);
        return fail();
    }
    if (layout.block && ctx->texture_compression_bc && !signed_channels && !decode_blocks) {
        gpu_texture made = make_block_texture(layout, texture.source.data());
        if (!made.view) return fail();
        made.source = std::move(texture.source);
        made.blocks = true;
        texture = std::move(made);
        return &texture;
    }
    const u32 words = texel_words(color), texel = words ? words * 2 : 4;
    const VkFormat format = !words ? VK_FORMAT_R8G8B8A8_UNORM : words == 1 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R16G16_UNORM;
    const size_t bytes_decoded = decoded_bytes(layout, texel);
    VkDeviceSize at = texture.staged_offset;
    u8 *ring_to = nullptr;
    if (!texture.staged_bytes && recording_render) ring_to = ring_take(bytes_decoded, at);
    gpu_texture made{};
    if (texture.staged_bytes || ring_to) {
        if (ring_to && !decode_faces(layout, palette_entries, texture.source, ring_to, words)) {
            report_unmodelled("NVxx renderer", "texture colour format not decoded (white)", color);
            return fail();
        }
        made = make_texture_image(width, height, layers, levels, 0, format);
        if (made.image)
            upload_from_ring(made, texture.staged_bytes && texture.staged_on_gpu ? decode_ring : staging_ring, at,
                             bytes_decoded, texture_copies(width, height, layers, levels, 0, 0, texel));
        texture.staged_bytes = 0;
    } else {
        std::vector<u8> pixels(bytes_decoded);
        if (!decode_faces(layout, palette_entries, texture.source, pixels.data(), words)) {
            report_unmodelled("NVxx renderer", "texture colour format not decoded (white)", color);
            return fail();
        }
        made = make_texture(width, height, layers, pixels, levels, 0, format);
    }
    if (!made.view) {
        static bool said = false;
        if (!said) std::fprintf(stderr, "[nvxx] a texture's image could not be made (its allocation failed): it samples white\n");
        said = true;
        return fail();
    }
    texture = std::move(made);
    return &texture;
}

NVxx_renderer::gpu_texture *NVxx_renderer::decode_volume(gpu_texture &texture, const NVxx::texture_layout &layout,
                                                         const NVxx::graphics::tex_stage_t &stage) {
    const u32 color = layout.color, palette_entries = 256u >> ((stage.palette >> 2) & 3);
    const bool indexed = color == 0x0b;
    const auto fail = [&](const char *why) {
        report_unmodelled("NVxx renderer", why, color);
        texture.undecodable = true;
        texture.source = {};
        return &white_texture;
    };
    if (!layout.depth || layout.depth > 512) return fail("volume texture depth out of range (colour format)");
    if (texture.source.size() < layout.face_bytes + (indexed ? palette_entries * 4 : 0))
        return fail("texture memory shorter than its layout (colour format)");
    size_t texels = 0;
    for (u32 level = 0; level < layout.levels; ++level)
        texels += static_cast<size_t>(std::max(layout.width >> level, 1u)) * std::max(layout.height >> level, 1u) *
                  std::max(layout.depth >> level, 1u);
    std::vector<u8> pixels(texels * 4);
    size_t read = 0, written = 0;
    for (u32 level = 0; level < layout.levels; ++level) {
        const u32 w = std::max(layout.width >> level, 1u), h = std::max(layout.height >> level, 1u),
                  d = std::max(layout.depth >> level, 1u);
        if (!NVxx::decode_volume_texels(color, texture.source.data() + read, w, h, d,
                                        indexed ? texture.source.data() + layout.face_bytes : nullptr, palette_entries,
                                        pixels.data() + written))
            return fail("volume texture colour format not decoded (white)");
        read += layout.level_bytes(level);
        written += static_cast<size_t>(w) * h * d * 4;
    }
    gpu_texture made = make_texture(layout.width, layout.height, 1, pixels, layout.levels, layout.depth);
    if (!made.view) return fail("volume texture image not made (colour format)");
    texture = std::move(made);
    return &texture;
}

// FILTER's LOD bias with the render scale's (add_scale_lod_biases), in 1/256 level, the sum kept to FILTER's range.
VkSampler NVxx_renderer::get_sampler(const NVxx::graphics::tex_stage_t &stage, i32 scale_bias) {
    return get_sampler_biased(stage, static_cast<u32>(std::clamp(NVxx::lod_bias_of(stage) + scale_bias, -0x1000, 0xfff)) & 0x1fff);
}

// bias_bits: the LOD bias as FILTER bits 12:0 hold it, FILTER's own (get_sampler) or with the render scale's.
VkSampler NVxx_renderer::get_sampler_biased(const NVxx::graphics::tex_stage_t &stage, u32 bias_bits) {
    // WRAP (S bits 3:0, T 11:8, R 19:16: 1 repeat, 2 mirror, 3 clamp to edge, 4 border, 5 clamp),
    // FILTER (minify 21:16: nearest, linear, then the four mipmap modes; magnify 27:24; LOD bias
    // 12:0, signed 5.8), CONTROL0's LOD clamps (maximum 17:6, minimum 29:18, 4.8) and, for the
    // border, BORDER_COLOR (A8R8G8B8). A shadow map's border of FFFFFFFFh reads as the farthest depth.
    // CONTROL0 bits 5:4 are the most anisotropy: 1, 2, 4 or 8 to 1. The GPU takes up to that many bilinear
    // taps along the footprint's long axis, with the level of detail from its long side over the taps.
    // Vulkan without VK_EXT_custom_border_color, MoltenVK, has three border colours.
    const u32 border = stage.border_color;
    const VkBorderColor border_color = custom_border(border) || border == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                                       : border == 0xff000000u                                             ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                                               : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    // The shader weighs a convolution filter's texels, each read alone.
    const u32 filter = convolution_kernel(stage) ? 0x01010000u : stage.filter;
    const u64 key = static_cast<u64>(stage.address & 0xf) | static_cast<u64>(stage.address >> 4 & 0xf0) | static_cast<u64>(stage.address >> 8 & 0xf00) |
                    static_cast<u64>(bias_bits) << 12 | static_cast<u64>(filter >> 16 & 0x3f) << 25 |
                    static_cast<u64>(filter >> 24 & 0xf) << 31 | static_cast<u64>(stage.control0 >> 6 & 0xffffff) << 35 |
                    static_cast<u64>(border_color) << 59 | static_cast<u64>(stage.control0 >> 4 & 3) << 62;
    if (auto found = samplers.find(key); found != samplers.end()) return found->second;
    const auto address = [](u32 mode) {
        switch (mode) {
            case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    };
    const u32 minify = filter >> 16 & 0x3f, magnify = filter >> 24 & 0xf;
    const bool mipmapped = minify >= 3 && minify <= 6;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = magnify == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.minFilter = minify == 1 || minify == 3 || minify == 5 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.mipmapMode = minify == 5 || minify == 6 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = address(stage.address & 0xf);
    info.addressModeV = address(stage.address >> 8 & 0xf);
    info.addressModeW = address(stage.address >> 16 & 0xf);
    info.minLod = mipmapped ? static_cast<f32>(stage.control0 >> 18 & 0xfff) / 256.0f : 0.0f;
    // Without mipmaps the texture's first level, still with a level of detail over 0 for the host to take MIN's
    // filter by: one clamped to 0 is magnified.
    info.maxLod = mipmapped ? std::max(info.minLod, static_cast<f32>(stage.control0 >> 6 & 0xfff) / 256.0f) : 0.25f;
    // Metal's samplers have an LOD bias on its newest GPUs only: nvxx.frag adds it on the others.
    if (ctx->sampler_lod_bias) {
        const f32 bias = static_cast<f32>(static_cast<i32>(bias_bits ^ 0x1000) - 0x1000) / 256.0f,
                  limit = ctx->props.limits.maxSamplerLodBias;
        info.mipLodBias = std::clamp(bias, -limit, limit);
        if (info.mipLodBias != bias) {
            // A bias of -12 or less takes the level of detail to the least one allowed wherever a pixel covers fewer than
            // 4,096 texels across, the largest texture whole: the sampler is held at that level, which needs no bias and
            // is the same on every device. (Enter the Matrix sets -16, FILTER's least; M4 and NVIDIA samplers stop short.)
            if (bias <= -12.0f) {
                info.mipLodBias = 0.0f;
                info.maxLod = info.minLod;
            } else
                report_unmodelled("NVxx renderer", "texture LOD bias past the device's limit (FILTER bits 12:0)", bias_bits);
        }
    }
    info.borderColor = border_color;
    if (const u32 aniso = stage.control0 >> 4 & 3; aniso && ctx->sampler_anisotropy) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = std::min(static_cast<f32>(1u << aniso), ctx->props.limits.maxSamplerAnisotropy);
    }
    VkSampler sampler{};
    if (vkCreateSampler(ctx->device, &info, nullptr, &sampler) != VK_SUCCESS) return ctx->sampler_linear;
    samplers.emplace(key, sampler);
    return sampler;
}
#endif
