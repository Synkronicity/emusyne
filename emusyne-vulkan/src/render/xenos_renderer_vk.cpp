#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>

#include "helpers/report_unmodelled.h"
#include "render/vk_context.h"
#include "system/xbox360/xenos_tiling.h"
#include "vma/vk_mem_alloc.h"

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
// xenos_ops.glsl's constants block: alu[512] vec4, fetch[192], vertex_base[96], texture_binding[32].
constexpr u32 ALU_BYTES = 512 * 16, FETCH_AT = ALU_BYTES, VERTEX_BASE_AT = FETCH_AT + 192 * 4,
              TEXTURE_BINDING_AT = VERTEX_BASE_AT + 96 * 4, CONSTANT_BYTES = TEXTURE_BINDING_AT + 32 * 4;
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

} // namespace

template struct render_worker<xenos_renderer>;

bool xenos_render_worker::start(vk_context *context) {
    if (running()) return true;
    if (!renderer.setup(context)) return false;
    launch("xenos-render");
    return true;
}

bool xenos_renderer::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max<VkDeviceSize>(size, 16);
    bi.usage = usage;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info) != VK_SUCCESS) return false;
    out.mapped = info.pMappedData;
    out.size = bi.size;
    return out.mapped != nullptr;
}

void xenos_renderer::free_buffer(buffer &b) {
    if (b.handle) vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
    b = {};
}

bool xenos_renderer::make_image(u32 width, u32 height, VkImageUsageFlags usage, image &out) {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = TARGET_FORMAT;
    ii.extent = {width, height, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = TARGET_FORMAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(device, &vi, nullptr, &out.view) == VK_SUCCESS;
}

void xenos_renderer::free_image(image &i) {
    if (i.view) vkDestroyImageView(device, i.view, nullptr);
    if (i.handle) vmaDestroyImage(vk->allocator, i.handle, i.allocation);
    i = {};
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

    VkAttachmentDescription attachment{};
    attachment.format = TARGET_FORMAT;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &attachment;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return false;

    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * MAX_COMMANDS},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEXTURE_BINDINGS * MAX_COMMANDS}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = MAX_COMMANDS;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &dpi, nullptr, &pool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = vk->cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &ai, &commands_buffer) != VK_SUCCESS) return false;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(device, &fi, nullptr, &fence) != VK_SUCCESS) return false;

    // The image every unused texture binding shows, and the buffer a draw with no vertex fetch binds.
    if (!make_image(1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, dummy_texture)) return false;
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
    vkDeviceWaitIdle(device);
    for (auto &[key, t] : targets) {
        vkDestroyFramebuffer(device, t.framebuffer, nullptr);
        free_image(t.color);
    }
    targets.clear();
    for (auto &[key, p] : pipelines) vkDestroyPipeline(device, p, nullptr);
    pipelines.clear();
    for (auto &[key, m] : modules) vkDestroyShaderModule(device, m, nullptr);
    modules.clear();
    for (auto &[key, s] : samplers) vkDestroySampler(device, s, nullptr);
    samplers.clear();
    free_image(dummy_texture);
    free_buffer(dummy_vertices);
    if (fence) vkDestroyFence(device, fence, nullptr);
    if (commands_buffer) vkFreeCommandBuffers(device, vk->cmd_pool, 1, &commands_buffer);
    if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
    if (pass) vkDestroyRenderPass(device, pass, nullptr);
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    fence = {};
    commands_buffer = {};
    pool = {};
    pass = {};
    layout = {};
    set_layout = {};
    device = {};
}

xenos_renderer::target *xenos_renderer::target_for(u32 base, u32 pitch, u32 rows, std::string &error) {
    rows = std::clamp((rows + 15) & ~15u, 16u, 16384u);
    auto found = targets.find(target_key(base, pitch));
    if (found != targets.end() && found->second.height >= rows) return &found->second;
    target made;
    made.width = pitch;
    made.height = rows;
    if (!make_image(pitch, rows, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    made.color)) {
        error = "xenos renderer: a render target's image could not be made";
        return nullptr;
    }
    VkCommandBuffer cb = vk->begin_oneshot();
    image_barrier(cb, made.color.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue zero{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, made.color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    if (found != targets.end()) {
        // Grown: the rows it had, kept.
        target &old = found->second;
        image_barrier(cb, old.color.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {old.width, old.height, 1};
        vkCmdCopyImage(cb, old.color.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made.color.handle,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        report_unmodelled("xenos renderer", "EDRAM before anything is drawn into it: zeros (no source gives its power-on contents)");
    }
    image_barrier(cb, made.color.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    vk->end_oneshot(cb);
    if (found != targets.end()) {
        vkDestroyFramebuffer(device, found->second.framebuffer, nullptr);
        free_image(found->second.color);
        targets.erase(found);
    }
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &made.color.view;
    fi.width = made.width;
    fi.height = made.height;
    fi.layers = 1;
    if (vkCreateFramebuffer(device, &fi, nullptr, &made.framebuffer) != VK_SUCCESS) {
        error = "xenos renderer: a render target's framebuffer could not be made";
        free_image(made.color);
        return nullptr;
    }
    return &(targets[target_key(base, pitch)] = made);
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
              mask = c.reg(CTX::RB_COLOR_MASK) & 0xf;
    u64 key = 0xcbf29ce484222325ull;
    for (u64 v : {reinterpret_cast<u64>(vs), reinterpret_cast<u64>(ps), u64{prim}, u64{mode}, u64{blend}, u64{mask}}) key = mix(key, v);
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = topology(prim);
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    // PA_SU_SC_MODE_CNTL: bit 0 culls front faces, bit 1 back faces; bit 2 front faces are clockwise.
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = ((mode & 1) ? VK_CULL_MODE_FRONT_BIT : 0) | ((mode & 2) ? VK_CULL_MODE_BACK_BIT : 0);
    raster.frontFace = (mode & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // RB_BLENDCONTROL0: colour source 0-4, function 5-7, destination 8-12; alpha the same from 16.
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.srcColorBlendFactor = blend_factor(blend & 0x1f);
    attachment.colorBlendOp = blend_op((blend >> 5) & 7);
    attachment.dstColorBlendFactor = blend_factor((blend >> 8) & 0x1f);
    attachment.srcAlphaBlendFactor = blend_factor((blend >> 16) & 0x1f);
    attachment.alphaBlendOp = blend_op((blend >> 21) & 7);
    attachment.dstAlphaBlendFactor = blend_factor((blend >> 24) & 0x1f);
    attachment.blendEnable = (blend & 0x1fff1fff) != 0x00010001;
    attachment.colorWriteMask = mask;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1;
    blending.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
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
    gi.pDynamicState = &dynamic;
    gi.layout = layout;
    gi.renderPass = pass;
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &p) != VK_SUCCESS) {
        error = "xenos renderer: a draw's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    return pipelines[key] = p;
}

VkSampler xenos_renderer::sampler(const u32 *fetch) {
    // Clamps (dword 0, bits 10-12 x, 13-15 y) and filters (dword 3, bits 19-20 magnification,
    // 21-22 minification): the capture refused the rest.
    const u32 key = ((fetch[0] >> 10) & 0x3f) | (((fetch[3] >> 19) & 0xf) << 6);
    if (const auto found = samplers.find(key); found != samplers.end()) return found->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = ((fetch[3] >> 19) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = ((fetch[3] >> 21) & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address_mode((fetch[0] >> 10) & 7);
    si.addressModeV = address_mode((fetch[0] >> 13) & 7);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    VkSampler s{};
    vkCreateSampler(device, &si, nullptr, &s);
    return samplers[key] = s;
}

bool xenos_renderer::draw(std::vector<X::render_command> &commands, std::vector<X::ram_store> &stores, std::string &error) {
    stores.clear();
    if (commands.size() > MAX_COMMANDS) {
        error = "xenos renderer: a batch of more commands than a batch holds";
        return false;
    }
    const auto target_of = [&](const X::render_command &c, target *&t) {
        const u32 base = c.reg(CTX::RB_COLOR_INFO) & 0xfff, pitch = c.reg(CTX::RB_SURFACE_INFO) & 0x3fff;
        u32 rows = c.rect_y + c.rect_h;
        if (c.what == X::render_command::kind::draw) rows = (c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff;
        t = target_for(base, pitch, rows, error);
        return t != nullptr;
    };
    // The render targets first: making or growing one waits on its own submission.
    for (const auto &c : commands) {
        target *t = nullptr;
        if (!target_of(c, t)) return false;
    }

    batch_resources made;
    const auto release = [&] {
        for (auto &b : made.buffers) free_buffer(b);
        for (auto &i : made.images) free_image(i);
    };
    vkResetDescriptorPool(device, pool, 0);
    vkResetCommandBuffer(commands_buffer, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(commands_buffer, &bi);
    VkCommandBuffer cb = commands_buffer;

    // Textures: each draw's, untiled into an image before the passes.
    struct bound_textures {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images{};
        std::array<u32, 32> binding{};
    };
    std::vector<bound_textures> textures(commands.size());
    VkSampler dummy_sampler = vk->sampler_nearest;
    for (size_t n = 0; n < commands.size(); ++n) {
        auto &bound = textures[n];
        bound.images.fill({dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        const auto &c = commands[n];
        if (c.what != X::render_command::kind::draw) continue;
        u32 used = 0;
        for (u32 slot = 0; slot < 32; ++slot) {
            if (c.textures[slot] < 0) continue;
            if (used == TEXTURE_BINDINGS) {
                error = "xenos renderer: a draw reads more than 16 textures";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            const u32 *f = &c.fetch[6 * slot];
            const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
            const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32, width = (f[2] & 0x1fff) + 1, height = ((f[2] >> 13) & 0x1fff) + 1;
            const u32 endian = (f[1] >> 6) & 3;
            const bool tiled = f[0] >> 31;
            image img;
            buffer staging;
            if (!make_image(width, height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, img) ||
                !make_buffer(VkDeviceSize{width} * height * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging)) {
                error = "xenos renderer: a texture's image could not be made";
                made.images.push_back(img);
                made.buffers.push_back(staging);
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            made.images.push_back(img);
            made.buffers.push_back(staging);
            // 8:8:8:8, x in the low byte of the word the GPU reads (after the constant's swap): the
            // image's R8G8B8A8 bytes in memory order.
            auto *out = static_cast<u32 *>(staging.mapped);
            for (u32 y = 0; y < height; ++y)
                for (u32 x = 0; x < width; ++x) {
                    const u32 at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : y * pitch + x);
                    u32 word = 0;
                    if (at + 4 <= bytes.size()) std::memcpy(&word, bytes.data() + at, 4);
                    out[y * width + x] = gpu_swap(word, endian);
                }
            vmaFlushAllocation(vk->allocator, staging.allocation, 0, VK_WHOLE_SIZE);
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {width, height, 1};
            vkCmdCopyBufferToImage(cb, staging.handle, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            bound.images[used] = {sampler(f), img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            bound.binding[slot] = used++;
        }
    }

    struct pending_resolve {
        size_t command{};
        buffer readback;
    };
    std::vector<pending_resolve> resolves;
    target *current = nullptr;
    const auto fail = [&](const char *what) {
        if (error.empty()) error = what;
        if (current) vkCmdEndRenderPass(cb);
        vkEndCommandBuffer(cb);
        release();
        for (auto &r : resolves) free_buffer(r.readback);
        return false;
    };
    for (size_t n = 0; n < commands.size(); ++n) {
        const auto &c = commands[n];
        target *t = nullptr;
        if (!target_of(c, t)) return fail("xenos renderer: a render target");
        if (c.what == X::render_command::kind::resolve) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = nullptr;
            }
            pending_resolve r{n, {}};
            if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, r.readback))
                return fail("xenos renderer: a resolve's readback buffer could not be made");
            image_barrier(cb, t->color.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageOffset = {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
            copy.imageExtent = {c.rect_w, c.rect_h, 1};
            vkCmdCopyImageToBuffer(cb, t->color.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
            image_barrier(cb, t->color.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            resolves.push_back(r);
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
            vertex_base[slot] = static_cast<u32>(placed[static_cast<size_t>(m)]);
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
        vmaFlushAllocation(vk->allocator, constants.allocation, 0, VK_WHOLE_SIZE);

        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = pool;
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

        if (current != t) {
            if (current) vkCmdEndRenderPass(cb);
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = pass;
            rbi.framebuffer = t->framebuffer;
            rbi.renderArea = {{0, 0}, {t->width, t->height}};
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            current = t;
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        // The window transform's inputs (xenos.vert's main).
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const float wx = static_cast<float>(signed15(offset)), wy = static_cast<float>(signed15(offset >> 16));
        push_block push{};
        push.target[0] = static_cast<float>(t->width);
        push.target[1] = static_cast<float>(t->height);
        push.target[2] = wx;
        push.target[3] = wy;
        for (u32 i = 0; i < 3; ++i) {
            push.scale[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i));
            push.offset[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i + 1));
        }
        push.control[0] = c.reg(CTX::PA_CL_VTE_CNTL);
        push.control[1] = ((c.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0u : 1u) | ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16 & 1) ? 2u : 0u);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(t->width), static_cast<float>(t->height), 0.0f, 1.0f};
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
        x0 = std::clamp(x0, 0, static_cast<i32>(t->width));
        x1 = std::clamp(x1, x0, static_cast<i32>(t->width));
        y0 = std::clamp(y0, 0, static_cast<i32>(t->height));
        y1 = std::clamp(y1, y0, static_cast<i32>(t->height));
        const VkRect2D scissor{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
        vkCmdSetScissor(cb, 0, 1, &scissor);
        // Generated indices: VGT_INDX_OFFSET and up (gl_VertexIndex counts from firstVertex).
        vkCmdDraw(cb, c.initiator >> 16, 1, c.reg(CTX::VGT_INDX_OFFSET), 0);
    }
    if (current) vkCmdEndRenderPass(cb);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    const bool submitted = vkQueueSubmit(vk->queue, 1, &si, fence) == VK_SUCCESS &&
                           vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    vkResetFences(device, 1, &fence);
    ++submissions;
    if (!submitted) {
        error = "xenos renderer: a batch's submission failed";
        release();
        for (auto &r : resolves) free_buffer(r.readback);
        return false;
    }

    // The resolves into their destinations' layout: tiled, the rectangle at the origin.
    for (auto &r : resolves) {
        auto &c = commands[r.command];
        vmaInvalidateAllocation(vk->allocator, r.readback.allocation, 0, VK_WHOLE_SIZE);
        const u32 info = c.reg(CTX::RB_COPY_DEST_INFO), pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        const bool swap_red_blue = (info >> 24) & 1;
        auto &dest = c.memory[0];
        const auto *pixels = static_cast<const u32 *>(r.readback.mapped);
        for (u32 y = 0; y < c.rect_h; ++y)
            for (u32 x = 0; x < c.rect_w; ++x) {
                u32 v = pixels[y * c.rect_w + x];
                if (swap_red_blue) v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
                v = gpu_swap(v, info & 7);
                const size_t at = 4 * size_t{X::tiled_offset_2d(x, y, pitch, 2)};
                if (at + 4 <= dest.bytes.size()) std::memcpy(dest.bytes.data() + at, &v, 4);
            }
        stores.push_back({dest.address, std::move(dest.bytes)});
        free_buffer(r.readback);
    }
    release();
    return true;
}
#endif
