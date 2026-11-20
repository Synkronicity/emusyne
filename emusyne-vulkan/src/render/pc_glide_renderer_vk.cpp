#include "render/pc_glide_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

namespace {

#ifdef PC_GLIDE_TEXTURE_PROFILE
struct glide_texture_renderer_profile {
    u64 texture_lookups{}, texture_hits{}, texture_misses{};
    u64 upload_bytes{}, sampler_hits{}, sampler_misses{};
    u64 descriptor_hits{}, descriptor_misses{};

    ~glide_texture_renderer_profile() {
        fprintf(stderr,
                "[glide-tex-profile/renderer] texture=%llu hit=%llu miss=%llu "
                "upload=%lluB sampler=%llu/%llu descriptor=%llu/%llu\n",
                static_cast<unsigned long long>(texture_lookups),
                static_cast<unsigned long long>(texture_hits),
                static_cast<unsigned long long>(texture_misses),
                static_cast<unsigned long long>(upload_bytes),
                static_cast<unsigned long long>(sampler_hits),
                static_cast<unsigned long long>(sampler_misses),
                static_cast<unsigned long long>(descriptor_hits),
                static_cast<unsigned long long>(descriptor_misses));
    }
};

static glide_texture_renderer_profile glide_tex_profile{};
#endif

struct fragment_state {
    u32 textured{};
    f32 inverse_width{}, inverse_height{};
    u32 texture_rgb_combine{}, texture_alpha_combine{};
    u32 color_function{}, color_factor{}, color_local{}, color_other{}, color_invert{};
    u32 alpha_function{}, alpha_factor{}, alpha_local{}, alpha_other{}, alpha_invert{};
    u32 alpha_test_function{};
    f32 alpha_reference{};
    f32 constant_r{}, constant_g{}, constant_b{}, constant_a{};
    u32 fog_mode{};
    f32 fog_r{}, fog_g{}, fog_b{};
    u32 chromakey_mode{}, chromakey_value{};
    u32 depth_mode{};
    f32 depth_bias{};
};
static_assert(sizeof(fragment_state) == 116);

const u32 glide_vertex_spv[] = {
#include "pc_glide.vert.spv.inc"
};
const u32 glide_fragment_spv[] = {
#include "pc_glide.frag.spv.inc"
};

void image_barrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout before, VkImageLayout after, VkPipelineStageFlags source_stage,
                   VkPipelineStageFlags destination_stage, VkAccessFlags source_access,
                   VkAccessFlags destination_access, u32 mip_levels = 1) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = before;
    barrier.newLayout = after;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, mip_levels, 0, 1};
    barrier.srcAccessMask = source_access;
    barrier.dstAccessMask = destination_access;
    vkCmdPipelineBarrier(command, source_stage, destination_stage, 0, 0, nullptr, 0, nullptr,
                         1, &barrier);
}

f32 component(u32 color, u32 shift) {
    return static_cast<f32>((color >> shift) & 0xFF) / 255.0f;
}

u64 texture_sampling_key(const PC::glide_texture &texture,
                         const PC::glide_render_state &state) {
    u32 bias = 0;
    std::memcpy(&bias, &state.texture_lod_bias, sizeof bias);
    u64 key = state.texture_clamp_s & 3;
    key |= static_cast<u64>(state.texture_clamp_t & 3) << 2;
    key |= static_cast<u64>(state.texture_min_filter & 1) << 4;
    key |= static_cast<u64>(state.texture_mag_filter & 1) << 5;
    key |= static_cast<u64>(state.texture_mipmap_mode & 3) << 6;
    key |= static_cast<u64>(state.texture_lod_blend & 1) << 8;
    key |= static_cast<u64>(bias) << 16;
    return key;
}

VkCompareOp compare_operation(u32 function, bool reverse) {
    static constexpr VkCompareOp operations[] = {
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
        VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
        VK_COMPARE_OP_ALWAYS,
    };
    static constexpr VkCompareOp reversed[] = {
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_EQUAL,
        VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_LESS,
        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
        VK_COMPARE_OP_ALWAYS,
    };
    return (reverse ? reversed : operations)[std::min(function, 7u)];
}

VkBlendFactor blend_factor(u32 factor, bool source) {
    switch (factor) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 2: return source ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
        case 3: return VK_BLEND_FACTOR_DST_ALPHA;
        case 4: return VK_BLEND_FACTOR_ONE;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 6:
            return source ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR
                          : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 7: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 15: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

bool same_render_state(const PC::glide_render_state &a,
                       const PC::glide_render_state &b) {
    return a.constant_color == b.constant_color &&
           std::memcmp(a.color_combine, b.color_combine, sizeof a.color_combine) == 0 &&
           std::memcmp(a.alpha_combine, b.alpha_combine, sizeof a.alpha_combine) == 0 &&
           std::memcmp(a.alpha_blend, b.alpha_blend, sizeof a.alpha_blend) == 0 &&
           a.texture_combine == b.texture_combine &&
           a.clip_x0 == b.clip_x0 && a.clip_y0 == b.clip_y0 &&
           a.clip_x1 == b.clip_x1 && a.clip_y1 == b.clip_y1 &&
           a.depth_mode == b.depth_mode && a.depth_function == b.depth_function &&
           a.depth_bias == b.depth_bias && a.cull_mode == b.cull_mode &&
           a.alpha_function == b.alpha_function &&
           a.chromakey_mode == b.chromakey_mode &&
           a.chromakey_value == b.chromakey_value &&
           a.fog_mode == b.fog_mode && a.fog_color == b.fog_color &&
           a.fog_table == b.fog_table &&
           a.alpha_reference == b.alpha_reference &&
           a.color_rgb == b.color_rgb && a.color_alpha == b.color_alpha &&
           a.depth_write == b.depth_write;
}

f32 fog_table_factor(const PC::glide_render_state &state,
                       const PC::glide_vertex &vertex) {
    switch (state.fog_mode & 3) {
        case 1:
            return std::isfinite(vertex.a)
                       ? std::clamp(vertex.a / 255.0f, 0.0f, 1.0f) : 0.0f;
        case 2: {
            if (!(vertex.oow > 0.0f) || !std::isfinite(vertex.oow))
                return static_cast<f32>(state.fog_table.back()) / 255.0f;
            const f64 w = 1.0 / vertex.oow;
            f64 lower_w = 1.0;
            for (u32 index = 1; index < state.fog_table.size(); index++) {
                const f64 upper_w =
                    std::ldexp(1.0, 3 + static_cast<i32>(index >> 2)) /
                    static_cast<f64>(8 - (index & 3));
                if (w <= upper_w) {
                    const f64 position =
                        std::clamp((w - lower_w) / (upper_w - lower_w), 0.0, 1.0);
                    const f64 lower = state.fog_table[index - 1];
                    const f64 upper = state.fog_table[index];
                    return static_cast<f32>((lower + (upper - lower) * position) / 255.0);
                }
                lower_w = upper_w;
            }
            return static_cast<f32>(state.fog_table.back()) / 255.0f;
        }
        case 3:
            return std::clamp(vertex.ooz / 65535.0f, 0.0f, 1.0f);
        default:
            return 0.0f;
    }
}

} // namespace

VkCommandBuffer pc_glide_renderer::begin_command() {
    VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocation.commandPool = command_pool;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = 1;
    VkCommandBuffer command{};
    vkAllocateCommandBuffers(ctx->device, &allocation, &command);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    return command;
}

void pc_glide_renderer::submit_and_wait(VkCommandBuffer command) {
    submissions++;
    vkEndCommandBuffer(command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    vkCreateFence(ctx->device, &fence_info, nullptr, &fence);
    vkQueueSubmit(ctx->queue, 1, &submit, fence);
    if (collect_gpu_timing) {
        const auto start = std::chrono::steady_clock::now();
        vkWaitForFences(ctx->device, 1, &fence, VK_TRUE, UINT64_MAX);
        gpu_wait_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start) .count());
    } else {
        vkWaitForFences(ctx->device, 1, &fence, VK_TRUE, UINT64_MAX);
    }
    vkDestroyFence(ctx->device, fence, nullptr);
    vkFreeCommandBuffers(ctx->device, command_pool, 1, &command);
}

VkShaderModule pc_glide_renderer::load_shader(const u32 *code, size_t bytes) {
    VkShaderModuleCreateInfo create{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    create.codeSize = bytes;
    create.pCode = code;
    VkShaderModule shader{};
    if (vkCreateShaderModule(ctx->device, &create, nullptr, &shader) != VK_SUCCESS)
        std::fprintf(stderr, "\npc_glide_renderer: shader module creation failed");
    return shader;
}

VkImageView pc_glide_renderer::make_view(VkImage image, VkFormat format,
                                         VkImageAspectFlags aspect,
                                         bool opaque_alpha, u32 mip_levels) {
    VkImageViewCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    create.image = image;
    create.viewType = VK_IMAGE_VIEW_TYPE_2D;
    create.format = format;
    if (opaque_alpha) {
        create.components.a = VK_COMPONENT_SWIZZLE_ONE;
        if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
            create.components.r = VK_COMPONENT_SWIZZLE_R;
            create.components.g = VK_COMPONENT_SWIZZLE_R;
            create.components.b = VK_COMPONENT_SWIZZLE_R;
        }
    }
    create.subresourceRange = {aspect, 0, mip_levels, 0, 1};
    VkImageView view{};
    vkCreateImageView(ctx->device, &create, nullptr, &view);
    return view;
}

bool pc_glide_renderer::allocate_targets() {
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.extent = {width, height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;

    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocation handle{};
    if (vmaCreateImage(allocator, &image, &allocation, &color_image, &handle, nullptr) !=
        VK_SUCCESS)
        return false;
    color_allocation = handle;
    color_view = make_view(color_image, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
    color_display_view = make_view(
        color_image, image.format, VK_IMAGE_ASPECT_COLOR_BIT, true);

    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vmaCreateImage(allocator, &image, &allocation, &display_image, &handle, nullptr) !=
        VK_SUCCESS)
        return false;
    display_allocation = handle;
    display_target_view = make_view(display_image, image.format, VK_IMAGE_ASPECT_COLOR_BIT);
    display_view = make_view(
        display_image, image.format, VK_IMAGE_ASPECT_COLOR_BIT, true);

    image.format = VK_FORMAT_D32_SFLOAT;
    image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vmaCreateImage(allocator, &image, &allocation, &depth_image, &handle, nullptr) !=
        VK_SUCCESS)
        return false;
    depth_allocation = handle;
    depth_view = make_view(depth_image, image.format, VK_IMAGE_ASPECT_DEPTH_BIT);
    depth_display_view = make_view(
        depth_image, image.format, VK_IMAGE_ASPECT_DEPTH_BIT, true);
    return true;
}

bool pc_glide_renderer::setup(vk_context *context, u32 in_width, u32 in_height) {
    ctx = context;
    width = in_width;
    height = in_height;
    if (!ctx) return false;

    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = ctx->queue_family;
    if (vkCreateCommandPool(ctx->device, &pool, nullptr, &command_pool) != VK_SUCCESS)
        return false;

    VmaAllocatorCreateInfo allocator_info{};
    allocator_info.instance = ctx->instance;
    allocator_info.physicalDevice = ctx->phys;
    allocator_info.device = ctx->device;
    allocator_info.vulkanApiVersion = VK_API_VERSION_1_2;
    if (vmaCreateAllocator(&allocator_info, &allocator) != VK_SUCCESS || !allocate_targets())
        return false;

    vertex_shader = load_shader(glide_vertex_spv, sizeof glide_vertex_spv);
    fragment_shader = load_shader(glide_fragment_spv, sizeof glide_fragment_spv);

    VkDescriptorSetLayoutBinding texture_binding{
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo texture_layout_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    texture_layout_info.bindingCount = 1;
    texture_layout_info.pBindings = &texture_binding;
    if (vkCreateDescriptorSetLayout(ctx->device, &texture_layout_info, nullptr,
                                    &texture_layout) != VK_SUCCESS)
        return false;
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048};
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_info.maxSets = 2048;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &pool_size;
    if (vkCreateDescriptorPool(ctx->device, &pool_info, nullptr, &descriptor_pool) != VK_SUCCESS)
        return false;

    VkPushConstantRange push_range{
        VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(fragment_state)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &texture_layout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push_range;
    if (vkCreatePipelineLayout(ctx->device, &layout, nullptr, &pipeline_layout) != VK_SUCCESS)
        return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex_shader;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment_shader;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{0, sizeof(vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[5] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 4},
        {2, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 8},
        {3, 0, VK_FORMAT_R32_SFLOAT, sizeof(f32) * 11},
        {4, 0, VK_FORMAT_R32_SFLOAT, sizeof(f32) * 12},
    };
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = 5;
    vertex_input.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    VkDynamicState dynamic_states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfoKHR rendering{
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2;
    create.pStages = stages;
    create.pVertexInputState = &vertex_input;
    create.pInputAssemblyState = &assembly;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &multisample;
    create.pDepthStencilState = &depth;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = pipeline_layout;
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &create, nullptr, &pipeline) !=
        VK_SUCCESS)
        return false;

    if (!setup_display()) return false;

    white_texture = std::make_shared<PC::glide_texture>();
    white_texture->id = 0;
    white_texture->width = white_texture->height = 1;
    white_texture->rgba.push_back(0xFFFFFFFF);
    white_texture->content_hash = 0xFF'FF'FF'FFull;
    initialized = true;
    return true;
}

VkPipeline pc_glide_renderer::get_pipeline(const PC::glide_render_state &state) {
    u64 key = state.depth_mode & 7;
    key |= static_cast<u64>(state.depth_write) << 3;
    key |= static_cast<u64>(state.depth_function & 7) << 4;
    key |= static_cast<u64>(state.cull_mode & 3) << 7;
    for (u32 index = 0; index < 4; index++)
        key |= static_cast<u64>(state.alpha_blend[index] & 15) << (9 + index * 4);
    key |= static_cast<u64>(state.color_rgb) << 25;
    key |= static_cast<u64>(state.color_alpha) << 26;
    if (auto found = pipelines.find(key); found != pipelines.end())
        return found->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex_shader;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment_shader;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{0, sizeof(vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[5] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 4},
        {2, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 8},
        {3, 0, VK_FORMAT_R32_SFLOAT, sizeof(f32) * 11},
        {4, 0, VK_FORMAT_R32_SFLOAT, sizeof(f32) * 12},
    };
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = 5;
    vertex_input.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.cullMode = state.cull_mode == 1 ? VK_CULL_MODE_BACK_BIT
                      : state.cull_mode == 2             ? VK_CULL_MODE_FRONT_BIT
                                             : VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = state.depth_mode != 0;
    depth.depthWriteEnable = state.depth_write;
    const bool w_buffer = state.depth_mode == 2 || state.depth_mode == 4;
    depth.depthCompareOp = compare_operation(state.depth_function, w_buffer);

    const bool standard_blend =
        state.alpha_blend[0] == 4 && state.alpha_blend[1] == 0 &&
        state.alpha_blend[2] == 4 && state.alpha_blend[3] == 0;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = !standard_blend;
    attachment.srcColorBlendFactor = blend_factor(state.alpha_blend[0], true);
    attachment.dstColorBlendFactor = blend_factor(state.alpha_blend[1], false);
    attachment.colorBlendOp = VK_BLEND_OP_ADD;
    attachment.srcAlphaBlendFactor = blend_factor(state.alpha_blend[2], true);
    attachment.dstAlphaBlendFactor = blend_factor(state.alpha_blend[3], false);
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    if (state.color_rgb)
        attachment.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT |
                                     VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT;
    if (state.color_alpha)
        attachment.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;

    VkDynamicState dynamic_states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfoKHR rendering{
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2;
    create.pStages = stages;
    create.pVertexInputState = &vertex_input;
    create.pInputAssemblyState = &assembly;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &multisample;
    create.pDepthStencilState = &depth;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = pipeline_layout;
    VkPipeline created{};
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &create, nullptr,
                                  &created) != VK_SUCCESS)
        return pipeline;
    pipelines.emplace(key, created);
    return created;
}

void pc_glide_renderer::ensure_vertex_buffer(u32 bytes) {
    if (vertex_buffer && vertex_capacity >= bytes) return;
    if (vertex_buffer) {
        vmaDestroyBuffer(allocator, vertex_buffer,
                         static_cast<VmaAllocation>(vertex_allocation));
        vertex_buffer = nullptr;
    }
    u32 capacity = 64 * 1024;
    while (capacity < bytes) capacity <<= 1;
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = capacity;
    buffer.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO;
    allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                       VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation handle{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer, &allocation, &vertex_buffer, &handle, &info) !=
        VK_SUCCESS)
        return;
    vertex_allocation = handle;
    vertex_map = info.pMappedData;
    vertex_capacity = capacity;
}

#include "pc_glide_renderer/textures.inc"

#include "pc_glide_renderer/draw.inc"

#include "pc_glide_renderer/framebuffer.inc"

void pc_glide_renderer::teardown() {
    if (!ctx) return;
    vkDeviceWaitIdle(ctx->device);
    for (auto &[key, texture] : textures) destroy_texture(texture);
    textures.clear();
    for (auto &[key, sampler] : samplers)
        vkDestroySampler(ctx->device, sampler, nullptr);
    samplers.clear();
    if (descriptor_pool) vkDestroyDescriptorPool(ctx->device, descriptor_pool, nullptr);
    descriptor_pool = nullptr;
    white_texture.reset();
    if (vertex_buffer)
        vmaDestroyBuffer(allocator, vertex_buffer,
                         static_cast<VmaAllocation>(vertex_allocation));
    teardown_display();
    if (pipeline) vkDestroyPipeline(ctx->device, pipeline, nullptr);
    for (auto &[key, cached_pipeline] : pipelines)
        vkDestroyPipeline(ctx->device, cached_pipeline, nullptr);
    pipelines.clear();
    if (pipeline_layout) vkDestroyPipelineLayout(ctx->device, pipeline_layout, nullptr);
    if (texture_layout) vkDestroyDescriptorSetLayout(ctx->device, texture_layout, nullptr);
    if (vertex_shader) vkDestroyShaderModule(ctx->device, vertex_shader, nullptr);
    if (fragment_shader) vkDestroyShaderModule(ctx->device, fragment_shader, nullptr);
    if (display_view) vkDestroyImageView(ctx->device, display_view, nullptr);
    if (color_view) vkDestroyImageView(ctx->device, color_view, nullptr);
    if (color_display_view) vkDestroyImageView(ctx->device, color_display_view, nullptr);
    if (display_target_view) vkDestroyImageView(ctx->device, display_target_view, nullptr);
    if (depth_display_view) vkDestroyImageView(ctx->device, depth_display_view, nullptr);
    if (depth_view) vkDestroyImageView(ctx->device, depth_view, nullptr);
    if (color_image)
        vmaDestroyImage(allocator, color_image, static_cast<VmaAllocation>(color_allocation));
    if (display_image)
        vmaDestroyImage(allocator, display_image,
                        static_cast<VmaAllocation>(display_allocation));
    if (depth_image)
        vmaDestroyImage(allocator, depth_image, static_cast<VmaAllocation>(depth_allocation));
    if (command_pool) vkDestroyCommandPool(ctx->device, command_pool, nullptr);
    if (allocator) vmaDestroyAllocator(allocator);
    *this = {};
}
#endif
