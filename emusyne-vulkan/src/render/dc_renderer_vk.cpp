#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
namespace {

const u32 snap_vs_spv[] = {
#include "dc_snap.vert.spv.inc"
};
const u32 snap_fs_spv[] = {
#include "dc_snap.frag.spv.inc"
};
const u32 modvol_fs_spv[] = {
#include "dc_modvol.frag.spv.inc"
};
const u32 modshadow_fs_spv[] = {
#include "dc_modshadow.frag.spv.inc"
};
const u32 resolve_vs_spv[] = {
#include "dc_resolve.vert.spv.inc"
};
const u32 resolve_fs_spv[] = {
#include "dc_resolve.frag.spv.inc"
};
const u32 snap_oit_fs_spv[] = {
#include "dc_snap_oit.frag.spv.inc"
};
const u32 snap_oit_nolock_fs_spv[] = {
#include "dc_snap_oit_nolock.frag.spv.inc"
};
const u32 oit_resolve_fs_spv[] = {
#include "dc_oit_resolve.frag.spv.inc"
};

} // namespace


VkCommandBuffer dc_renderer::begin_cmd() {
    VkCommandBufferAllocateInfo alloc_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc_info.commandPool = cmd_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    vkAllocateCommandBuffers(ctx->device, &alloc_info, &cmd);
    VkCommandBufferBeginInfo begin_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin_info);
    return cmd;
}

void dc_renderer::submit_wait(VkCommandBuffer cmd) {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_submits++;
#endif
    wait_frame();
    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit_info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    vkCreateFence(ctx->device, &fence_info, nullptr, &fence);
    vkQueueSubmit(ctx->queue, 1, &submit_info, fence);
    {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
        auto wait_start = std::chrono::steady_clock::now();
#endif
        vkWaitForFences(ctx->device, 1, &fence, VK_TRUE, UINT64_MAX);
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
        dbg_gpuexec_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - wait_start) .count());
#endif
    }
    vkDestroyFence(ctx->device, fence, nullptr);
    vkFreeCommandBuffers(ctx->device, cmd_pool, 1, &cmd);
    completed_count = ++submitted_count;
}

void dc_renderer::submit_frame(VkCommandBuffer cmd, std::function<void()> done) {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_submits++;
#endif
    wait_frame();
    vkEndCommandBuffer(cmd);
    if (!frame_fence) {
        VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(ctx->device, &fence_info, nullptr, &frame_fence);
    }
    VkSubmitInfo submit_info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    vkQueueSubmit(ctx->queue, 1, &submit_info, frame_fence);
    frame_cb = cmd;
    frame_pending = true;
    frame_done = std::move(done);
    ++submitted_count;
}

void dc_renderer::wait_frame() {
    if (!frame_pending) return;
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto wait_start = std::chrono::steady_clock::now();
#endif
    vkWaitForFences(ctx->device, 1, &frame_fence, VK_TRUE, UINT64_MAX);
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_gpuexec_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - wait_start) .count());
#endif
    fences->let_go(frame_fence);
    vkResetFences(ctx->device, 1, &frame_fence);
    vkFreeCommandBuffers(ctx->device, cmd_pool, 1, &frame_cb);
    frame_cb = nullptr;
    frame_pending = false;
    completed_count = submitted_count;
    if (frame_done) {
        auto done = std::move(frame_done);
        frame_done = {};
        done();
    }
}

void dc_renderer::complete(bool wait) {
    if (!frame_pending) return;
    if (wait || vkGetFenceStatus(ctx->device, frame_fence) == VK_SUCCESS) wait_frame();
}

bool dc_renderer::watch_oldest() {
    if (frame_pending) fences->watch(ctx->device, frame_fence);
    return frame_pending;
}

void dc_renderer::complete_within(u64 timeout_ns) {
    if (frame_pending) vkWaitForFences(ctx->device, 1, &frame_fence, VK_TRUE, timeout_ns);
    complete(false);
}

void dc_renderer::apply_pages(const u16 *pages, size_t count, const u8 *bytes, const u64 *versions) {
    if (!vram_store) return;
    u8 *memory = vram_store->data();
    u64 *page_versions = version_store->data();
    for (size_t i = 0; i < count; ++i) {
        const u32 page = pages[i] & 2047u;
        memcpy(memory + static_cast<size_t>(page) * 4096, bytes + i * 4096, 4096);
        page_versions[page] = versions[i];
    }
}

void dc_renderer::forget_textures() {
    wait_frame();
    for (auto &kv : texcache) if (kv.second.t.img != white_tex.img) destroy_tex(kv.second.t);
    texcache.clear();
    if (rtt_renderer) rtt_renderer->forget_textures();
}

VkShaderModule dc_renderer::load_spv(const u32 *code, size_t bytes) {
    VkShaderModuleCreateInfo module_info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module_info.codeSize = bytes;
    module_info.pCode = code;
    VkShaderModule shader{};
    if (vkCreateShaderModule(ctx->device, &module_info, nullptr, &shader) != VK_SUCCESS)
        printf("dc_renderer_vk: shader module create failed\n");
    return shader;
}

VkImageView dc_renderer::make_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, u32 levels) {
    VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = img;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = fmt;
    view_info.subresourceRange = {aspect, 0, levels, 0, 1};
    VkImageView view{};
    vkCreateImageView(ctx->device, &view_info, nullptr, &view);
    return view;
}

bool dc_renderer::alloc_targets() {
    free_targets();
    const u32 scaled_w = width * ssaa, scaled_h = height * ssaa;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;

    VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.extent = {scaled_w, scaled_h, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    image_info.format = color_format;
    image_info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocation allocation{};
    if (vmaCreateImage(allocator, &image_info, &aci, &color_img, &allocation, nullptr) != VK_SUCCESS) return false;
    color_alloc = allocation;
    color_view = make_view(color_img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
    color_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    image_info.format = depth_format;
    image_info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vmaCreateImage(allocator, &image_info, &aci, &depth_img, &allocation, nullptr) != VK_SUCCESS) return false;
    depth_alloc = allocation;
    depth_view = make_view(depth_img, depth_format, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    depth_sample_view = make_view(depth_img, depth_format, VK_IMAGE_ASPECT_DEPTH_BIT);

    if (ssaa > 1 || !force_32bit) {
        image_info.format = color_format;
        image_info.extent = {width, height, 1};
        image_info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vmaCreateImage(allocator, &image_info, &aci, &resolve_img, &allocation, nullptr) != VK_SUCCESS) return false;
        resolve_alloc = allocation;
        resolve_view = make_view(resolve_img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
        resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return true;
}

void dc_renderer::free_targets() {
    auto kill_img = [&](VkImage &image, VkImageView &view, void *&allocation) {
        if (view) {
            vkDestroyImageView(ctx->device, view, nullptr);
            view = nullptr;
        }
        if (image) {
            vmaDestroyImage(allocator, image, static_cast<VmaAllocation>(allocation));
            image = nullptr;
            allocation = nullptr;
        }
    };
    kill_img(resolve_img, resolve_view, resolve_alloc);
    if (depth_sample_view) {
        vkDestroyImageView(ctx->device, depth_sample_view, nullptr);
        depth_sample_view = nullptr;
    }
    kill_img(depth_img, depth_view, depth_alloc);
    kill_img(color_img, color_view, color_alloc);
    free_oit_targets();
}

void dc_renderer::free_oit_targets() {
    auto kill_buffer = [&](VkBuffer &buffer, void *&allocation) {
        if (buffer) {
            vmaDestroyBuffer(allocator, buffer, static_cast<VmaAllocation>(allocation));
            buffer = nullptr;
            allocation = nullptr;
        }
    };
    if (oit_view) {
        vkDestroyImageView(ctx->device, oit_view, nullptr);
        oit_view = nullptr;
    }
    if (oit_image) {
        vmaDestroyImage(allocator, oit_image, static_cast<VmaAllocation>(oit_alloc));
        oit_image = nullptr;
        oit_alloc = nullptr;
    }
    kill_buffer(params_buf, params_alloc);
    kill_buffer(node_buf, node_alloc);
    kill_buffer(pcount_buf, pcount_alloc);
    oit_w = oit_h = oit_nodes = 0;
    oit_append_set = oit_resolve_set = VK_NULL_HANDLE;
}

bool dc_renderer::ensure_oit_targets() {
    const u32 scaled_w = width * ssaa, scaled_h = height * ssaa;
    if (node_buf && oit_w == scaled_w && oit_h == scaled_h) return true;
    free_oit_targets();
    oit_w = scaled_w;
    oit_h = scaled_h;
    u32 K = static_cast<u32>(OIT_FRAGS_PER_PX);
    const u64 cap_slots = oit_max_node_bytes / 16;
    if (static_cast<u64>(scaled_w) * scaled_h * K > cap_slots) {
        K = static_cast<u32>(cap_slots / (static_cast<u64>(scaled_w) * scaled_h));
        if (K < 1) K = 1;
    }
    oit_nodes = static_cast<u32>(static_cast<u64>(scaled_w) * scaled_h * K);
    printf("[oit] slab: %ux%u px * K=%u = %u slots (%u MB)%s\n", scaled_w, scaled_h, K, oit_nodes,
           static_cast<u32>((static_cast<u64>(oit_nodes) * 16) >> 20), K < static_cast<u32>(OIT_FRAGS_PER_PX) ? " [K-REDUCED]" : "");

    auto mkbuf = [&](VkDeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer *buf, void **out_allocation, VmaAllocationInfo *out) -> bool {
        VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer_info.size = size;
        buffer_info.usage = usage;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        if (host) aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation allocation{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &buffer_info, &aci, buf, &allocation, &info) != VK_SUCCESS) return false;
        *out_allocation = allocation;
        if (out) *out = info;
        return true;
    };
    const VkBufferUsageFlags SB = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (!mkbuf(static_cast<VkDeviceSize>(scaled_w) * scaled_h * 4, SB | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, &pcount_buf, &pcount_alloc, nullptr)) return false;
    if (!mkbuf(static_cast<VkDeviceSize>(oit_nodes) * 16, SB, false, &node_buf, &node_alloc, nullptr)) return false;
    VmaAllocationInfo pinfo{};
    if (!mkbuf(8, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, &params_buf, &params_alloc, &pinfo)) return false;
    u32 params[2] = {scaled_w, K};
    memcpy(pinfo.pMappedData, params, sizeof(params));
    vmaFlushAllocation(allocator, static_cast<VmaAllocation>(params_alloc), 0, sizeof(params));

    VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = color_format;
    image_info.extent = {scaled_w, scaled_h, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image_info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo iaci = {};
    iaci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation image_allocation{};
    if (vmaCreateImage(allocator, &image_info, &iaci, &oit_image, &image_allocation, nullptr) != VK_SUCCESS) return false;
    oit_alloc = image_allocation;
    oit_view = make_view(oit_image, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
    oit_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    vkResetDescriptorPool(ctx->device, oit_pool, 0);
    VkDescriptorSetAllocateInfo set_alloc_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    set_alloc_info.descriptorPool = oit_pool;
    set_alloc_info.descriptorSetCount = 1;
    set_alloc_info.pSetLayouts = &dsl_oit;
    vkAllocateDescriptorSets(ctx->device, &set_alloc_info, &oit_append_set);
    set_alloc_info.pSetLayouts = &dsl_oit_resolve;
    vkAllocateDescriptorSets(ctx->device, &set_alloc_info, &oit_resolve_set);

    VkDescriptorBufferInfo node_desc = {node_buf, 0, VK_WHOLE_SIZE}, params_desc = {params_buf, 0, VK_WHOLE_SIZE}, pcount_desc = {pcount_buf, 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo color_desc = {ctx->sampler_nearest, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo depth_desc = {ctx->sampler_nearest, depth_sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[8] = {};
    auto fill_write = [&](i32 slot, VkDescriptorSet set, u32 bind, VkDescriptorType type, VkDescriptorBufferInfo *buffer_desc, VkDescriptorImageInfo *image_desc) {
        writes[slot] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[slot].dstSet = set;
        writes[slot].dstBinding = bind;
        writes[slot].descriptorCount = 1;
        writes[slot].descriptorType = type;
        writes[slot].pBufferInfo = buffer_desc;
        writes[slot].pImageInfo = image_desc;
    };
    fill_write(0, oit_append_set, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &node_desc, nullptr);
    fill_write(1, oit_append_set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &pcount_desc, nullptr);
    fill_write(2, oit_append_set, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &params_desc, nullptr);
    fill_write(3, oit_resolve_set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nullptr, &color_desc);
    fill_write(4, oit_resolve_set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &pcount_desc, nullptr);
    fill_write(5, oit_resolve_set, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &node_desc, nullptr);
    fill_write(6, oit_resolve_set, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &params_desc, nullptr);
    fill_write(7, oit_resolve_set, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nullptr, &depth_desc);
    vkUpdateDescriptorSets(ctx->device, 8, writes, 0, nullptr);
    return true;
}

void dc_renderer::recompute_effective_ss() {
    u32 eff = ss_requested ? ss_requested : 1;
    if (oit_mode == oit_t::abuffer) {
        while (eff > 1) {
            unsigned long long pixels = static_cast<unsigned long long>(width) * eff * static_cast<unsigned long long>(height) * eff;
            if (pixels * OIT_FRAGS_PER_PX * 16ull <= oit_max_node_bytes) break;
            eff >>= 1;
        }
    }
    ss_downgraded_oit = (eff < ss_requested);
    ssaa = eff;
}

void dc_renderer::reconfigure() {
    if (!initialized) return;
    recompute_effective_ss();
    u32 want_w = width * ssaa, want_h = height * ssaa;
    const bool want_resolve = ssaa > 1 || !force_32bit;
    if (want_w == alloc_w && want_h == alloc_h && want_resolve == (resolve_img != VK_NULL_HANDLE)) return;
    vkDeviceWaitIdle(ctx->device);
    if (alloc_targets()) {
        alloc_w = want_w;
        alloc_h = want_h;
    } else {
        ssaa = 1;
        if (alloc_targets()) {
            alloc_w = width;
            alloc_h = height;
        }
    }
}

void dc_renderer::set_ssaa(u32 factor) {
    if (factor != 1 && factor != 2 && factor != 4) factor = 1;
    ss_requested = factor;
}

void dc_renderer::set_render_size(u32 w, u32 h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    width = w;
    height = h;
}

VkPipeline dc_renderer::build_pipeline(VkShaderModule fragment_shader, VkPipelineLayout layout, bool has_vtx_input,
                                           const VkPipelineColorBlendAttachmentState &blend,
                                           const VkPipelineDepthStencilStateCreateInfo &depth_stencil) {
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = snap_vs;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment_shader;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bind = {0, static_cast<u32>(sizeof(snap_vtx)), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[4] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<u32>(sizeof(f32) * 4)},
        {2, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<u32>(sizeof(f32) * 8)},
        {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<u32>(sizeof(f32) * 11)},
    };
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (has_vtx_input) {
        vin.vertexBindingDescriptionCount = 1;
        vin.pVertexBindingDescriptions = &bind;
        vin.vertexAttributeDescriptionCount = 4;
        vin.pVertexAttributeDescriptions = attrs;
    }

    VkPipelineInputAssemblyStateCreateInfo input_assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport_state = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport_state.viewportCount = 1;
    viewport_state.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster_state = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster_state.polygonMode = VK_POLYGON_MODE_FILL;
    raster_state.cullMode = VK_CULL_MODE_NONE;
    raster_state.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster_state.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendStateCreateInfo blend_state = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend_state.attachmentCount = 1;
    blend_state.pAttachments = &blend;
    VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dynamic_state = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic_state.dynamicStateCount = 3;
    dynamic_state.pDynamicStates = dyns;

    VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &color_format;
    rci.depthAttachmentFormat = depth_format;
    rci.stencilAttachmentFormat = depth_format;

    VkGraphicsPipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline_info.pNext = &rci;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vin;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster_state;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pColorBlendState = &blend_state;
    pipeline_info.pDepthStencilState = &depth_stencil;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = layout;
    VkPipeline pipeline{};
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto create_start = std::chrono::steady_clock::now();
#endif
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline) != VK_SUCCESS)
        printf("dc_renderer_vk: graphics pipeline create failed\n");
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_pipe_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - create_start).count());
    dbg_pipes++;
#endif
    return pipeline;
}

static VkPipelineColorBlendAttachmentState blend_none(VkColorComponentFlags mask) {
    VkPipelineColorBlendAttachmentState attachment = {};
    attachment.blendEnable = VK_FALSE;
    attachment.colorWriteMask = mask;
    return attachment;
}

const VkColorComponentFlags RGB = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
const VkColorComponentFlags RGBA = RGB | VK_COLOR_COMPONENT_A_BIT;

bool dc_renderer::setup(vk_context *in_ctx, u32 in_width, u32 in_height) {
    ctx = in_ctx;
    width = in_width;
    height = in_height;
    if (!ctx) return false;
    if (!vram_store) {
        vram_store = std::make_shared<std::vector<u8>>(static_cast<size_t>(8) << 20);
        version_store = std::make_shared<std::vector<u64>>(2048, 0);
    }
    vram = vram_store->data();
    vram_versions = version_store->data();

    size_oit_node_budget();
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = ctx->queue_family;
    if (vkCreateCommandPool(ctx->device, &pci, nullptr, &cmd_pool) != VK_SUCCESS) return false;
    VmaAllocatorCreateInfo vaci = {};
    vaci.instance = ctx->instance;
    vaci.physicalDevice = ctx->phys;
    vaci.device = ctx->device;
    vaci.vulkanApiVersion = VK_API_VERSION_1_2;
    if (vmaCreateAllocator(&vaci, &allocator) != VK_SUCCESS) return false;
    if (!alloc_targets()) return false;
    alloc_w = width * ssaa;
    alloc_h = height * ssaa;

    u32 white = 0xFFFFFFFFu;
    white_tex = make_texture(1, 1, &white);

    load_shaders();

    VkDescriptorSetLayoutBinding tex_bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo dlci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 2;
    dlci.pBindings = tex_bindings;
    vkCreateDescriptorSetLayout(ctx->device, &dlci, nullptr, &dsl_tex);

    if (!create_fog_table_buffer()) return false;

    auto make_layout = [&](bool has_set, u32 push_size) {
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_size};
        VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        if (has_set) {
            layout_info.setLayoutCount = 1;
            layout_info.pSetLayouts = &dsl_tex;
        }
        if (push_size) {
            layout_info.pushConstantRangeCount = 1;
            layout_info.pPushConstantRanges = &pcr;
        }
        VkPipelineLayout layout{};
        vkCreatePipelineLayout(ctx->device, &layout_info, nullptr, &layout);
        return layout;
    };
    pl_snap = make_layout(true, sizeof(FSU));
    pl_modvol = make_layout(false, 0);
    pl_modshadow = make_layout(false, sizeof(f32) * 4);
    pl_resolve = make_layout(true, sizeof(f32) * 6);

    auto ds_opaque = [&](VkCompareOp compare_op, bool write) {
        VkPipelineDepthStencilStateCreateInfo depth_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depth_state.depthTestEnable = VK_TRUE;
        depth_state.depthWriteEnable = write ? VK_TRUE : VK_FALSE;
        depth_state.depthCompareOp = compare_op;
        return depth_state;
    };

    pipe_opaque = build_pipeline(snap_fs, pl_snap, true, blend_none(RGB),
                                 ds_opaque(VK_COMPARE_OP_GREATER_OR_EQUAL, true));

    build_modifier_volume_pipelines();

    build_resolve_pipeline();

    build_oit_pipelines();

    VkDescriptorPoolSize pool_sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096}
    };
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 4096;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = pool_sizes;
    vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &desc_pool);

    initialized = true;
    return true;
}

void dc_renderer::size_oit_node_budget() {
    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(ctx->phys, &mem_props);
    unsigned long long device_local = 0;
    for (u32 i = 0; i < mem_props.memoryHeapCount; i++)
        if (mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            device_local += mem_props.memoryHeaps[i].size;
    unsigned long long budget = device_local / 4;
    const unsigned long long MIN_BUDGET = 256ull * 1024 * 1024, MAX_BUDGET = 2048ull * 1024 * 1024;
    if (budget < MIN_BUDGET) budget = MIN_BUDGET;
    else if (budget > MAX_BUDGET) budget = MAX_BUDGET;
    oit_max_node_bytes = budget;
    printf("[oit] node-budget ceiling = %llu MB (device-local VRAM %llu MB)\n", budget >> 20, device_local >> 20);
}

void dc_renderer::load_shaders() {
    snap_vs = load_spv(snap_vs_spv, sizeof(snap_vs_spv));
    snap_fs = load_spv(snap_fs_spv, sizeof(snap_fs_spv));
    modvol_fs = load_spv(modvol_fs_spv, sizeof(modvol_fs_spv));
    modshadow_fs = load_spv(modshadow_fs_spv, sizeof(modshadow_fs_spv));
    resolve_vs = load_spv(resolve_vs_spv, sizeof(resolve_vs_spv));
    resolve_fs = load_spv(resolve_fs_spv, sizeof(resolve_fs_spv));
    // The interlocked shader declares the FragmentShaderPixelInterlockEXT capability, which the device must enable.
    if (ctx->frag_shader_interlock) snap_oit_fs = load_spv(snap_oit_fs_spv, sizeof(snap_oit_fs_spv));
    else snap_oit_nolock_fs = load_spv(snap_oit_nolock_fs_spv, sizeof(snap_oit_nolock_fs_spv));
    oit_resolve_fs = load_spv(oit_resolve_fs_spv, sizeof(oit_resolve_fs_spv));
}

bool dc_renderer::create_fog_table_buffer() {
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = sizeof(u32) * 128;
    buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &fog_table_buf, &allocation, &info) != VK_SUCCESS) return false;
    fog_table_alloc = allocation;
    fog_table_map = info.pMappedData;
    return true;
}

void dc_renderer::build_modifier_volume_pipelines() {
    VkPipelineDepthStencilStateCreateInfo volume_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    volume_state.depthTestEnable = VK_TRUE;
    volume_state.depthWriteEnable = VK_FALSE;
    volume_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    volume_state.stencilTestEnable = VK_TRUE;
    VkStencilOpState volume_op = {};
    volume_op.failOp = VK_STENCIL_OP_KEEP;
    volume_op.depthFailOp = VK_STENCIL_OP_KEEP;
    volume_op.passOp = VK_STENCIL_OP_INVERT;
    volume_op.compareOp = VK_COMPARE_OP_ALWAYS;
    volume_op.compareMask = 0xFF;
    volume_op.writeMask = 0x02;
    volume_op.reference = 0;
    volume_state.front = volume_op;
    volume_state.back = volume_op;
    pipe_modvol = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), volume_state);
    volume_op.passOp = VK_STENCIL_OP_REPLACE;
    volume_op.compareMask = 0x02;
    volume_op.writeMask = 0x02;
    volume_op.reference = 2;
    volume_state.front = volume_op;
    volume_state.back = volume_op;
    pipe_modvol_or = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), volume_state);

    VkPipelineDepthStencilStateCreateInfo merge_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    merge_state.depthTestEnable = VK_FALSE;
    merge_state.depthWriteEnable = VK_FALSE;
    merge_state.stencilTestEnable = VK_TRUE;
    VkStencilOpState merge_op = {};
    merge_op.failOp = VK_STENCIL_OP_ZERO;
    merge_op.depthFailOp = VK_STENCIL_OP_ZERO;
    merge_op.passOp = VK_STENCIL_OP_REPLACE;
    merge_op.compareMask = 0x03;
    merge_op.writeMask = 0x03;
    merge_op.reference = 1;
    merge_op.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    merge_state.front = merge_op;
    merge_state.back = merge_op;
    pipe_mv_incl = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), merge_state);
    merge_op.compareOp = VK_COMPARE_OP_EQUAL;
    merge_state.front = merge_op;
    merge_state.back = merge_op;
    pipe_mv_excl = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), merge_state);

    VkPipelineColorBlendAttachmentState shadow_blend = {};
    shadow_blend.blendEnable = VK_TRUE;
    shadow_blend.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
    shadow_blend.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    shadow_blend.colorBlendOp = VK_BLEND_OP_ADD;
    shadow_blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    shadow_blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    shadow_blend.alphaBlendOp = VK_BLEND_OP_ADD;
    shadow_blend.colorWriteMask = RGBA;
    VkPipelineDepthStencilStateCreateInfo shadow_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    shadow_state.depthTestEnable = VK_FALSE;
    shadow_state.depthWriteEnable = VK_FALSE;
    shadow_state.stencilTestEnable = VK_TRUE;
    VkStencilOpState shadow_op = {};
    shadow_op.compareOp = VK_COMPARE_OP_EQUAL;
    shadow_op.failOp = VK_STENCIL_OP_KEEP;
    shadow_op.passOp = VK_STENCIL_OP_ZERO;
    shadow_op.depthFailOp = VK_STENCIL_OP_KEEP;
    shadow_op.compareMask = 0x01;
    shadow_op.writeMask = 0x01;
    shadow_op.reference = 1;
    shadow_state.front = shadow_op;
    shadow_state.back = shadow_op;
    pipe_modshadow = build_pipeline(modshadow_fs, pl_modshadow, true, shadow_blend, shadow_state);

    VkPipelineDepthStencilStateCreateInfo bgfill_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    bgfill_state.depthTestEnable = VK_TRUE;
    bgfill_state.depthWriteEnable = VK_TRUE;
    bgfill_state.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    bgfill_state.stencilTestEnable = VK_TRUE;
    VkStencilOpState bgfill_op = {};
    bgfill_op.compareOp = VK_COMPARE_OP_ALWAYS;
    bgfill_op.failOp = VK_STENCIL_OP_REPLACE;
    bgfill_op.passOp = VK_STENCIL_OP_REPLACE;
    bgfill_op.depthFailOp = VK_STENCIL_OP_REPLACE;
    bgfill_op.compareMask = 0xFF;
    bgfill_op.writeMask = 0xFF;
    bgfill_state.front = bgfill_op;
    bgfill_state.back = bgfill_op;
    pipe_bgfill = build_pipeline(modshadow_fs, pl_modshadow, true, blend_none(RGBA), bgfill_state);
}

void dc_renderer::build_resolve_pipeline() {
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = resolve_vs;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = resolve_fs;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport_state = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport_state.viewportCount = 1;
    viewport_state.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster_state = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster_state.polygonMode = VK_POLYGON_MODE_FILL;
    raster_state.cullMode = VK_CULL_MODE_NONE;
    raster_state.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend_attachment = blend_none(RGBA);
    VkPipelineColorBlendStateCreateInfo blend_state = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend_state.attachmentCount = 1;
    blend_state.pAttachments = &blend_attachment;
    VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_state = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic_state.dynamicStateCount = 2;
    dynamic_state.pDynamicStates = dyns;
    VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &color_format;
    VkGraphicsPipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline_info.pNext = &rci;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vin;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster_state;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pColorBlendState = &blend_state;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = pl_resolve;
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipe_resolve) != VK_SUCCESS)
        printf("dc_renderer_vk: resolve pipeline failed\n");
}

void dc_renderer::build_oit_pipelines() {
    const VkShaderStageFlags FS = VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, CIS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    VkDescriptorSetLayoutBinding append_bindings[3] = {{0, SB, 1, FS, nullptr}, {1, SB, 1, FS, nullptr}, {2, UB, 1, FS, nullptr}};
    VkDescriptorSetLayoutCreateInfo append_set_layout_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    append_set_layout_info.bindingCount = 3;
    append_set_layout_info.pBindings = append_bindings;
    vkCreateDescriptorSetLayout(ctx->device, &append_set_layout_info, nullptr, &dsl_oit);
    VkDescriptorSetLayoutBinding resolve_bindings[5] = {{0, CIS, 1, FS, nullptr}, {1, SB, 1, FS, nullptr}, {2, SB, 1, FS, nullptr}, {3, UB, 1, FS, nullptr}, {4, CIS, 1, FS, nullptr}};
    VkDescriptorSetLayoutCreateInfo resolve_set_layout_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    resolve_set_layout_info.bindingCount = 5;
    resolve_set_layout_info.pBindings = resolve_bindings;
    vkCreateDescriptorSetLayout(ctx->device, &resolve_set_layout_info, nullptr, &dsl_oit_resolve);

    VkDescriptorSetLayout append_set_layouts[2] = {dsl_tex, dsl_oit};
    VkPushConstantRange append_push_range = {FS, 0, sizeof(FSU)};
    VkPipelineLayoutCreateInfo append_layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    append_layout_info.setLayoutCount = 2;
    append_layout_info.pSetLayouts = append_set_layouts;
    append_layout_info.pushConstantRangeCount = 1;
    append_layout_info.pPushConstantRanges = &append_push_range;
    vkCreatePipelineLayout(ctx->device, &append_layout_info, nullptr, &pl_oit_append);
    VkPipelineLayoutCreateInfo resolve_layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    resolve_layout_info.setLayoutCount = 1;
    resolve_layout_info.pSetLayouts = &dsl_oit_resolve;
    vkCreatePipelineLayout(ctx->device, &resolve_layout_info, nullptr, &pl_oit_resolve);

    {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = snap_vs;
        stages[0].pName = "main";
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ctx->frag_shader_interlock ? snap_oit_fs : snap_oit_nolock_fs;
        stages[1].pName = "main";
        printf("dc_renderer_vk: %s OIT (fragment shader interlock %s)\n",
               ctx->frag_shader_interlock ? "tail-blend" : "drop-past-K", ctx->frag_shader_interlock ? "available" : "unavailable");
        VkVertexInputBindingDescription bind = {0, static_cast<u32>(sizeof(snap_vtx)), VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription attrs[4] = {
            {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {2, 0, VK_FORMAT_R32G32B32_SFLOAT, 32}, {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 44}};
        VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vin.vertexBindingDescriptionCount = 1;
        vin.pVertexBindingDescriptions = &bind;
        vin.vertexAttributeDescriptionCount = 4;
        vin.pVertexAttributeDescriptions = attrs;
        VkPipelineInputAssemblyStateCreateInfo input_assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport_state = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport_state.viewportCount = 1;
        viewport_state.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster_state = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster_state.polygonMode = VK_POLYGON_MODE_FILL;
        raster_state.cullMode = VK_CULL_MODE_NONE;
        raster_state.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo depth_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depth_state.depthTestEnable = VK_FALSE;
        depth_state.depthWriteEnable = VK_FALSE;
        depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        VkPipelineColorBlendAttachmentState blend_attachment = {};
        blend_attachment.blendEnable = VK_FALSE;
        blend_attachment.colorWriteMask = 0;
        VkPipelineColorBlendStateCreateInfo blend_state = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend_state.attachmentCount = 1;
        blend_state.pAttachments = &blend_attachment;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic_state = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic_state.dynamicStateCount = 2;
        dynamic_state.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &color_format;
        rci.depthAttachmentFormat = depth_format;
        rci.stencilAttachmentFormat = depth_format;
        VkGraphicsPipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeline_info.pNext = &rci;
        pipeline_info.stageCount = 2;
        pipeline_info.pStages = stages;
        pipeline_info.pVertexInputState = &vin;
        pipeline_info.pInputAssemblyState = &input_assembly;
        pipeline_info.pViewportState = &viewport_state;
        pipeline_info.pRasterizationState = &raster_state;
        pipeline_info.pMultisampleState = &multisample;
        pipeline_info.pDepthStencilState = &depth_state;
        pipeline_info.pColorBlendState = &blend_state;
        pipeline_info.pDynamicState = &dynamic_state;
        pipeline_info.layout = pl_oit_append;
        if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipe_oit_append) != VK_SUCCESS)
            printf("dc_renderer_vk: oit append pipeline failed\n");
    }
    {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = resolve_vs;
        stages[0].pName = "main";
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = oit_resolve_fs;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo input_assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport_state = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport_state.viewportCount = 1;
        viewport_state.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster_state = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster_state.polygonMode = VK_POLYGON_MODE_FILL;
        raster_state.cullMode = VK_CULL_MODE_NONE;
        raster_state.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend_attachment = blend_none(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
        VkPipelineColorBlendStateCreateInfo blend_state = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend_state.attachmentCount = 1;
        blend_state.pAttachments = &blend_attachment;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic_state = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic_state.dynamicStateCount = 2;
        dynamic_state.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &color_format;
        VkGraphicsPipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeline_info.pNext = &rci;
        pipeline_info.stageCount = 2;
        pipeline_info.pStages = stages;
        pipeline_info.pVertexInputState = &vin;
        pipeline_info.pInputAssemblyState = &input_assembly;
        pipeline_info.pViewportState = &viewport_state;
        pipeline_info.pRasterizationState = &raster_state;
        pipeline_info.pMultisampleState = &multisample;
        pipeline_info.pColorBlendState = &blend_state;
        pipeline_info.pDynamicState = &dynamic_state;
        pipeline_info.layout = pl_oit_resolve;
        if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipe_oit_resolve) != VK_SUCCESS)
            printf("dc_renderer_vk: oit resolve pipeline failed\n");
    }
    VkDescriptorPoolSize oit_pool_sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}};
    VkDescriptorPoolCreateInfo oit_pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    oit_pool_info.maxSets = 4;
    oit_pool_info.poolSizeCount = 3;
    oit_pool_info.pPoolSizes = oit_pool_sizes;
    vkCreateDescriptorPool(ctx->device, &oit_pool_info, nullptr, &oit_pool);
}

void dc_renderer::ensure_vbuf(u32 bytes) {
    if (vbuf && vbuf_cap >= bytes) return;
    if (vbuf) {
        vmaDestroyBuffer(allocator, vbuf, static_cast<VmaAllocation>(vbuf_alloc));
        vbuf = nullptr;
    }
    u32 cap = 1u << 16;
    while (cap < bytes) cap <<= 1;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = cap;
    buffer_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &vbuf, &allocation, &info) != VK_SUCCESS) {
        vbuf = nullptr;
        return;
    }
    vbuf_alloc = allocation;
    vbuf_map = info.pMappedData;
    vbuf_cap = cap;
}

VkPipeline dc_renderer::get_translu_pipeline(u32 src_instr, u32 dst_instr) {
    u32 key = ((src_instr & 7) << 3) | (dst_instr & 7);
    auto it = translu_pipes.find(key);
    if (it != translu_pipes.end()) return it->second;
    static const VkBlendFactor srcmap[8] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
    static const VkBlendFactor dstmap[8] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
    VkPipelineColorBlendAttachmentState blend = {};
    blend.blendEnable = VK_TRUE;
    blend.srcColorBlendFactor = srcmap[src_instr & 7];
    blend.dstColorBlendFactor = dstmap[dst_instr & 7];
    blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_state.depthTestEnable = VK_TRUE;
    depth_state.depthWriteEnable = VK_FALSE;
    depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    VkPipeline pipeline = build_pipeline(snap_fs, pl_snap, true, blend, depth_state);
    if (!pipeline) pipeline = pipe_opaque;
    translu_pipes[key] = pipeline;
    return pipeline;
}

VkPipeline dc_renderer::get_opaque_pipeline(u32 depth_cmp, bool depth_write) {
    u32 key = ((depth_cmp & 7) << 1) | (depth_write ? 1 : 0);
    auto it = opaque_pipes.find(key);
    if (it != opaque_pipes.end()) return it->second;
    VkPipelineColorBlendAttachmentState blend = {};
    blend.blendEnable = VK_FALSE;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_state = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_state.depthTestEnable = VK_TRUE;
    depth_state.depthWriteEnable = depth_write ? VK_TRUE : VK_FALSE;
    depth_state.depthCompareOp = static_cast<VkCompareOp>(depth_cmp & 7);
    VkPipeline pipeline = build_pipeline(snap_fs, pl_snap, true, blend, depth_state);
    if (!pipeline) pipeline = pipe_opaque;
    opaque_pipes[key] = pipeline;
    return pipeline;
}

void dc_renderer::teardown() {
    if (!ctx) return;
    vkDeviceWaitIdle(ctx->device);
    wait_frame();
    if (frame_fence) {
        fences->let_go(frame_fence);
        vkDestroyFence(ctx->device, frame_fence, nullptr);
        frame_fence = nullptr;
    }
    if (rtt_renderer) {
        rtt_renderer->teardown();
        rtt_renderer.reset();
    }
    for (auto &copy : copies) if (copy.buffer) vmaDestroyBuffer(allocator, copy.buffer, static_cast<VmaAllocation>(copy.allocation));
    copies.clear();
    destroy_view_decoder();
    for (auto &slot : displays) destroy_display(slot);
    if (small_img) {
        vmaDestroyImage(allocator, small_img, static_cast<VmaAllocation>(small_alloc));
        small_img = nullptr;
        small_alloc = nullptr;
    }
    for (auto &kv : texcache) if (kv.second.t.img != white_tex.img) destroy_tex(kv.second.t);
    texcache.clear();
    if (vbuf) {
        vmaDestroyBuffer(allocator, vbuf, static_cast<VmaAllocation>(vbuf_alloc));
        vbuf = nullptr;
    }
    if (fog_table_buf) {
        vmaDestroyBuffer(allocator, fog_table_buf, static_cast<VmaAllocation>(fog_table_alloc));
        fog_table_buf = nullptr;
        fog_table_alloc = nullptr;
        fog_table_map = nullptr;
    }
    for (auto &kv : samplers) if (kv.second && kv.second != ctx->sampler_nearest) vkDestroySampler(ctx->device, kv.second, nullptr);
    samplers.clear();
    destroy_tex(white_tex);
    destroy_pipelines();
    free_targets();
    if (cmd_pool) {
        vkDestroyCommandPool(ctx->device, cmd_pool, nullptr);
        cmd_pool = nullptr;
    }
    if (allocator) {
        vmaDestroyAllocator(allocator);
        allocator = nullptr;
    }
    initialized = false;
}

void dc_renderer::destroy_view_decoder() {
    if (view_table_buf) {
        vmaDestroyBuffer(allocator, view_table_buf, static_cast<VmaAllocation>(view_table_alloc));
        view_table_buf = nullptr;
    }
    if (pipe_view) {
        vkDestroyPipeline(ctx->device, pipe_view, nullptr);
        pipe_view = nullptr;
    }
    if (pl_view) {
        vkDestroyPipelineLayout(ctx->device, pl_view, nullptr);
        pl_view = nullptr;
    }
    if (dsl_view) {
        vkDestroyDescriptorSetLayout(ctx->device, dsl_view, nullptr);
        dsl_view = nullptr;
    }
    if (view_pool) {
        vkDestroyDescriptorPool(ctx->device, view_pool, nullptr);
        view_pool = nullptr;
    }
    if (view_cs) {
        vkDestroyShaderModule(ctx->device, view_cs, nullptr);
        view_cs = nullptr;
    }
    view_pipeline_failed = false;
}

void dc_renderer::destroy_pipelines() {
    auto kill_pipe = [&](VkPipeline &pipeline) {
        if (pipeline) {
            vkDestroyPipeline(ctx->device, pipeline, nullptr);
            pipeline = nullptr;
        }
    };
    for (auto &kv : translu_pipes) if (kv.second != pipe_opaque) vkDestroyPipeline(ctx->device, kv.second, nullptr);
    translu_pipes.clear();
    for (auto &kv : opaque_pipes) if (kv.second != pipe_opaque) vkDestroyPipeline(ctx->device, kv.second, nullptr);
    opaque_pipes.clear();
    kill_pipe(pipe_opaque);
    kill_pipe(pipe_modvol);
    kill_pipe(pipe_modvol_or);
    kill_pipe(pipe_mv_incl);
    kill_pipe(pipe_mv_excl);
    kill_pipe(pipe_modshadow);
    kill_pipe(pipe_bgfill);
    kill_pipe(pipe_resolve);
    kill_pipe(pipe_oit_append);
    kill_pipe(pipe_oit_resolve);
    if (desc_pool) {
        vkDestroyDescriptorPool(ctx->device, desc_pool, nullptr);
        desc_pool = nullptr;
    }
    if (oit_pool) {
        vkDestroyDescriptorPool(ctx->device, oit_pool, nullptr);
        oit_pool = nullptr;
    }
    auto kill_dsl = [&](VkDescriptorSetLayout &layout) {
        if (layout) {
            vkDestroyDescriptorSetLayout(ctx->device, layout, nullptr);
            layout = nullptr;
        }
    };
    kill_dsl(dsl_tex);
    kill_dsl(dsl_oit);
    kill_dsl(dsl_oit_resolve);
    auto kill_pl = [&](VkPipelineLayout &layout) {
        if (layout) {
            vkDestroyPipelineLayout(ctx->device, layout, nullptr);
            layout = nullptr;
        }
    };
    kill_pl(pl_snap);
    kill_pl(pl_modvol);
    kill_pl(pl_modshadow);
    kill_pl(pl_resolve);
    kill_pl(pl_oit_append);
    kill_pl(pl_oit_resolve);
    auto kill_shader = [&](VkShaderModule &shader) {
        if (shader) {
            vkDestroyShaderModule(ctx->device, shader, nullptr);
            shader = nullptr;
        }
    };
    kill_shader(snap_vs);
    kill_shader(snap_fs);
    kill_shader(modvol_fs);
    kill_shader(modshadow_fs);
    kill_shader(resolve_vs);
    kill_shader(resolve_fs);
    kill_shader(snap_oit_fs);
    kill_shader(snap_oit_nolock_fs);
    kill_shader(oit_resolve_fs);
}
#endif
