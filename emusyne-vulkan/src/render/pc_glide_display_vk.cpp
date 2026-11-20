#include "render/pc_glide_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <array>
#include <cmath>

#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

namespace {
const u32 display_vertex_spv[] = {
#include "pc_glide_display.vert.spv.inc"
};
const u32 display_fragment_spv[] = {
#include "pc_glide_display.frag.spv.inc"
};
constexpr VkDeviceSize ramp_bytes = 256 * sizeof(u32);
}

bool pc_glide_renderer::setup_display() {
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = ramp_bytes;
    buffer.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocation handle{};
    if (vmaCreateBuffer(allocator, &buffer, &allocation, &gamma_ramp_buffer,
                        &handle, nullptr) != VK_SUCCESS)
        return false;
    gamma_ramp_allocation = handle;

    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo descriptor_layout{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptor_layout.bindingCount = 2;
    descriptor_layout.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(ctx->device, &descriptor_layout, nullptr,
                                    &display_descriptor_layout) != VK_SUCCESS)
        return false;
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 1;
    pool.poolSizeCount = 2;
    pool.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(ctx->device, &pool, nullptr,
                               &display_descriptor_pool) != VK_SUCCESS)
        return false;
    VkDescriptorSetAllocateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    set.descriptorPool = display_descriptor_pool;
    set.descriptorSetCount = 1;
    set.pSetLayouts = &display_descriptor_layout;
    if (vkAllocateDescriptorSets(ctx->device, &set, &display_descriptor) != VK_SUCCESS)
        return false;
    VkDescriptorImageInfo image{
        ctx->sampler_nearest, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo ramp{gamma_ramp_buffer, 0, ramp_bytes};
    VkWriteDescriptorSet writes[2]{};
    for (u32 i = 0; i < 2; i++) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = display_descriptor;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &image;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &ramp;
    vkUpdateDescriptorSets(ctx->device, 2, writes, 0, nullptr);

    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &display_descriptor_layout;
    if (vkCreatePipelineLayout(ctx->device, &layout, nullptr,
                               &display_pipeline_layout) != VK_SUCCESS)
        return false;
    VkShaderModule vs = load_shader(display_vertex_spv, sizeof display_vertex_spv);
    VkShaderModule fs = load_shader(display_fragment_spv, sizeof display_fragment_spv);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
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
    VkPipelineMultisampleStateCreateInfo samples{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = states;
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfoKHR rendering{
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo create{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    create.pNext = &rendering;
    create.stageCount = 2;
    create.pStages = stages;
    create.pVertexInputState = &vertex_input;
    create.pInputAssemblyState = &assembly;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &samples;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = display_pipeline_layout;
    const bool ok = vs && fs &&
        vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &create, nullptr,
                                  &display_pipeline) == VK_SUCCESS;
    if (vs) vkDestroyShaderModule(ctx->device, vs, nullptr);
    if (fs) vkDestroyShaderModule(ctx->device, fs, nullptr);
    return ok;
}

void pc_glide_renderer::record_display_gamma(VkCommandBuffer command, f32 gamma) {
    gamma = std::clamp(gamma, 0.01f, 100.0f);
    display_gamma_active = gamma != 1.0f;
    if (!display_gamma_active) return;

    if (gamma != last_gamma) {
        std::array<u32, 256> ramp{};
        for (u32 value = 0; value < ramp.size(); value++)
            ramp[value] = static_cast<u32>(std::clamp(
                std::lround(255.0 * std::pow(value / 255.0, 1.0 / gamma)), 0l, 255l));
        VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = gamma_ramp_buffer;
        barrier.size = ramp_bytes;
        barrier.srcAccessMask = last_gamma ? VK_ACCESS_UNIFORM_READ_BIT : 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(command,
                             last_gamma ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                        : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             1, &barrier, 0, nullptr);
        vkCmdUpdateBuffer(command, gamma_ramp_buffer, 0, ramp_bytes, ramp.data());
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                             1, &barrier, 0, nullptr);
        last_gamma = gamma;
    }

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = display_image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.oldLayout = display_layout;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const bool first = display_layout == VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.srcAccessMask = first ? 0 : VK_ACCESS_SHADER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(command,
                         first ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                               : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkRenderingAttachmentInfoKHR attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    attachment.imageView = display_target_view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfoKHR rendering{VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
    rendering.renderArea.extent = {width, height};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    ctx->CmdBeginRendering(command, &rendering);
    const VkViewport viewport{0, 0, static_cast<f32>(width), static_cast<f32>(height), 0, 1};
    const VkRect2D scissor{{0, 0}, {width, height}};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, display_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            display_pipeline_layout, 0, 1, &display_descriptor, 0, nullptr);
    vkCmdDraw(command, 3, 1, 0, 0);
    ctx->CmdEndRendering(command);
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
    display_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

void pc_glide_renderer::teardown_display() {
    if (display_pipeline) vkDestroyPipeline(ctx->device, display_pipeline, nullptr);
    if (display_pipeline_layout) vkDestroyPipelineLayout(ctx->device, display_pipeline_layout, nullptr);
    if (display_descriptor_pool) vkDestroyDescriptorPool(ctx->device, display_descriptor_pool, nullptr);
    if (display_descriptor_layout) vkDestroyDescriptorSetLayout(ctx->device, display_descriptor_layout, nullptr);
    if (gamma_ramp_buffer)
        vmaDestroyBuffer(allocator, gamma_ramp_buffer,
                         static_cast<VmaAllocation>(gamma_ramp_allocation));
}
#endif
