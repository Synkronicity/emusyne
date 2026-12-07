#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "render/vk_context.h"
#include "system/xbox360/xenos_cp.h"
#include "system/xbox360/xenos_texture.h"
#include "system/xbox360/xenos_tiling.h"
#include "vma/vk_mem_alloc.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace {

const u32 xenos_vs_spv[] = {
#include "xenos.vert.spv.inc"
};
const u32 xenos_fs_spv[] = {
#include "xenos.frag.spv.inc"
};

namespace X = XBOX360::XENOS;
namespace CTX = XBOX360::XENOS::CTX;

constexpr VkFormat TARGET_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
// xenos_ops.glsl's constants block: alu[512] vec4, fetch[192], vertex_base[96], texture_binding[32],
// the alpha test and its reference.
constexpr u32 ALU_BYTES = 512 * 16, FETCH_AT = ALU_BYTES, VERTEX_BASE_AT = FETCH_AT + 192 * 4,
              TEXTURE_BINDING_AT = VERTEX_BASE_AT + 96 * 4, ALPHA_AT = TEXTURE_BINDING_AT + 32 * 4,
              CONSTANT_BYTES = ALPHA_AT + 16;
constexpr u32 TEXTURE_BINDINGS = 16, MAX_COMMANDS = 256;

struct push_block {
    float target[4];
    float scale[4];
    float offset[4];
    u32 control[4];
};

u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

i32 signed15(u32 v) { return static_cast<i32>(v << 17) >> 17; }

// RB_BLENDCONTROL's factors and functions (Xenia's BlendFactor, BlendOp); the capture refused the rest.
VkBlendFactor blend_factor(u32 f) {
    switch (f) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 4: return VK_BLEND_FACTOR_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 8: return VK_BLEND_FACTOR_DST_COLOR;
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_DST_ALPHA;
        case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        default: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    }
}
VkBlendOp blend_op(u32 f) {
    switch (f) {
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_MIN;
        case 3: return VK_BLEND_OP_MAX;
        case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
    }
}
VkPrimitiveTopology topology(u32 prim) {
    switch (prim) {
        case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
VkSamplerAddressMode address_mode(u32 clamp) {
    switch (clamp) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                   VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

u64 mix(u64 h, u64 v) { return (h ^ v) * 0x100000001b3ull; }

// RB_SURFACE_INFO's MSAA mode: 1, 2 or 4 samples.
VkSampleCountFlagBits samples_of(u32 msaa) {
    return msaa == 2 ? VK_SAMPLE_COUNT_4_BIT : msaa == 1 ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
}

void depth_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                   VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

} // namespace

template struct render_worker<xenos_renderer>;

bool xenos_render_worker::start(vk_context *context) {
    if (running()) return true;
    if (!renderer.setup(context)) return false;
    launch("xenos-render");
    return true;
}

bool xenos_renderer::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    // A size class: the next power of two from 4 KB.
    VkDeviceSize cls = 4096;
    while (cls < size) cls <<= 1;
    if (auto &pool = buffer_pool[{usage, cls}]; !pool.empty()) {
        out = pool.back();
        pool.pop_back();
        pooled_bytes -= static_cast<size_t>(out.size);
        return true;
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = cls;
    bi.usage = usage;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info) != VK_SUCCESS) return false;
    out.mapped = info.pMappedData;
    out.size = bi.size;
    out.usage = usage;
    return out.mapped != nullptr;
}

void xenos_renderer::free_buffer(buffer &b) {
    if (!b.handle) return;
    if (pooled_bytes + b.size <= POOL_LIMIT && b.usage) {
        pooled_bytes += static_cast<size_t>(b.size);
        buffer_pool[{b.usage, b.size}].push_back(b);
    } else {
        vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
    }
    b = {};
}

bool xenos_renderer::make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                image &out) {
    if (auto &pool = image_pool[{width, height, format, samples, usage}]; !pool.empty()) {
        out = pool.back();
        pool.pop_back();
        pooled_bytes -= size_t{width} * height * 4 * samples;
        return true;
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr) != VK_SUCCESS) return false;
    out.width = width;
    out.height = height;
    out.format = format;
    out.samples = samples;
    out.usage = usage;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {format != depth_format ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                                                  : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                           0, 1, 0, 1};
    return vkCreateImageView(device, &vi, nullptr, &out.view) == VK_SUCCESS;
}

void xenos_renderer::free_image(image &i) {
    if (!i.handle) return;
    const size_t bytes = size_t{i.width} * i.height * 4 * i.samples;
    if (i.view && i.width && pooled_bytes + bytes <= POOL_LIMIT) {
        pooled_bytes += bytes;
        image_pool[{i.width, i.height, i.format, i.samples, i.usage}].push_back(i);
    } else {
        if (i.view) vkDestroyImageView(device, i.view, nullptr);
        for (const auto &[key, v] : i.swizzled) vkDestroyImageView(device, v, nullptr);
        vmaDestroyImage(vk->allocator, i.handle, i.allocation);
    }
    i = {};
}

VkImageView xenos_renderer::swizzled_view(image &img, VkImageView plain, const VkComponentSwizzle (&plain_map)[4],
                                          const VkComponentSwizzle (&xyzw)[4], u32 swizzle) {
    // Codes 0-3 the texel's X-W, 4 and 5 zero and one (Xenia's TextureSwizzle); 6 and 7 have no
    // source: zero, reported.
    VkComponentSwizzle out[4];
    for (u32 i = 0; i < 4; ++i) {
        const u32 code = (swizzle >> (3 * i)) & 7;
        if (code > 5) report_unmodelled("xenos renderer", "a texture swizzle code 6 or 7 (no source): read as zero", code);
        out[i] = code < 4 ? xyzw[code] : code == 5 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO;
    }
    if (std::equal(out, out + 4, plain_map)) return plain;
    u32 key = 0;
    for (u32 i = 0; i < 4; ++i) key |= static_cast<u32>(out[i]) << (3 * i);
    for (const auto &[k, v] : img.swizzled)
        if (k == key) return v;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = img.format;
    vi.components = {out[0], out[1], out[2], out[3]};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v{};
    if (vkCreateImageView(device, &vi, nullptr, &v) != VK_SUCCESS) {
        report_unmodelled("xenos renderer", "a swizzled texture view could not be made: the texture read unswizzled");
        return plain;
    }
    img.swizzled.emplace_back(key, v);
    return v;
}

namespace {
// The image's components, as a texture's view reads them plainly and as the texel's X-W. An
// 8:8:8:8 texel's X is the image's blue and Z its red: what Direct3D's ARGB textures (swizzle ZYXW)
// and the 1888 kernel's EDRAM training draw right with, read plainly (inferred: applying ZYXW to
// red-first texels fails the training, fatal error 9Ah 4A 24 01). One-channel and float texels, and
// DXT's decoded colours, are X first.
constexpr VkComponentSwizzle RGBA[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
constexpr VkComponentSwizzle BGRA[4] = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
} // namespace

void xenos_renderer::drain_pools() {
    for (auto &[key, pool] : buffer_pool)
        for (auto &b : pool) vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
    buffer_pool.clear();
    for (auto &[key, pool] : image_pool)
        for (auto &i : pool) {
            if (i.view) vkDestroyImageView(device, i.view, nullptr);
            for (const auto &[key, v] : i.swizzled) vkDestroyImageView(device, v, nullptr);
            vmaDestroyImage(vk->allocator, i.handle, i.allocation);
        }
    image_pool.clear();
    pooled_bytes = 0;
}

bool xenos_renderer::setup(vk_context *context) {
    vk = context;
    device = vk->device;
    vertex_generator.emplace(std::span<const u32>(xenos_vs_spv), false);
    pixel_generator.emplace(std::span<const u32>(xenos_fs_spv), true);
    if (!vertex_generator->usable() || !pixel_generator->usable()) {
        std::fprintf(stderr, "xenos renderer: the shader skeletons lack what the translator needs\n");
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[3]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEXTURE_BINDINGS,
                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 3;
    li.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout) != VK_SUCCESS) return false;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push_block)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &set_layout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pli, nullptr, &layout) != VK_SUCCESS) return false;

    // Depth and stencil: 32-bit float depth where the device has it (Xenos's 24-bit depth fits), else
    // 24-bit.
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
    depth_format = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D32_SFLOAT_S8_UINT
                                                                                               : VK_FORMAT_D24_UNORM_S8_UINT;
    for (u32 msaa = 0; msaa < 3; ++msaa)
        if (!pass_for(TARGET_FORMAT, msaa)) return false;

    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * MAX_COMMANDS},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEXTURE_BINDINGS * MAX_COMMANDS}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = MAX_COMMANDS;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    for (auto &slot : slots) {
        if (vkCreateDescriptorPool(device, &dpi, nullptr, &slot.pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = vk->cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ai, &slot.cb) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &slot.fence) != VK_SUCCESS) return false;
    }

    // The image every unused texture binding shows, and the buffer a draw with no vertex fetch binds.
    if (!make_image(1, 1, TARGET_FORMAT, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    dummy_texture))
        return false;
    if (!make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummy_vertices)) return false;
    std::memset(dummy_vertices.mapped, 0, 16);
    VkCommandBuffer cb = vk->begin_oneshot();
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    vk->end_oneshot(cb);
    return true;
}

void xenos_renderer::teardown() {
    if (!device) return;
    complete(true);
    vkDeviceWaitIdle(device);
    for (auto &[key, f] : framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    framebuffers.clear();
    for (auto &[key, t] : targets) free_image(t.img);
    targets.clear();
    for (auto &[key, t] : texture_cache) free_image(t.img);
    texture_cache.clear();
    for (auto &[key, p] : pictures) {
        if (p.swapped) vkDestroyImageView(device, p.swapped, nullptr);
        free_image(p.img);
    }
    pictures.clear();
    texture_cache_bytes = 0;
    edram_owner.fill(0);
    for (auto &[key, p] : pipelines) vkDestroyPipeline(device, p, nullptr);
    pipelines.clear();
    for (auto &[key, m] : modules) vkDestroyShaderModule(device, m, nullptr);
    modules.clear();
    for (auto &[key, s] : samplers) vkDestroySampler(device, s, nullptr);
    samplers.clear();
    free_image(dummy_texture);
    free_buffer(dummy_vertices);
    drain_pools();
    for (auto &slot : slots) {
        if (slot.fence) vkDestroyFence(device, slot.fence, nullptr);
        if (slot.cb) vkFreeCommandBuffers(device, vk->cmd_pool, 1, &slot.cb);
        if (slot.pool) vkDestroyDescriptorPool(device, slot.pool, nullptr);
        if (slot.queries) vkDestroyQueryPool(device, slot.queries, nullptr);
        slot = {};
    }
    next_slot = 0;
    submissions = completed = 0;
    for (auto &[key, p] : passes)
        if (p) vkDestroyRenderPass(device, p, nullptr);
    passes.clear();
    blend_support.clear();
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    layout = {};
    set_layout = {};
    device = {};
}

VkRenderPass xenos_renderer::pass_for(VkFormat color, u32 msaa) {
    if (const auto found = passes.find({color, msaa}); found != passes.end()) return found->second;
    VkAttachmentDescription attachments[2]{};
    for (auto &a : attachments) {
        a.samples = samples_of(msaa);
        a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    attachments[0].format = color;
    attachments[0].initialLayout = attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].format = depth_format;
    attachments[1].initialLayout = attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;
    subpass.pDepthStencilAttachment = &depth_ref;
    constexpr VkPipelineStageFlags attachment_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags attachment_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT, attachment_stages,
                       attachment_access | VK_ACCESS_TRANSFER_WRITE_BIT, attachment_access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, attachment_stages, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       attachment_access, attachment_access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 2;
    rpi.pAttachments = attachments;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return passes[{color, msaa}] = pass;
}

bool xenos_renderer::blendable(VkFormat color) {
    if (const auto found = blend_support.find(color); found != blend_support.end()) return found->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, color, &fp);
    return blend_support[color] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

VkFormat xenos_renderer::color_format(u32 format) {
    // Xenia's ColorRenderTargetFormat numbering: 0 k_8_8_8_8, 0xE k_32_FLOAT.
    return format == 0xe ? VK_FORMAT_R32_SFLOAT : TARGET_FORMAT;
}

xenos_renderer::target *xenos_renderer::target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error) {
    rows = std::clamp((rows + 15) & ~15u, 16u, 16384u);
    if (depth) format = 0;
    const u64 key = target_key(depth, base, pitch, msaa, format);
    auto found = targets.find(key);
    if (found != targets.end() && found->second.height >= rows) return &found->second;
    // Making or growing one frees what batches in flight may still read: they retire first.
    complete(true);
    target made;
    made.width = pitch;
    made.height = rows;
    made.samples = samples_of(msaa);
    made.depth = depth;
    made.format = format;
    made.key = key;
    made.base = base;
    made.pitch = pitch;
    made.msaa = msaa;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!make_image(pitch, rows, depth ? depth_format : color_format(format), made.samples, usage, made.img)) {
        error = "xenos renderer: a render target's image could not be made";
        return nullptr;
    }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageLayout kept = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                            : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                  : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const auto barrier = depth ? depth_barrier : image_barrier;
    VkCommandBuffer cb = vk->begin_oneshot();
    barrier(cb, made.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
    if (depth) {
        const VkClearDepthStencilValue zero{};
        vkCmdClearDepthStencilImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    } else {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    }
    if (found != targets.end()) {
        // Grown: the rows it had, kept.
        target &old = found->second;
        barrier(cb, old.img.handle, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {aspect, 0, 0, 1};
        region.extent = {old.width, old.height, 1};
        vkCmdCopyImage(cb, old.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &region);
    } else {
        report_unmodelled("xenos renderer", depth ? "EDRAM's depth and stencil before anything is drawn into them: zeros (no source gives its power-on contents)"
                                                  : "EDRAM before anything is drawn into it: zeros (no source gives its power-on contents)");
    }
    barrier(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    vk->end_oneshot(cb);
    if (found != targets.end()) {
        const VkImage gone = found->second.img.handle;
        for (auto it = framebuffers.begin(); it != framebuffers.end();) {
            if (it->first.first == gone || it->first.second == gone) {
                vkDestroyFramebuffer(device, it->second, nullptr);
                it = framebuffers.erase(it);
            } else {
                ++it;
            }
        }
        free_image(found->second.img);
        targets.erase(found);
    }
    return &(targets[key] = made);
}

namespace {
// XBOX360_RENDER_TIMES set: each job's phases timed, summed and printed every 500 jobs.
struct job_times {
    bool on = std::getenv("XBOX360_RENDER_TIMES") != nullptr;
    bool empty = on && std::getenv("XBOX360_RENDER_TIMES")[0] == '2';
    bool each = on && std::getenv("XBOX360_RENDER_TIMES")[0] == '3';
    double targets{}, record{}, gpu{}, readback{}, empty_ms{}, waited{};
    // GPU timestamps (each slot's query pool): 0 at the start, 1 after the texture uploads, 2 + n
    // after command n.
    double period{};
    double uploads_gpu{}, draws_gpu{}, resolves_gpu{}, clears_gpu{};
    u64 draws{}, edram_copies{};
    u64 jobs{}, commands{}, resolves{};
    using clock = std::chrono::steady_clock;
    static double ms(clock::time_point a, clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
    void print() {
        std::fprintf(stderr, "[xenos times] %llu jobs, %llu commands, %llu resolves: targets %.0f ms, record %.0f ms, submit %.0f ms, fence waits %.0f ms, readback %.0f ms, empty submits %.0f ms; "
                     "GPU: uploads %.0f ms, %llu draws %.0f ms, resolves %.0f ms, clears %.0f ms; EDRAM copy regions %llu\n",
                     (unsigned long long)jobs, (unsigned long long)commands, (unsigned long long)resolves, targets, record, gpu, waited, readback, empty_ms,
                     uploads_gpu, (unsigned long long)draws, draws_gpu, resolves_gpu, clears_gpu, (unsigned long long)edram_copies);
    }
} times;
} // namespace

namespace {
// An EDRAM tile's size in a target's pixels: 80x16 samples of 32 bits; 2x MSAA's samples are two
// rows of a pixel (80x8 pixels), 4x's two by two (40x8: Xenia's layout, as documentation).
u32 tile_width(u32 msaa) { return msaa == 2 ? 40 : 80; }
u32 tile_height(u32 msaa) { return msaa ? 8 : 16; }
} // namespace

template <typename F>
void xenos_renderer::edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass) {
    const u32 tw = tile_width(t.msaa), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    x0 = std::clamp(x0, 0, static_cast<i32>(t.width));
    x1 = std::clamp(x1, x0, static_cast<i32>(t.width));
    y0 = std::clamp(y0, 0, static_cast<i32>(t.height));
    y1 = std::clamp(y1, y0, static_cast<i32>(t.height));
    if (x1 <= x0 || y1 <= y0 || !per_row) return;
    // The copies, by the target they come from.
    std::map<u64, std::vector<VkImageCopy>> copies;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
        for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            edram_owner[k] = t.key;
            if (!from || from == t.key) continue;
            const auto found = targets.find(from);
            if (found == targets.end()) continue;
            const target &u = found->second;
            if (u.depth != t.depth || u.samples != t.samples || u.img.format != t.img.format) {
                report_unmodelled("xenos renderer", "EDRAM tiles a target of another kind, format or MSAA mode wrote last: not carried over (no reinterpretation modelled)");
                continue;
            }
            const u32 utw = tile_width(u.msaa), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw;
            const u32 uk = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
            const u32 ux = uk % u_row * utw, uy = uk / u_row * uth, dx = tx * tw, dy = ty * th;
            if (ux >= u.width || uy >= u.height || dx >= t.width || dy >= t.height) continue;
            VkImageCopy r{};
            r.srcSubresource = r.dstSubresource = {aspect, 0, 0, 1};
            r.srcOffset = {static_cast<i32>(ux), static_cast<i32>(uy), 0};
            r.dstOffset = {static_cast<i32>(dx), static_cast<i32>(dy), 0};
            r.extent = {std::min({tw, u.width - ux, t.width - dx}), std::min({th, u.height - uy, t.height - dy}), 1};
            // Joined to the region before where both continue it along a row.
            auto &list = copies[from];
            if (!list.empty()) {
                VkImageCopy &p = list.back();
                if (p.srcOffset.y == r.srcOffset.y && p.dstOffset.y == r.dstOffset.y && p.extent.height == r.extent.height &&
                    p.srcOffset.x + static_cast<i32>(p.extent.width) == r.srcOffset.x &&
                    p.dstOffset.x + static_cast<i32>(p.extent.width) == r.dstOffset.x) {
                    p.extent.width += r.extent.width;
                    continue;
                }
            }
            list.push_back(r);
        }
    if (copies.empty()) return;
    // Rows of the same span joined where both continue the one above: a few rectangles, not a
    // region per tile (each region is a copy of its own on Metal).
    for (auto &[from, regions] : copies) {
        std::vector<VkImageCopy> joined;
        for (const auto &r : regions) {
            bool merged = false;
            for (auto &p : joined)
                if (p.srcOffset.x == r.srcOffset.x && p.dstOffset.x == r.dstOffset.x && p.extent.width == r.extent.width &&
                    p.srcOffset.y + static_cast<i32>(p.extent.height) == r.srcOffset.y &&
                    p.dstOffset.y + static_cast<i32>(p.extent.height) == r.dstOffset.y) {
                    p.extent.height += r.extent.height;
                    merged = true;
                    break;
                }
            if (!merged) joined.push_back(r);
        }
        regions = std::move(joined);
        times.edram_copies += regions.size();
    }
    end_pass();
    report_unmodelled("xenos renderer", "EDRAM shared: a target's tiles another target at overlapping EDRAM wrote last, copied in before it is used");
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const auto barrier = t.depth ? depth_barrier : image_barrier;
    barrier(cb, t.img.handle, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (auto &[from, regions] : copies) {
        const target &u = targets.find(from)->second;
        barrier(cb, u.img.handle, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImage(cb, u.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       static_cast<u32>(regions.size()), regions.data());
        barrier(cb, u.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept, VK_ACCESS_TRANSFER_READ_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    barrier(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
}

VkFramebuffer xenos_renderer::framebuffer_for(const target &color, const target &depth, VkExtent2D &extent, std::string &error) {
    extent = {std::min(color.width, depth.width), std::min(color.height, depth.height)};
    const auto key = std::make_pair(color.img.handle, depth.img.handle);
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    const VkImageView views[2] = {color.img.view, depth.img.view};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass_for(color.img.format, color.msaa);
    if (!fi.renderPass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    fi.attachmentCount = 2;
    fi.pAttachments = views;
    fi.width = extent.width;
    fi.height = extent.height;
    fi.layers = 1;
    VkFramebuffer f{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &f) != VK_SUCCESS) {
        error = "xenos renderer: a render target's framebuffer could not be made";
        return VK_NULL_HANDLE;
    }
    return framebuffers[key] = f;
}

VkShaderModule xenos_renderer::shader_module(const X::shader &s, u32 interpolators, std::string &error) {
    const u64 key = mix(s.hash, interpolators);
    if (const auto found = modules.find(key); found != modules.end()) return found->second;
    const std::vector<u32> code = (s.pixel ? *pixel_generator : *vertex_generator).module(s.program, interpolators);
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule m{};
    if (vkCreateShaderModule(device, &mi, nullptr, &m) != VK_SUCCESS) {
        error = "xenos renderer: a translated shader's module could not be made";
        return VK_NULL_HANDLE;
    }
    return modules[key] = m;
}

VkPipeline xenos_renderer::pipeline(const X::render_command &c, VkShaderModule vs, VkShaderModule ps, std::string &error) {
    const u32 prim = c.initiator & 0x3f, mode = c.reg(CTX::PA_SU_SC_MODE_CNTL) & 7, blend = c.reg(CTX::RB_BLENDCONTROL0),
              mask = c.reg(CTX::RB_COLOR_MASK) & 0xf, depth = c.reg(CTX::RB_DEPTHCONTROL) & 0xfffff,
              msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    const VkFormat color = color_format((c.reg(CTX::RB_COLOR_INFO) >> 16) & 0xf);
    // Primitive restart: indices from memory, PA_SU_SC_MODE_CNTL's multi_prim_ib_ena (bit 21), a
    // strip or fan (Vulkan restarts no lists).
    const bool restart = c.indices >= 0 && ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) && (prim == 3 || prim == 5 || prim == 6);
    u64 key = 0xcbf29ce484222325ull;
    for (u64 v : {reinterpret_cast<u64>(vs), reinterpret_cast<u64>(ps), u64{prim}, u64{mode}, u64{blend}, u64{mask}, u64{depth}, u64{msaa},
                  u64{restart}, u64{color}})
        key = mix(key, v);
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    // A rectangle list is drawn as two triangles a rectangle (xenos.vert).
    assembly.topology = prim == 8 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topology(prim);
    assembly.primitiveRestartEnable = restart;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    // PA_SU_SC_MODE_CNTL: bit 0 culls front faces, bit 1 back faces; bit 2 front faces are clockwise.
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = ((mode & 1) ? VK_CULL_MODE_FRONT_BIT : 0) | ((mode & 2) ? VK_CULL_MODE_BACK_BIT : 0);
    raster.frontFace = (mode & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = samples_of(msaa);
    // RB_DEPTHCONTROL: stencil 0, z 1, z write 2, z function 4-6, stencil function 8-10, its fail,
    // pass and depth-fail operations 11-13, 14-16, 17-19 (Xenos's numbering is Vulkan's for both).
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_stencil.depthTestEnable = (depth & 2) != 0;
    depth_stencil.depthWriteEnable = (depth & 2) && (depth & 4);
    depth_stencil.depthCompareOp = static_cast<VkCompareOp>((depth >> 4) & 7);
    depth_stencil.stencilTestEnable = (depth & 1) != 0;
    depth_stencil.front.compareOp = static_cast<VkCompareOp>((depth >> 8) & 7);
    depth_stencil.front.failOp = static_cast<VkStencilOp>((depth >> 11) & 7);
    depth_stencil.front.passOp = static_cast<VkStencilOp>((depth >> 14) & 7);
    depth_stencil.front.depthFailOp = static_cast<VkStencilOp>((depth >> 17) & 7);
    depth_stencil.back = depth_stencil.front;
    // RB_BLENDCONTROL0: colour source 0-4, function 5-7, destination 8-12; alpha the same from 16.
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.srcColorBlendFactor = blend_factor(blend & 0x1f);
    attachment.colorBlendOp = blend_op((blend >> 5) & 7);
    attachment.dstColorBlendFactor = blend_factor((blend >> 8) & 0x1f);
    attachment.srcAlphaBlendFactor = blend_factor((blend >> 16) & 0x1f);
    attachment.alphaBlendOp = blend_op((blend >> 21) & 7);
    attachment.dstAlphaBlendFactor = blend_factor((blend >> 24) & 0x1f);
    attachment.blendEnable = (blend & 0x1fff1fff) != 0x00010001;
    if (attachment.blendEnable && !blendable(color)) {
        report_unmodelled("xenos renderer", "a draw blending into a colour format the device cannot blend: drawn unblended");
        attachment.blendEnable = VK_FALSE;
    }
    attachment.colorWriteMask = mask;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1;
    blending.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                             VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 5;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex_input;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pColorBlendState = &blending;
    gi.pDepthStencilState = &depth_stencil;
    gi.pDynamicState = &dynamic;
    gi.layout = layout;
    gi.renderPass = pass_for(color, msaa);
    if (!gi.renderPass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &p) != VK_SUCCESS) {
        error = "xenos renderer: a draw's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    return pipelines[key] = p;
}

bool xenos_renderer::float_filterable() {
    if (float_filter < 0) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_R32_SFLOAT, &fp);
        float_filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : 0;
    }
    return float_filter == 1;
}

VkSampler xenos_renderer::sampler(const u32 *fetch, bool nearest_only) {
    // Clamps (dword 0, bits 10-12 x, 13-15 y) and filters (dword 3, bits 19-20 magnification,
    // 21-22 minification): the capture refused the rest. `nearest_only`: a format the device
    // cannot filter (32-bit float on some), sampled nearest (reported).
    u32 key = ((fetch[0] >> 10) & 0x3f) | (((fetch[3] >> 19) & 0xf) << 6);
    if (nearest_only && (key >> 6)) {
        report_unmodelled("xenos renderer", "a 32-bit float texture filtered linearly where the device cannot: sampled nearest");
        key &= 0x3f;
    }
    if (const auto found = samplers.find(key); found != samplers.end()) return found->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = ((key >> 6) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = ((key >> 8) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address_mode((fetch[0] >> 10) & 7);
    si.addressModeV = address_mode((fetch[0] >> 13) & 7);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    VkSampler s{};
    vkCreateSampler(device, &si, nullptr, &s);
    return samplers[key] = s;
}

void xenos_renderer::trim_textures() {
    // Between batches: those unused for TEXTURE_IDLE batches, then the least recently used while
    // over the limit; never one a batch in flight may read.
    if (batch_number % 64 == 0)
        for (auto it = texture_cache.begin(); it != texture_cache.end();) {
            if (it->second.used + TEXTURE_IDLE + IN_FLIGHT < batch_number) {
                texture_cache_bytes -= it->second.bytes;
                free_image(it->second.img);
                it = texture_cache.erase(it);
            } else {
                ++it;
            }
        }
    while (texture_cache_bytes > TEXTURE_CACHE_LIMIT) {
        auto oldest = texture_cache.begin();
        for (auto it = texture_cache.begin(); it != texture_cache.end(); ++it)
            if (it->second.used < oldest->second.used) oldest = it;
        if (oldest == texture_cache.end() || oldest->second.used + IN_FLIGHT >= batch_number) break;
        texture_cache_bytes -= oldest->second.bytes;
        free_image(oldest->second.img);
        texture_cache.erase(oldest);
    }
}

// XBOX360_RESOLVE_DUMP=folder: a traced resolve's rectangle as a PPM there, in resolve order: an
// 8:8:8:8 target's red, green and blue (its alpha beside it, a PGM); a 32-bit float target's value
// as grey (0 to 1).
void xenos_renderer::dump_resolve(const readback &c, const u32 *pixels) {
    static const char *folder = std::getenv("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    const bool is_float = c.is_float;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u%s.ppm", folder, dumped_resolves++, c.address,
                  c.rect_w, c.rect_h, c.rect_x, c.rect_y, is_float ? "_f32" : "");
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> row(size_t{c.rect_w} * 3);
    for (u32 y = 0; y < c.rect_h; ++y) {
        for (u32 x = 0; x < c.rect_w; ++x) {
            const u32 v = pixels[y * c.rect_w + x];
            if (is_float) {
                const u8 g = static_cast<u8>(std::clamp(std::bit_cast<float>(v), 0.0f, 1.0f) * 255.0f + 0.5f);
                row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = g;
            } else {
                row[3 * x] = v & 0xff;
                row[3 * x + 1] = (v >> 8) & 0xff;
                row[3 * x + 2] = (v >> 16) & 0xff;
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    if (is_float) return;
    // An 8:8:8:8 target's alpha beside it, as grey.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = static_cast<u8>(pixels[i] >> 24);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

void xenos_renderer::retire(in_flight &slot) {
    // Its fence (waited for if it has not passed), then its resolves into their destinations'
    // layout (tiled, the rectangle at its own place: Xenia's rule) and into RAM, then what it made.
    const auto t0 = job_times::clock::now();
    vkWaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &slot.fence);
    const auto t1 = job_times::clock::now();
    for (auto &r : slot.readbacks) {
        vmaInvalidateAllocation(vk->allocator, r.data.allocation, 0, VK_WHOLE_SIZE);
        const bool swap_red_blue = (r.info >> 24) & 1;
        const auto *pixels = static_cast<const u32 *>(r.data.mapped);
        if (r.traced) dump_resolve(r, pixels);
        if (!memory || !memory->ram || u64{r.address} + r.dest.size() > memory->ram_size) {
            if (deferred_error.empty()) deferred_error = "xenos renderer: a resolve's store is outside RAM";
        } else {
            // The rectangle's pixels straight into RAM at their tiled places; the destination's
            // other bytes are left as RAM has them (r.dest, as captured, gives only the extent).
            // Four 32-bit texels whose x is aligned to 4 lie together in the layout (bits 2-3 of
            // the offset are x's low two bits: xenos_tiling.h), so each such run takes one offset.
            // The swaps chosen once, outside the loop.
            u8 *const base = memory->ram + r.address;
            const size_t limit = r.dest.size();
            const auto store = [&](auto convert) {
                for (u32 y = 0; y < r.rect_h; ++y) {
                    const u32 gy = r.rect_y + y;
                    const u32 *row = pixels + size_t{y} * r.rect_w;
                    for (u32 x = 0; x < r.rect_w;) {
                        const u32 gx = r.rect_x + x;
                        const u32 run = std::min<u32>(4 - (gx & 3), r.rect_w - x);
                        const size_t at = 4 * size_t{X::tiled_offset_2d(gx, gy, r.pitch, 2)};
                        if (at + 4 * size_t{run} <= limit) {
                            u32 out[4];
                            for (u32 k = 0; k < run; ++k) out[k] = convert(row[x + k]);
                            std::memcpy(base + at, out, 4 * size_t{run});
                        }
                        x += run;
                    }
                }
            };
            const u32 mode = r.info & 3;
            const auto by_mode = [&](auto pre) {
                switch (mode) {
                    case 1: store([&](u32 v) { v = pre(v); return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }); break;
                    case 2: store([&](u32 v) { return std::byteswap(pre(v)); }); break;
                    case 3: store([&](u32 v) { v = pre(v); return (v << 16) | (v >> 16); }); break;
                    default: store([&](u32 v) { return pre(v); }); break;
                }
            };
            if (swap_red_blue) by_mode([](u32 v) { return (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu); });
            else by_mode([](u32 v) { return v; });
            // A store from this host thread, which the layer's protection does not see: noted.
            jsm::g_ram_write_log.note(memory->ram + r.address, r.dest.size());
        }
        free_buffer(r.data);
    }
    slot.readbacks.clear();
    if (slot.queries && !slot.kinds.empty()) {
        std::vector<u64> ts(slot.kinds.size() + 2);
        vkGetQueryPoolResults(device, slot.queries, 0, static_cast<u32>(ts.size()), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT);
        const auto d = [&](size_t a, size_t b) { return ts[b] > ts[a] ? double(ts[b] - ts[a]) * times.period / 1e6 : 0.0; };
        times.uploads_gpu += d(0, 1);
        // XBOX360_RENDER_TIMES=3: each traced batch's GPU time, its uploads and each command's.
        if (slot.traced && times.each) {
            std::fprintf(stderr, "[xenos batch] %zu commands, GPU %.3f ms (uploads %.3f):", slot.kinds.size(), d(0, slot.kinds.size() + 1), d(0, 1));
            for (size_t n = 0; n < slot.kinds.size(); ++n) std::fprintf(stderr, " %c%.3f", "drc"[slot.kinds[n]], d(n + 1, n + 2));
            std::fprintf(stderr, "\n");
        }
        for (size_t n = 0; n < slot.kinds.size(); ++n) {
            const double t = d(n + 1, n + 2);
            if (slot.kinds[n] == 0) {
                times.draws_gpu += t;
                ++times.draws;
            } else if (slot.kinds[n] == 1) {
                times.resolves_gpu += t;
            } else {
                times.clears_gpu += t;
            }
        }
    }
    slot.kinds.clear();
    for (VkImageView v : slot.made.views) vkDestroyImageView(device, v, nullptr);
    for (auto &b : slot.made.buffers) free_buffer(b);
    for (auto &i : slot.made.images) free_image(i);
    slot.made.views.clear();
    slot.made.buffers.clear();
    slot.made.images.clear();
    slot.used = false;
    completed = slot.number;
    // The words waiting for this batch (and those before it).
    size_t done = 0;
    while (done < later_writes.size() && later_writes[done].after <= completed) {
        write_now(later_writes[done].at, later_writes[done].stored);
        ++done;
    }
    later_writes.erase(later_writes.begin(), later_writes.begin() + static_cast<std::ptrdiff_t>(done));
    if (times.on) {
        const auto t2 = job_times::clock::now();
        times.waited += job_times::ms(t0, t1);
        times.readback += job_times::ms(t1, t2);
    }
}

bool xenos_renderer::picture_for(u32 dest, u32 width, u32 height, VkFormat format, batch_resources &made) {
    picture &kept = pictures[dest];
    image &pic = kept.img;
    if (pic.handle && pic.width == width && pic.height == height && pic.format == format) return true;
    // The one it replaces may be bound earlier in this batch: freed with the batch.
    if (kept.swapped) made.views.push_back(kept.swapped);
    if (pic.handle) made.images.push_back(pic);
    kept = {};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (!make_image(width, height, format, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, pic) ||
        (vi.image = pic.handle, vkCreateImageView(device, &vi, nullptr, &kept.swapped) != VK_SUCCESS)) {
        made.images.push_back(pic);
        pictures.erase(dest);
        return false;
    }
    return true;
}

void xenos_renderer::write_now(u32 at, u32 stored) {
    if (!memory || !memory->ram || u64{at} + 4 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a write after the batches is outside RAM";
        return;
    }
    std::memcpy(memory->ram + at, &stored, 4);
    jsm::g_ram_write_log.note(memory->ram + at, 4);
}

void xenos_renderer::write_after(u32 at, u32 stored) {
    if (completed >= submissions && later_writes.empty()) {
        write_now(at, stored);
        return;
    }
    later_writes.push_back({submissions, at, stored});
}

void xenos_renderer::complete(bool wait) {
    // Oldest first: the slots after the next one to be used, round the ring.
    for (u32 i = 0; i < IN_FLIGHT; ++i) {
        in_flight &slot = slots[(next_slot + i) % IN_FLIGHT];
        if (!slot.used) continue;
        if (!wait && vkGetFenceStatus(device, slot.fence) != VK_SUCCESS) break;
        retire(slot);
    }
}

void xenos_renderer::complete_within(u64 timeout_ns) {
    for (u32 i = 0; i < IN_FLIGHT; ++i) {
        in_flight &slot = slots[(next_slot + i) % IN_FLIGHT];
        if (!slot.used) continue;
        const auto t0 = job_times::clock::now();
        vkWaitForFences(device, 1, &slot.fence, VK_TRUE, timeout_ns);
        if (times.on) times.waited += job_times::ms(t0, job_times::clock::now());
        break;
    }
    complete(false);
}

bool xenos_renderer::draw(std::vector<X::render_command> &commands, std::vector<X::ram_store> &stores, std::string &error) {
    stores.clear();
    if (!deferred_error.empty()) {
        error = std::move(deferred_error);
        deferred_error.clear();
        return false;
    }
    const auto t0 = job_times::clock::now();
    if (commands.size() > MAX_COMMANDS) {
        error = "xenos renderer: a batch of more commands than a batch holds";
        return false;
    }
    // A command's colour target and depth target (RB_COLOR_INFO, RB_DEPTH_INFO), made as tall as it
    // needs, both alike.
    const auto targets_of = [&](const X::render_command &c, target *&color, target *&depth) {
        const u32 pitch = c.reg(CTX::RB_SURFACE_INFO) & 0x3fff, msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
        u32 rows = c.rect_y + c.rect_h;
        if (c.what == X::render_command::kind::draw) rows = (c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff;
        color = target_for(false, c.reg(CTX::RB_COLOR_INFO) & 0xfff, pitch, msaa, (c.reg(CTX::RB_COLOR_INFO) >> 16) & 0xf, rows, error);
        if (!color) return false;
        depth = target_for(true, c.reg(CTX::RB_DEPTH_INFO) & 0xfff, pitch, msaa, 0, color->height, error);
        return depth != nullptr;
    };
    // The render targets first: making or growing one waits on its own submission.
    for (const auto &c : commands) {
        target *color = nullptr, *depth = nullptr;
        if (!targets_of(c, color, depth)) return false;
    }

    // The slot: free once the batch that used it last has retired.
    in_flight &slot = slots[next_slot];
    if (slot.used) retire(slot);
    const auto t1 = job_times::clock::now();
    batch_resources &made = slot.made;
    // Textures this batch decoded into the cache: dropped again unless the batch completes.
    std::vector<u64> fresh_textures;
    bool batch_done = false;
    // On a failure before the submission: what the batch made, freed now.
    const auto release = [&] {
        for (VkImageView v : made.views) vkDestroyImageView(device, v, nullptr);
        made.views.clear();
        for (auto &b : made.buffers) free_buffer(b);
        for (auto &i : made.images) free_image(i);
        made.buffers.clear();
        made.images.clear();
        if (!batch_done)
            for (u64 key : fresh_textures)
                if (auto it = texture_cache.find(key); it != texture_cache.end()) {
                    texture_cache_bytes -= it->second.bytes;
                    free_image(it->second.img);
                    texture_cache.erase(it);
                }
    };
    ++batch_number;
    vkResetDescriptorPool(device, slot.pool, 0);
    vkResetCommandBuffer(slot.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(slot.cb, &bi);
    VkCommandBuffer cb = slot.cb;
    if (times.on && !slot.queries) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = MAX_COMMANDS + 2;
        vkCreateQueryPool(device, &qi, nullptr, &slot.queries);
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vk->phys, &props);
        times.period = props.limits.timestampPeriod;
    }
    const VkQueryPool queries = slot.queries;
    if (queries) {
        vkCmdResetQueryPool(cb, queries, 0, static_cast<u32>(commands.size()) + 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
    }

    // Textures: each draw's, untiled into an image before the passes.
    struct bound_textures {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images{};
        std::array<u32, 32> binding{};
    };
    std::vector<bound_textures> textures(commands.size());
    VkSampler dummy_sampler = vk->sampler_nearest;
    // The textures the command processor dropped with a command, once that command's are bound
    // (a later one naming the key again brought its bytes): freed when the batch retires.
    const auto drop = [&](const X::render_command &c) {
        for (u64 key : c.drop_textures)
            if (const auto it = texture_cache.find(key); it != texture_cache.end()) {
                texture_cache_bytes -= it->second.bytes;
                made.images.push_back(it->second.img);
                texture_cache.erase(it);
            }
    };
    // The pictures this batch's resolves keep, made before any draw of it binds one (a draw after a
    // resolve in the same batch may read its picture).
    for (const auto &c : commands)
        if (c.what == X::render_command::kind::resolve && c.copy && c.keep_picture &&
            !picture_for(c.reg(CTX::RB_COPY_DEST_BASE), c.rect_w, c.rect_h, color_format((c.reg(CTX::RB_COLOR_INFO) >> 16) & 0xf), made)) {
            error = "xenos renderer: a resolve's picture could not be made";
            release();
            vkEndCommandBuffer(cb);
            return false;
        }
    for (size_t n = 0; n < commands.size(); ++n) {
        auto &bound = textures[n];
        bound.images.fill({dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        const auto &c = commands[n];
        if (c.what != X::render_command::kind::draw) {
            drop(c);
            continue;
        }
        u32 used = 0;
        // Two rounds: the slots with bytes (and links) first, then those that only name a key, which
        // may be one an earlier slot of this draw brought.
        for (u32 round = 0, slot = 0; round < 2; slot = (slot + 1) % 32, round += slot == 0) {
            const bool key_only = c.textures[slot] < 0 && c.texture_keys[slot] && !c.texture_links[slot];
            if (key_only != (round == 1)) continue;
            if (c.texture_links[slot] && used < TEXTURE_BINDINGS) {
                // A resolve's surface not in RAM yet: the picture the renderer kept of it.
                const auto found = pictures.find(c.texture_links[slot] - 1);
                if (found == pictures.end()) {
                    report_unmodelled("xenos renderer", "a texture linked to a resolve with no picture kept: black");
                    continue;
                }
                const picture &pic = found->second;
                const bool float_picture = pic.img.format == VK_FORMAT_R32_SFLOAT;
                bound.images[used] = {sampler(&c.fetch[6 * slot], float_picture && !float_filterable()),
                                      swizzled_view(found->second.img, pic.swap ? pic.swapped : pic.img.view, pic.swap ? BGRA : RGBA,
                                                    float_picture ? RGBA : pic.swap ? RGBA : BGRA, (c.fetch[6 * slot + 3] >> 1) & 0xfff),
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = used++;
                continue;
            }
            if (c.textures[slot] < 0 && c.texture_keys[slot] && used < TEXTURE_BINDINGS) {
                // Not copied: the command processor counts it as held here (texture_index).
                const u32 *f = &c.fetch[6 * slot];
                const auto hit = texture_cache.find(c.texture_keys[slot]);
                if (hit == texture_cache.end()) {
                    report_unmodelled("xenos renderer", "a texture the command processor counts as cached is not: black");
                    continue;
                }
                hit->second.used = batch_number;
                const bool float_texels = (f[1] & 0x3f) == X::TF_32_FLOAT;
                bound.images[used] = {sampler(f, float_texels && !float_filterable()),
                                      swizzled_view(hit->second.img, hit->second.img.view, RGBA, (f[1] & 0x3f) == X::TF_8_8_8_8 ? BGRA : RGBA,
                                                    (f[3] >> 1) & 0xfff),
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = used++;
                continue;
            }
            if (c.textures[slot] < 0) continue;
            if (used == TEXTURE_BINDINGS) {
                error = "xenos renderer: a draw reads more than 16 textures";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            const u32 *f = &c.fetch[6 * slot];
            const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
            // A 3D texture's size: 11, 11 and 10 bits (width, height, depth); 2D and cube: 13 and 13.
            const bool volume = ((f[5] >> 9) & 3) == 2;
            const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32;
            const u32 width = volume ? (f[2] & 0x7ff) + 1 : (f[2] & 0x1fff) + 1;
            const u32 height = volume ? ((f[2] >> 11) & 0x7ff) + 1 : ((f[2] >> 13) & 0x1fff) + 1;
            const u32 endian = (f[1] >> 6) & 3;
            const bool tiled = f[0] >> 31;
            // A cube map: its six faces stacked in one image, face n in rows n h to (n + 1) h - 1
            // (xenos_ops.glsl's xenos_texture_cube), each decoded from its own stride in memory; a 3D
            // texture's slices the same way (xenos_texture_3d; each read as a 2D surface: xenos_draw).
            const bool cube = ((f[5] >> 9) & 3) == 3;
            const u32 faces = cube ? 6 : volume ? ((f[2] >> 22) & 0x3ff) + 1 : 1, rows = height * faces;
            const u32 stride = faces > 1 ? X::face_stride(X::surface_bytes(f[1] & 0x3f, pitch, height, tiled)) : 0;
            // 32-bit float (k_32_FLOAT): its words as they are, one red float a texel; the rest as RGBA8.
            const bool float_texels = (f[1] & 0x3f) == X::TF_32_FLOAT;
            // Decoded before where the same bytes had the same layout: the cached image.
            const u64 layout_words[3] = {u64{f[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                         u64{width} << 32 | height, stride};
            const u64 key = c.texture_keys[slot] ? c.texture_keys[slot]
                                                 : XXH3_64bits_withSeed(bytes.data(), bytes.size(), XXH3_64bits(layout_words, sizeof layout_words));
            if (const auto hit = texture_cache.find(key); hit != texture_cache.end()) {
                hit->second.used = batch_number;
                bound.images[used] = {sampler(f, float_texels && !float_filterable()),
                                      swizzled_view(hit->second.img, hit->second.img.view, RGBA, (f[1] & 0x3f) == X::TF_8_8_8_8 ? BGRA : RGBA,
                                                    (f[3] >> 1) & 0xfff),
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = used++;
                continue;
            }
            image img;
            buffer staging;
            if (!make_image(width, rows, float_texels ? VK_FORMAT_R32_SFLOAT : TARGET_FORMAT, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            img) ||
                !make_buffer(VkDeviceSize{width} * rows * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging)) {
                error = "xenos renderer: a texture's image could not be made";
                made.images.push_back(img);
                made.buffers.push_back(staging);
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            texture_cache[key] = {img, batch_number, size_t{width} * rows * 4};
            texture_cache_bytes += size_t{width} * rows * 4;
            fresh_textures.push_back(key);
            made.buffers.push_back(staging);
            // 8:8:8:8, x in the low byte of the word the GPU reads (after the constant's swap): the
            // image's R8G8B8A8 bytes in memory order. 8 (format 2): one byte, read from its 32-bit
            // word after the swap, as red (Xenia's R8 for k_8: 0 green and blue, 1 alpha).
            const bool eight = (f[1] & 0x3f) == 2;
            for (u32 face = 0; face < faces; ++face) {
            auto *out = static_cast<u32 *>(staging.mapped) + size_t{face} * width * height;
            const size_t from = size_t{face} * stride;
            const u8 *data = bytes.data() + std::min(from, bytes.size());
            const size_t size = bytes.size() > from ? bytes.size() - from : 0;
            if (X::texture_compressed(f[1] & 0x3f)) {
                // DXT: its blocks decoded to RGBA8 here (xenos_texture.h).
                X::decode_compressed(f[1] & 0x3f, data, size, pitch, width, height, endian, tiled, out);
            } else
            for (u32 y = 0; y < height; ++y)
                for (u32 x = 0; x < width; ++x) {
                    if (eight) {
                        const u32 at = tiled ? X::tiled_offset_2d(x, y, pitch, 0) : y * pitch + x;
                        u32 word = 0;
                        if ((at & ~3u) + 4 <= size) std::memcpy(&word, data + (at & ~3u), 4);
                        out[y * width + x] = 0xff000000u | ((gpu_swap(word, endian) >> (8 * (at & 3))) & 0xff);
                        continue;
                    }
                    const u32 at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : y * pitch + x);
                    u32 word = 0;
                    if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                    out[y * width + x] = gpu_swap(word, endian);
                }
            }
            vmaFlushAllocation(vk->allocator, staging.allocation, 0, VK_WHOLE_SIZE);
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {width, rows, 1};
            vkCmdCopyBufferToImage(cb, staging.handle, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            bound.images[used] = {sampler(f, float_texels && !float_filterable()),
                                  swizzled_view(texture_cache[key].img, img.view, RGBA, (f[1] & 0x3f) == X::TF_8_8_8_8 ? BGRA : RGBA,
                                                (f[3] >> 1) & 0xfff),
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            bound.binding[slot] = used++;
        }
        drop(c);
    }

    struct pending_resolve {
        size_t command{};
        buffer readback;
    };
    std::vector<pending_resolve> resolves;
    VkFramebuffer current = VK_NULL_HANDLE;
    if (queries) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
    const auto fail = [&](const char *what) {
        if (error.empty()) error = what;
        if (current) vkCmdEndRenderPass(cb);
        vkEndCommandBuffer(cb);
        release();
        for (auto &r : resolves) free_buffer(r.readback);
        return false;
    };
    for (size_t n = 0; n < commands.size(); ++n) {
        struct stamp_after {
            VkCommandBuffer cb;
            VkQueryPool queries;
            u32 index;
            ~stamp_after() {
                if (queries) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, index);
            }
        } stamp{cb, queries, static_cast<u32>(n) + 2};
        const auto &c = commands[n];
        target *t = nullptr, *zt = nullptr;
        if (!targets_of(c, t, zt)) return fail("xenos renderer: a render target");
        if (c.what == X::render_command::kind::resolve) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
            }
            {
                // What it reads and clears, from the targets that last wrote those tiles of EDRAM.
                const i32 rx0 = static_cast<i32>(c.rect_x), ry0 = static_cast<i32>(c.rect_y);
                const i32 rx1 = rx0 + static_cast<i32>(c.rect_w), ry1 = ry0 + static_cast<i32>(c.rect_h);
                if (c.copy || c.clear_color) edram_sync(cb, *t, rx0, ry0, rx1, ry1, [] {});
                if (c.clear_depth) edram_sync(cb, *zt, rx0, ry0, rx1, ry1, [] {});
            }
            if (!c.copy) goto clears;
            {
            pending_resolve r{n, {}};
            if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, r.readback))
                return fail("xenos renderer: a resolve's readback buffer could not be made");
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImage source = t->img.handle;
            VkOffset3D at{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
            if (t->samples != VK_SAMPLE_COUNT_1_BIT) {
                // The samples averaged (copy_sample_select 6; the capture refused the rest).
                image single;
                if (!make_image(c.rect_w, c.rect_h, t->img.format, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, single)) {
                    made.images.push_back(single);
                    return fail("xenos renderer: a resolve's single-sample image could not be made");
                }
                made.images.push_back(single);
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkImageResolve region{};
                region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.srcOffset = at;
                region.extent = {c.rect_w, c.rect_h, 1};
                vkCmdResolveImage(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, single.handle,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                source = single.handle;
                at = {};
            }
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageOffset = at;
            copy.imageExtent = {c.rect_w, c.rect_h, 1};
            vkCmdCopyImageToBuffer(cb, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
            if (c.keep_picture) {
                // Its picture kept for draws that read the destination before it is in RAM.
                if (!picture_for(c.reg(CTX::RB_COPY_DEST_BASE), c.rect_w, c.rect_h, t->img.format, made))
                    return fail("xenos renderer: a resolve's picture could not be made");
                picture &kept = pictures[c.reg(CTX::RB_COPY_DEST_BASE)];
                image &pic = kept.img;
                const bool fresh = !kept.written;
                kept.written = true;
                kept.swap = (c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1;
                image_barrier(cb, pic.handle, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                    : VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkImageCopy region{};
                region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.srcOffset = at;
                region.extent = {c.rect_w, c.rect_h, 1};
                vkCmdCopyImage(cb, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &region);
                image_barrier(cb, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            }
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            resolves.push_back(r);
            }
        clears:
            if (c.clear_color || c.clear_depth) {
                // The rectangle cleared afterwards, in a pass of its own: the targets' raw bits,
                // R in the colour's low byte; D24S8's depth in bits 8-31, stencil 0-7.
                VkExtent2D extent{};
                const VkFramebuffer fb = framebuffer_for(*t, *zt, extent, error);
                if (!fb) return fail("xenos renderer: a framebuffer");
                VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                rbi.renderPass = pass_for(t->img.format, t->msaa);
                rbi.framebuffer = fb;
                rbi.renderArea = {{0, 0}, extent};
                vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
                VkClearAttachment clears[2]{};
                u32 count = 0;
                if (c.clear_color) {
                    const u32 v = c.reg(CTX::RB_COLOR_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    clears[count].colorAttachment = 0;
                    if (t->img.format == VK_FORMAT_R32_SFLOAT)
                        clears[count].clearValue.color.float32[0] = std::bit_cast<float>(v); // the raw 32 bits
                    else
                        for (u32 i = 0; i < 4; ++i) clears[count].clearValue.color.float32[i] = static_cast<float>((v >> (8 * i)) & 0xff) / 255.0f;
                    ++count;
                }
                if (c.clear_depth) {
                    const u32 v = c.reg(CTX::RB_DEPTH_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    clears[count].clearValue.depthStencil = {static_cast<float>(v >> 8) / 16777215.0f, v & 0xff};
                    ++count;
                }
                const VkClearRect rect{{{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y)},
                                        {std::min(c.rect_w, extent.width - std::min(c.rect_x, extent.width)),
                                         std::min(c.rect_h, extent.height - std::min(c.rect_y, extent.height))}},
                                       0, 1};
                if (rect.rect.extent.width && rect.rect.extent.height) vkCmdClearAttachments(cb, count, clears, 1, &rect);
                vkCmdEndRenderPass(cb);
            }
            continue;
        }

        // A draw. Its shaders, its pipeline.
        const u32 interpolators = std::min(16u, ((c.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) + 1);
        const VkShaderModule vs = shader_module(*c.vs, 0, error), ps = vs ? shader_module(*c.ps, interpolators, error) : VK_NULL_HANDLE;
        const VkPipeline p = ps ? pipeline(c, vs, ps, error) : VK_NULL_HANDLE;
        if (!p) return fail("xenos renderer: a draw's shaders or pipeline");

        // Its vertex buffers, one after another in one buffer; its constants.
        std::array<u32, 96> vertex_base{};
        std::vector<i32> placed(c.memory.size(), -1);
        u32 words = 0;
        for (u32 slot = 0; slot < 96; ++slot) {
            const i32 m = c.vertices[slot];
            if (m < 0) continue;
            if (placed[static_cast<size_t>(m)] < 0) {
                placed[static_cast<size_t>(m)] = static_cast<i32>(words);
                words += static_cast<u32>(c.memory[static_cast<size_t>(m)].bytes.size() / 4);
            }
            // Moved back by the words the capture left out: the shader's word addresses wrap.
            vertex_base[slot] = static_cast<u32>(placed[static_cast<size_t>(m)]) - c.vertex_skip[slot];
        }
        buffer vertices = dummy_vertices, constants;
        if (words) {
            if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vertices))
                return fail("xenos renderer: a draw's vertex buffer could not be made");
            made.buffers.push_back(vertices);
            for (size_t m = 0; m < placed.size(); ++m)
                if (placed[m] >= 0)
                    std::memcpy(static_cast<u8 *>(vertices.mapped) + 4 * static_cast<size_t>(placed[m]), c.memory[m].bytes.data(),
                                c.memory[m].bytes.size() & ~size_t{3});
            vmaFlushAllocation(vk->allocator, vertices.allocation, 0, VK_WHOLE_SIZE);
        }
        if (!make_buffer(CONSTANT_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, constants))
            return fail("xenos renderer: a draw's constants buffer could not be made");
        made.buffers.push_back(constants);
        auto *k = static_cast<u8 *>(constants.mapped);
        std::memcpy(k, c.alu.data(), ALU_BYTES);
        std::memcpy(k + FETCH_AT, c.fetch.data(), 192 * 4);
        std::memcpy(k + VERTEX_BASE_AT, vertex_base.data(), 96 * 4);
        std::memcpy(k + TEXTURE_BINDING_AT, textures[n].binding.data(), 32 * 4);
        const u32 alpha[2] = {c.reg(CTX::RB_COLORCONTROL) & 0xf, c.reg(CTX::RB_ALPHA_REF)};
        std::memcpy(k + ALPHA_AT, alpha, sizeof alpha);
        vmaFlushAllocation(vk->allocator, constants.allocation, 0, VK_WHOLE_SIZE);

        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return fail("xenos renderer: a draw's descriptor set");
        const VkDescriptorBufferInfo vertex_info{vertices.handle, 0, VK_WHOLE_SIZE}, constant_info{constants.handle, 0, CONSTANT_BYTES};
        VkWriteDescriptorSet writes[3]{};
        for (auto &w : writes) {
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
        }
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].pBufferInfo = &vertex_info;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &constant_info;
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = TEXTURE_BINDINGS;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo = textures[n].images.data();
        vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

        {
            // The pixels it may write (the window scissor, moved by the window offset unless its bit
            // 31 says not), brought up to date from the targets that last wrote those tiles of EDRAM.
            const u32 off = c.reg(CTX::PA_SC_WINDOW_OFFSET), tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
            const i32 ox = (tl >> 31) ? 0 : signed15(off), oy = (tl >> 31) ? 0 : signed15(off >> 16);
            const i32 sx0 = static_cast<i32>(tl & 0x7fff) + ox, sy0 = static_cast<i32>((tl >> 16) & 0x7fff) + oy;
            const i32 sx1 = static_cast<i32>(br & 0x7fff) + ox, sy1 = static_cast<i32>((br >> 16) & 0x7fff) + oy;
            const auto end_pass = [&] {
                if (current) {
                    vkCmdEndRenderPass(cb);
                    current = VK_NULL_HANDLE;
                }
            };
            // A draw that writes no colour (a Z pass) leaves the colour target's tiles to whoever
            // wrote them last: its target may share EDRAM with the depth.
            if (c.reg(CTX::RB_COLOR_MASK) & 0xf) edram_sync(cb, *t, sx0, sy0, sx1, sy1, end_pass);
            edram_sync(cb, *zt, sx0, sy0, sx1, sy1, end_pass);
        }
        VkExtent2D extent{};
        const VkFramebuffer fb = framebuffer_for(*t, *zt, extent, error);
        if (!fb) return fail("xenos renderer: a framebuffer");
        if (current != fb) {
            if (current) vkCmdEndRenderPass(cb);
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = pass_for(t->img.format, t->msaa);
            rbi.framebuffer = fb;
            rbi.renderArea = {{0, 0}, extent};
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            current = fb;
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        // The window transform's inputs (xenos.vert's main).
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const float wx = static_cast<float>(signed15(offset)), wy = static_cast<float>(signed15(offset >> 16));
        push_block push{};
        push.target[0] = static_cast<float>(extent.width);
        push.target[1] = static_cast<float>(extent.height);
        push.target[2] = wx;
        push.target[3] = wy;
        for (u32 i = 0; i < 3; ++i) {
            push.scale[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i));
            push.offset[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i + 1));
        }
        push.control[0] = c.reg(CTX::PA_CL_VTE_CNTL);
        push.control[1] = ((c.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0u : 1u) | ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16 & 1) ? 2u : 0u);
        const bool rectangles = (c.initiator & 0x3f) == 8;
        push.control[2] = rectangles ? 1u : 0u;
        push.control[3] = c.reg(CTX::VGT_INDX_OFFSET);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
        // RB_STENCILREFMASK: the reference 0-7, the compare mask 8-15, the write mask 16-23.
        const u32 stencil = c.reg(CTX::RB_STENCILREFMASK);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, stencil & 0xff);
        vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, (stencil >> 8) & 0xff);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, (stencil >> 16) & 0xff);
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        // The window scissor, moved by the window offset unless its bit 31 says not.
        const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
        i32 x0 = static_cast<i32>(tl & 0x7fff), y0 = static_cast<i32>((tl >> 16) & 0x7fff);
        i32 x1 = static_cast<i32>(br & 0x7fff), y1 = static_cast<i32>((br >> 16) & 0x7fff);
        if (!(tl >> 31)) {
            x0 += static_cast<i32>(wx);
            x1 += static_cast<i32>(wx);
            y0 += static_cast<i32>(wy);
            y1 += static_cast<i32>(wy);
        }
        x0 = std::clamp(x0, 0, static_cast<i32>(extent.width));
        x1 = std::clamp(x1, x0, static_cast<i32>(extent.width));
        y0 = std::clamp(y0, 0, static_cast<i32>(extent.height));
        y1 = std::clamp(y1, y0, static_cast<i32>(extent.height));
        const VkRect2D scissor{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
        vkCmdSetScissor(cb, 0, 1, &scissor);
        const u32 count = c.initiator >> 16;
        // A quad list (13, Xenia's kQuadList) is drawn as two triangles a quad, 0 1 2 and 0 2 3, by
        // indices made here (the capture took whole quads only).
        const bool quads = (c.initiator & 0x3f) == 13;
        const auto quad_indices = [&](const u32 *from, u32 n) -> bool {
            buffer expanded;
            if (!make_buffer(VkDeviceSize{n / 4 * 6} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, expanded)) return false;
            made.buffers.push_back(expanded);
            auto *to = static_cast<u32 *>(expanded.mapped);
            static constexpr u32 corner[6] = {0, 1, 2, 0, 2, 3};
            for (u32 q = 0; q < n / 4; ++q)
                for (u32 k = 0; k < 6; ++k) to[6 * q + k] = from ? from[4 * q + corner[k]] : 4 * q + corner[k];
            vmaFlushAllocation(vk->allocator, expanded.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, expanded.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, n / 4 * 6, 1, 0, 0, 0);
            return true;
        };
        if (c.indices >= 0) {
            // Indices from memory, swapped as VGT_DMA_SIZE says, 24 bits used; VGT_INDX_OFFSET is
            // added in xenos.vert. The reset index (VGT_MULTI_PRIM_IB_RESET_INDX, compared as
            // stored) restarts the strip where enabled: Vulkan's all-ones index.
            const auto &bytes = c.memory[static_cast<size_t>(c.indices)].bytes;
            buffer indices;
            if (!make_buffer(VkDeviceSize{count} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices))
                return fail("xenos renderer: a draw's index buffer could not be made");
            made.buffers.push_back(indices);
            const bool restart = ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) != 0;
            const u32 reset = c.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
            auto *out = static_cast<u32 *>(indices.mapped);
            for (u32 i = 0; i < count; ++i) {
                u32 v = 0;
                if (c.index_32) {
                    std::memcpy(&v, bytes.data() + 4 * i, 4);
                    v = gpu_swap(v, c.index_endian);
                } else {
                    // A 16-bit index is half of the 32-bit word the swap applies to (8-in-32 moves
                    // the halves too): the low half after the swap is the first.
                    u32 w = 0;
                    std::memcpy(&w, bytes.data() + 4 * (i / 2), std::min<size_t>(4, bytes.size() - 4 * (i / 2)));
                    w = gpu_swap(w, c.index_endian);
                    v = (i & 1) ? w >> 16 : w & 0xffff;
                }
                v &= 0xffffff;
                out[i] = restart && v == reset ? 0xffffffffu : v;
            }
            if (quads) {
                if (!quad_indices(out, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
                continue;
            }
            vmaFlushAllocation(vk->allocator, indices.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, indices.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        } else if (quads) {
            if (!quad_indices(nullptr, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
        } else {
            // Generated indices: VGT_INDX_OFFSET and up (xenos.vert adds it); a rectangle's three
            // vertices drawn as six.
            vkCmdDraw(cb, rectangles ? count / 3 * 6 : count, 1, 0, 0);
        }
    }
    if (current) vkCmdEndRenderPass(cb);
    vkEndCommandBuffer(cb);
    if (times.empty) {
        const auto e0 = job_times::clock::now();
        VkSubmitInfo none{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        vkQueueSubmit(vk->queue, 1, &none, slot.fence);
        vkWaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        vkResetFences(device, 1, &slot.fence);
        times.empty_ms += job_times::ms(e0, job_times::clock::now());
    }
    const auto t2 = job_times::clock::now();
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    if (vkQueueSubmit(vk->queue, 1, &si, slot.fence) != VK_SUCCESS) {
        error = "xenos renderer: a batch's submission failed";
        release();
        for (auto &r : resolves) free_buffer(r.readback);
        return false;
    }
    const auto t3 = job_times::clock::now();
    // In flight: its resolves' destinations kept for its retirement.
    slot.used = true;
    slot.number = ++submissions;
    next_slot = (next_slot + 1) % IN_FLIGHT;
    for (auto &r : resolves) {
        auto &c = commands[r.command];
        readback b;
        b.data = r.readback;
        b.dest = std::move(c.memory[0].bytes);
        b.address = c.memory[0].address;
        b.info = c.reg(CTX::RB_COPY_DEST_INFO);
        b.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        b.rect_x = c.rect_x;
        b.rect_y = c.rect_y;
        b.rect_w = c.rect_w;
        b.rect_h = c.rect_h;
        b.traced = c.traced;
        b.is_float = ((c.reg(CTX::RB_COLOR_INFO) >> 16) & 0xf) == 0xe;
        slot.readbacks.push_back(std::move(b));
    }
    slot.kinds.clear();
    slot.traced = false;
    if (queries)
        for (const auto &c : commands) {
            slot.kinds.push_back(c.what != X::render_command::kind::resolve ? 0 : c.copy ? 1 : 2);
            slot.traced |= c.traced;
        }
    batch_done = true;
    // What the cache keeps is the command processor's choice (texture_index, drop_textures):
    // trim_textures is not used while it keeps count.
    if (times.on) {
        times.targets += job_times::ms(t0, t1);
        times.record += job_times::ms(t1, t2);
        times.gpu += job_times::ms(t2, t3);
        times.commands += commands.size();
        times.resolves += resolves.size();
        if (++times.jobs % 500 == 0) times.print();
    }
    return true;
}
#endif
