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
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb{};
    vkAllocateCommandBuffers(ctx->device, &ai, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

void dc_renderer::submit_wait(VkCommandBuffer cb) {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_submits++;
#endif
    wait_frame();
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    vkCreateFence(ctx->device, &fi, nullptr, &fence);
    vkQueueSubmit(ctx->queue, 1, &si, fence);
    {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
        auto _g0 = std::chrono::steady_clock::now();
#endif
        vkWaitForFences(ctx->device, 1, &fence, VK_TRUE, UINT64_MAX);
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
        dbg_gpuexec_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - _g0) .count());
#endif
    }
    vkDestroyFence(ctx->device, fence, nullptr);
    vkFreeCommandBuffers(ctx->device, cmd_pool, 1, &cb);
    completed_count = ++submitted_count;
}

void dc_renderer::submit_frame(VkCommandBuffer cb, std::function<void()> done) {
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_submits++;
#endif
    wait_frame();
    vkEndCommandBuffer(cb);
    if (!frame_fence) {
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(ctx->device, &fi, nullptr, &frame_fence);
    }
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(ctx->queue, 1, &si, frame_fence);
    frame_cb = cb;
    frame_pending = true;
    frame_done = std::move(done);
    ++submitted_count;
}

void dc_renderer::wait_frame() {
    if (!frame_pending) return;
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto _g0 = std::chrono::steady_clock::now();
#endif
    vkWaitForFences(ctx->device, 1, &frame_fence, VK_TRUE, UINT64_MAX);
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_gpuexec_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - _g0) .count());
#endif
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
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m{};
    if (vkCreateShaderModule(ctx->device, &ci, nullptr, &m) != VK_SUCCESS)
        printf("dc_renderer_vk: shader module create failed\n");
    return m;
}

VkImageView dc_renderer::make_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, u32 levels) {
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {aspect, 0, levels, 0, 1};
    VkImageView v{};
    vkCreateImageView(ctx->device, &vi, nullptr, &v);
    return v;
}

bool dc_renderer::alloc_targets() {
    free_targets();
    const u32 sw = width * ss, sh = height * ss;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;

    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.extent = {sw, sh, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    ii.format = color_format;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocation a{};
    if (vmaCreateImage(allocator, &ii, &aci, &color_img, &a, nullptr) != VK_SUCCESS) return false;
    color_alloc = a;
    color_view = make_view(color_img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
    color_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    ii.format = depth_format;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vmaCreateImage(allocator, &ii, &aci, &depth_img, &a, nullptr) != VK_SUCCESS) return false;
    depth_alloc = a;
    depth_view = make_view(depth_img, depth_format, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    depth_sample_view = make_view(depth_img, depth_format, VK_IMAGE_ASPECT_DEPTH_BIT);

    if (ss > 1 || !force_32bit) {
        ii.format = color_format;
        ii.extent = {width, height, 1};
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vmaCreateImage(allocator, &ii, &aci, &resolve_img, &a, nullptr) != VK_SUCCESS) return false;
        resolve_alloc = a;
        resolve_view = make_view(resolve_img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
        resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return true;
}

void dc_renderer::free_targets() {
    auto kill_img = [&](VkImage &im, VkImageView &v, void *&al) {
        if (v) {
            vkDestroyImageView(ctx->device, v, nullptr);
            v = nullptr;
        }
        if (im) {
            vmaDestroyImage(allocator, im, static_cast<VmaAllocation>(al));
            im = nullptr;
            al = nullptr;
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
    auto kb = [&](VkBuffer &b, void *&al) {
        if (b) {
            vmaDestroyBuffer(allocator, b, static_cast<VmaAllocation>(al));
            b = nullptr;
            al = nullptr;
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
    kb(params_buf, params_alloc);
    kb(node_buf, node_alloc);
    kb(pcount_buf, pcount_alloc);
    oit_w = oit_h = oit_nodes = 0;
    oit_append_set = oit_resolve_set = VK_NULL_HANDLE;
}

bool dc_renderer::ensure_oit_targets() {
    const u32 sw = width * ss, sh = height * ss;
    if (node_buf && oit_w == sw && oit_h == sh) return true;
    free_oit_targets();
    oit_w = sw;
    oit_h = sh;
    u32 K = static_cast<u32>(OIT_FRAGS_PER_PX);
    const u64 cap_slots = oit_max_node_bytes / 16;
    if (static_cast<u64>(sw) * sh * K > cap_slots) {
        K = static_cast<u32>(cap_slots / (static_cast<u64>(sw) * sh));
        if (K < 1) K = 1;
    }
    oit_nodes = static_cast<u32>(static_cast<u64>(sw) * sh * K);
    printf("[oit] slab: %ux%u px * K=%u = %u slots (%u MB)%s\n", sw, sh, K, oit_nodes,
           static_cast<u32>((static_cast<u64>(oit_nodes) * 16) >> 20), K < static_cast<u32>(OIT_FRAGS_PER_PX) ? " [K-REDUCED]" : "");

    auto mkbuf = [&](VkDeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer *buf, void **al, VmaAllocationInfo *out) -> bool {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size;
        bi.usage = usage;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        if (host) aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation a{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &bi, &aci, buf, &a, &info) != VK_SUCCESS) return false;
        *al = a;
        if (out) *out = info;
        return true;
    };
    const VkBufferUsageFlags SB = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (!mkbuf(static_cast<VkDeviceSize>(sw) * sh * 4, SB | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, &pcount_buf, &pcount_alloc, nullptr)) return false;
    if (!mkbuf(static_cast<VkDeviceSize>(oit_nodes) * 16, SB, false, &node_buf, &node_alloc, nullptr)) return false;
    VmaAllocationInfo pinfo{};
    if (!mkbuf(8, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, &params_buf, &params_alloc, &pinfo)) return false;
    u32 params[2] = {sw, K};
    memcpy(pinfo.pMappedData, params, sizeof(params));
    vmaFlushAllocation(allocator, static_cast<VmaAllocation>(params_alloc), 0, sizeof(params));

    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = color_format;
    ii.extent = {sw, sh, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo iaci = {};
    iaci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation ia{};
    if (vmaCreateImage(allocator, &ii, &iaci, &oit_image, &ia, nullptr) != VK_SUCCESS) return false;
    oit_alloc = ia;
    oit_view = make_view(oit_image, color_format, VK_IMAGE_ASPECT_COLOR_BIT);
    oit_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    vkResetDescriptorPool(ctx->device, oit_pool, 0);
    VkDescriptorSetAllocateInfo sa = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = oit_pool;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &dsl_oit;
    vkAllocateDescriptorSets(ctx->device, &sa, &oit_append_set);
    sa.pSetLayouts = &dsl_oit_resolve;
    vkAllocateDescriptorSets(ctx->device, &sa, &oit_resolve_set);

    VkDescriptorBufferInfo nbi = {node_buf, 0, VK_WHOLE_SIZE}, pbi = {params_buf, 0, VK_WHOLE_SIZE}, pcbi = {pcount_buf, 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo oii = {ctx->sampler_nearest, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo odi = {ctx->sampler_nearest, depth_sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[8] = {};
    auto wb = [&](i32 i, VkDescriptorSet set, u32 bind, VkDescriptorType t, VkDescriptorBufferInfo *b, VkDescriptorImageInfo *im) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = bind;
        w[i].descriptorCount = 1;
        w[i].descriptorType = t;
        w[i].pBufferInfo = b;
        w[i].pImageInfo = im;
    };
    wb(0, oit_append_set, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nbi, nullptr);
    wb(1, oit_append_set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &pcbi, nullptr);
    wb(2, oit_append_set, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &pbi, nullptr);
    wb(3, oit_resolve_set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nullptr, &oii);
    wb(4, oit_resolve_set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &pcbi, nullptr);
    wb(5, oit_resolve_set, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &nbi, nullptr);
    wb(6, oit_resolve_set, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &pbi, nullptr);
    wb(7, oit_resolve_set, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nullptr, &odi);
    vkUpdateDescriptorSets(ctx->device, 8, w, 0, nullptr);
    return true;
}

void dc_renderer::recompute_effective_ss() {
    u32 eff = ss_requested ? ss_requested : 1;
    if (oit_mode == oit_t::abuffer) {
        while (eff > 1) {
            unsigned long long px = static_cast<unsigned long long>(width) * eff * static_cast<unsigned long long>(height) * eff;
            if (px * OIT_FRAGS_PER_PX * 16ull <= oit_max_node_bytes) break;
            eff >>= 1;
        }
    }
    ss_downgraded_oit = (eff < ss_requested);
    ss = eff;
}

void dc_renderer::reconfigure() {
    if (!initialized) return;
    recompute_effective_ss();
    u32 want_w = width * ss, want_h = height * ss;
    const bool want_resolve = ss > 1 || !force_32bit;
    if (want_w == alloc_w && want_h == alloc_h && want_resolve == (resolve_img != VK_NULL_HANDLE)) return;
    vkDeviceWaitIdle(ctx->device);
    if (alloc_targets()) {
        alloc_w = want_w;
        alloc_h = want_h;
    } else {
        ss = 1;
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

VkPipeline dc_renderer::build_pipeline(VkShaderModule fs, VkPipelineLayout layout, bool has_vtx_input,
                                           const VkPipelineColorBlendAttachmentState &blend,
                                           const VkPipelineDepthStencilStateCreateInfo &ds) {
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = snap_vs;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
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

    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 3;
    dy.pDynamicStates = dyns;

    VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &color_format;
    rci.depthAttachmentFormat = depth_format;
    rci.stencilAttachmentFormat = depth_format;

    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &rci;
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vin;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb;
    pi.pDepthStencilState = &ds;
    pi.pDynamicState = &dy;
    pi.layout = layout;
    VkPipeline p{};
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto _pp0 = std::chrono::steady_clock::now();
#endif
    if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pi, nullptr, &p) != VK_SUCCESS)
        printf("dc_renderer_vk: graphics pipeline create failed\n");
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_pipe_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - _pp0).count());
    dbg_pipes++;
#endif
    return p;
}

static VkPipelineColorBlendAttachmentState blend_none(VkColorComponentFlags mask) {
    VkPipelineColorBlendAttachmentState b = {};
    b.blendEnable = VK_FALSE;
    b.colorWriteMask = mask;
    return b;
}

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

    {
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(ctx->phys, &mp);
        unsigned long long device_local = 0;
        for (u32 i = 0; i < mp.memoryHeapCount; i++)
            if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                device_local += mp.memoryHeaps[i].size;
        unsigned long long c = device_local / 4;
        const unsigned long long MIN_C = 256ull * 1024 * 1024, MAX_C = 2048ull * 1024 * 1024;
        if (c < MIN_C) c = MIN_C;
        else if (c > MAX_C) c = MAX_C;
        oit_max_node_bytes = c;
        printf("[oit] node-budget ceiling = %llu MB (device-local VRAM %llu MB)\n", c >> 20, device_local >> 20);
    }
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
    alloc_w = width * ss;
    alloc_h = height * ss;

    u32 white = 0xFFFFFFFFu;
    white_tex = make_texture(1, 1, &white);

    snap_vs = load_spv(snap_vs_spv, sizeof(snap_vs_spv));
    snap_fs = load_spv(snap_fs_spv, sizeof(snap_fs_spv));
    modvol_fs = load_spv(modvol_fs_spv, sizeof(modvol_fs_spv));
    modshadow_fs = load_spv(modshadow_fs_spv, sizeof(modshadow_fs_spv));
    resolve_vs = load_spv(resolve_vs_spv, sizeof(resolve_vs_spv));
    resolve_fs = load_spv(resolve_fs_spv, sizeof(resolve_fs_spv));
    snap_oit_fs = load_spv(snap_oit_fs_spv, sizeof(snap_oit_fs_spv));
    snap_oit_nolock_fs = load_spv(snap_oit_nolock_fs_spv, sizeof(snap_oit_nolock_fs_spv));
    oit_resolve_fs = load_spv(oit_resolve_fs_spv, sizeof(oit_resolve_fs_spv));

    VkDescriptorSetLayoutBinding tb[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo dlci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 2;
    dlci.pBindings = tb;
    vkCreateDescriptorSetLayout(ctx->device, &dlci, nullptr, &dsl_tex);

    {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sizeof(u32) * 128;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation a{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &bi, &aci, &fog_table_buf, &a, &info) != VK_SUCCESS) return false;
        fog_table_alloc = a;
        fog_table_map = info.pMappedData;
    }

    auto make_layout = [&](bool has_set, u32 push_size) {
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_size};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        if (has_set) {
            li.setLayoutCount = 1;
            li.pSetLayouts = &dsl_tex;
        }
        if (push_size) {
            li.pushConstantRangeCount = 1;
            li.pPushConstantRanges = &pcr;
        }
        VkPipelineLayout l{};
        vkCreatePipelineLayout(ctx->device, &li, nullptr, &l);
        return l;
    };
    pl_snap = make_layout(true, sizeof(FSU));
    pl_modvol = make_layout(false, 0);
    pl_modshadow = make_layout(false, sizeof(f32) * 4);
    pl_resolve = make_layout(true, sizeof(f32) * 6);

    const VkColorComponentFlags RGB = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    const VkColorComponentFlags RGBA = RGB | VK_COLOR_COMPONENT_A_BIT;

    auto ds_opaque = [&](VkCompareOp cmp, bool write) {
        VkPipelineDepthStencilStateCreateInfo d = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        d.depthTestEnable = VK_TRUE;
        d.depthWriteEnable = write ? VK_TRUE : VK_FALSE;
        d.depthCompareOp = cmp;
        return d;
    };

    pipe_opaque = build_pipeline(snap_fs, pl_snap, true, blend_none(RGB),
                                 ds_opaque(VK_COMPARE_OP_GREATER_OR_EQUAL, true));

    {
        VkPipelineDepthStencilStateCreateInfo d = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        d.depthTestEnable = VK_TRUE;
        d.depthWriteEnable = VK_FALSE;
        d.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        d.stencilTestEnable = VK_TRUE;
        VkStencilOpState op = {};
        op.failOp = VK_STENCIL_OP_KEEP;
        op.depthFailOp = VK_STENCIL_OP_KEEP;
        op.passOp = VK_STENCIL_OP_INVERT;
        op.compareOp = VK_COMPARE_OP_ALWAYS;
        op.compareMask = 0xFF;
        op.writeMask = 0x02;
        op.reference = 0;
        d.front = op;
        d.back = op;
        pipe_modvol = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), d);
        op.passOp = VK_STENCIL_OP_REPLACE;
        op.compareMask = 0x02;
        op.writeMask = 0x02;
        op.reference = 2;
        d.front = op;
        d.back = op;
        pipe_modvol_or = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), d);

        VkPipelineDepthStencilStateCreateInfo dm = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dm.depthTestEnable = VK_FALSE;
        dm.depthWriteEnable = VK_FALSE;
        dm.stencilTestEnable = VK_TRUE;
        VkStencilOpState mg = {};
        mg.failOp = VK_STENCIL_OP_ZERO;
        mg.depthFailOp = VK_STENCIL_OP_ZERO;
        mg.passOp = VK_STENCIL_OP_REPLACE;
        mg.compareMask = 0x03;
        mg.writeMask = 0x03;
        mg.reference = 1;
        mg.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        dm.front = mg;
        dm.back = mg;
        pipe_mv_incl = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), dm);
        mg.compareOp = VK_COMPARE_OP_EQUAL;
        dm.front = mg;
        dm.back = mg;
        pipe_mv_excl = build_pipeline(modvol_fs, pl_modvol, true, blend_none(0), dm);

        VkPipelineColorBlendAttachmentState sb = {};
        sb.blendEnable = VK_TRUE;
        sb.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
        sb.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        sb.colorBlendOp = VK_BLEND_OP_ADD;
        sb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        sb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        sb.alphaBlendOp = VK_BLEND_OP_ADD;
        sb.colorWriteMask = RGBA;
        VkPipelineDepthStencilStateCreateInfo dsh = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dsh.depthTestEnable = VK_FALSE;
        dsh.depthWriteEnable = VK_FALSE;
        dsh.stencilTestEnable = VK_TRUE;
        VkStencilOpState so = {};
        so.compareOp = VK_COMPARE_OP_EQUAL;
        so.failOp = VK_STENCIL_OP_KEEP;
        so.passOp = VK_STENCIL_OP_ZERO;
        so.depthFailOp = VK_STENCIL_OP_KEEP;
        so.compareMask = 0x01;
        so.writeMask = 0x01;
        so.reference = 1;
        dsh.front = so;
        dsh.back = so;
        pipe_modshadow = build_pipeline(modshadow_fs, pl_modshadow, true, sb, dsh);

        VkPipelineDepthStencilStateCreateInfo dbg = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dbg.depthTestEnable = VK_TRUE;
        dbg.depthWriteEnable = VK_TRUE;
        dbg.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        dbg.stencilTestEnable = VK_TRUE;
        VkStencilOpState bo = {};
        bo.compareOp = VK_COMPARE_OP_ALWAYS;
        bo.failOp = VK_STENCIL_OP_REPLACE;
        bo.passOp = VK_STENCIL_OP_REPLACE;
        bo.depthFailOp = VK_STENCIL_OP_REPLACE;
        bo.compareMask = 0xFF;
        bo.writeMask = 0xFF;
        dbg.front = bo;
        dbg.back = bo;
        pipe_bgfill = build_pipeline(modshadow_fs, pl_modshadow, true, blend_none(RGBA), dbg);
    }

    {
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
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba = blend_none(RGBA);
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyns;
        VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &color_format;
        VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pi.pNext = &rci;
        pi.stageCount = 2;
        pi.pStages = stages;
        pi.pVertexInputState = &vin;
        pi.pInputAssemblyState = &ia;
        pi.pViewportState = &vp;
        pi.pRasterizationState = &rs;
        pi.pMultisampleState = &ms;
        pi.pColorBlendState = &cb;
        pi.pDynamicState = &dy;
        pi.layout = pl_resolve;
        if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipe_resolve) != VK_SUCCESS)
            printf("dc_renderer_vk: resolve pipeline failed\n");
    }

    {
        const VkShaderStageFlags FS = VK_SHADER_STAGE_FRAGMENT_BIT;
        const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, CIS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        VkDescriptorSetLayoutBinding ab[3] = {{0, SB, 1, FS, nullptr}, {1, SB, 1, FS, nullptr}, {2, UB, 1, FS, nullptr}};
        VkDescriptorSetLayoutCreateInfo abi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        abi.bindingCount = 3;
        abi.pBindings = ab;
        vkCreateDescriptorSetLayout(ctx->device, &abi, nullptr, &dsl_oit);
        VkDescriptorSetLayoutBinding rb[5] = {{0, CIS, 1, FS, nullptr}, {1, SB, 1, FS, nullptr}, {2, SB, 1, FS, nullptr}, {3, UB, 1, FS, nullptr}, {4, CIS, 1, FS, nullptr}};
        VkDescriptorSetLayoutCreateInfo rbi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        rbi.bindingCount = 5;
        rbi.pBindings = rb;
        vkCreateDescriptorSetLayout(ctx->device, &rbi, nullptr, &dsl_oit_resolve);

        VkDescriptorSetLayout asets[2] = {dsl_tex, dsl_oit};
        VkPushConstantRange apc = {FS, 0, sizeof(FSU)};
        VkPipelineLayoutCreateInfo ali = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ali.setLayoutCount = 2;
        ali.pSetLayouts = asets;
        ali.pushConstantRangeCount = 1;
        ali.pPushConstantRanges = &apc;
        vkCreatePipelineLayout(ctx->device, &ali, nullptr, &pl_oit_append);
        VkPipelineLayoutCreateInfo rli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        rli.setLayoutCount = 1;
        rli.pSetLayouts = &dsl_oit_resolve;
        vkCreatePipelineLayout(ctx->device, &rli, nullptr, &pl_oit_resolve);

        {
            VkPipelineShaderStageCreateInfo st[2] = {};
            st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            st[0].module = snap_vs;
            st[0].pName = "main";
            st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            st[1].module = ctx->frag_shader_interlock ? snap_oit_fs : snap_oit_nolock_fs;
            st[1].pName = "main";
            printf("dc_renderer_vk: %s OIT (fragment shader interlock %s)\n",
                   ctx->frag_shader_interlock ? "tail-blend" : "drop-past-K", ctx->frag_shader_interlock ? "available" : "unavailable");
            VkVertexInputBindingDescription bind = {0, static_cast<u32>(sizeof(snap_vtx)), VK_VERTEX_INPUT_RATE_VERTEX};
            VkVertexInputAttributeDescription at[4] = {
                {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {2, 0, VK_FORMAT_R32G32B32_SFLOAT, 32}, {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 44}};
            VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            vin.vertexBindingDescriptionCount = 1;
            vin.pVertexBindingDescriptions = &bind;
            vin.vertexAttributeDescriptionCount = 4;
            vin.pVertexAttributeDescriptions = at;
            VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            ds.depthTestEnable = VK_FALSE;
            ds.depthWriteEnable = VK_FALSE;
            ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
            VkPipelineColorBlendAttachmentState cba = {};
            cba.blendEnable = VK_FALSE;
            cba.colorWriteMask = 0;
            VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &cba;
            VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dy.dynamicStateCount = 2;
            dy.pDynamicStates = dyn;
            VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
            rci.colorAttachmentCount = 1;
            rci.pColorAttachmentFormats = &color_format;
            rci.depthAttachmentFormat = depth_format;
            rci.stencilAttachmentFormat = depth_format;
            VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            pi.pNext = &rci;
            pi.stageCount = 2;
            pi.pStages = st;
            pi.pVertexInputState = &vin;
            pi.pInputAssemblyState = &ia;
            pi.pViewportState = &vp;
            pi.pRasterizationState = &rs;
            pi.pMultisampleState = &ms;
            pi.pDepthStencilState = &ds;
            pi.pColorBlendState = &cb;
            pi.pDynamicState = &dy;
            pi.layout = pl_oit_append;
            if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipe_oit_append) != VK_SUCCESS)
                printf("dc_renderer_vk: oit append pipeline failed\n");
        }
        {
            VkPipelineShaderStageCreateInfo st[2] = {};
            st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            st[0].module = resolve_vs;
            st[0].pName = "main";
            st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            st[1].module = oit_resolve_fs;
            st[1].pName = "main";
            VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState ba = blend_none(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
            VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &ba;
            VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dy.dynamicStateCount = 2;
            dy.pDynamicStates = dyn;
            VkPipelineRenderingCreateInfoKHR rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
            rci.colorAttachmentCount = 1;
            rci.pColorAttachmentFormats = &color_format;
            VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            pi.pNext = &rci;
            pi.stageCount = 2;
            pi.pStages = st;
            pi.pVertexInputState = &vin;
            pi.pInputAssemblyState = &ia;
            pi.pViewportState = &vp;
            pi.pRasterizationState = &rs;
            pi.pMultisampleState = &ms;
            pi.pColorBlendState = &cb;
            pi.pDynamicState = &dy;
            pi.layout = pl_oit_resolve;
            if (vkCreateGraphicsPipelines(ctx->device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipe_oit_resolve) != VK_SUCCESS)
                printf("dc_renderer_vk: oit resolve pipeline failed\n");
        }
        VkDescriptorPoolSize ops[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}};
        VkDescriptorPoolCreateInfo opi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        opi.maxSets = 4;
        opi.poolSizeCount = 3;
        opi.pPoolSizes = ops;
        vkCreateDescriptorPool(ctx->device, &opi, nullptr, &oit_pool);
    }

    VkDescriptorPoolSize ps[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096}
    };
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 4096;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = ps;
    vkCreateDescriptorPool(ctx->device, &dpi, nullptr, &desc_pool);

    initialized = true;
    return true;
}

void dc_renderer::ensure_vbuf(u32 bytes) {
    if (vbuf && vbuf_cap >= bytes) return;
    if (vbuf) {
        vmaDestroyBuffer(allocator, vbuf, static_cast<VmaAllocation>(vbuf_alloc));
        vbuf = nullptr;
    }
    u32 cap = 1u << 16;
    while (cap < bytes) cap <<= 1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = cap;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation a{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &bi, &aci, &vbuf, &a, &info) != VK_SUCCESS) {
        vbuf = nullptr;
        return;
    }
    vbuf_alloc = a;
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
    VkPipelineColorBlendAttachmentState b = {};
    b.blendEnable = VK_TRUE;
    b.srcColorBlendFactor = srcmap[src_instr & 7];
    b.dstColorBlendFactor = dstmap[dst_instr & 7];
    b.colorBlendOp = VK_BLEND_OP_ADD;
    b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    b.alphaBlendOp = VK_BLEND_OP_ADD;
    b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineDepthStencilStateCreateInfo d = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    d.depthTestEnable = VK_TRUE;
    d.depthWriteEnable = VK_FALSE;
    d.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    VkPipeline p = build_pipeline(snap_fs, pl_snap, true, b, d);
    if (!p) p = pipe_opaque;
    translu_pipes[key] = p;
    return p;
}

VkPipeline dc_renderer::get_opaque_pipeline(u32 depth_cmp, bool depth_write) {
    u32 key = ((depth_cmp & 7) << 1) | (depth_write ? 1 : 0);
    auto it = opaque_pipes.find(key);
    if (it != opaque_pipes.end()) return it->second;
    VkPipelineColorBlendAttachmentState b = {};
    b.blendEnable = VK_FALSE;
    b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineDepthStencilStateCreateInfo d = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    d.depthTestEnable = VK_TRUE;
    d.depthWriteEnable = depth_write ? VK_TRUE : VK_FALSE;
    d.depthCompareOp = static_cast<VkCompareOp>(depth_cmp & 7);
    VkPipeline p = build_pipeline(snap_fs, pl_snap, true, b, d);
    if (!p) p = pipe_opaque;
    opaque_pipes[key] = p;
    return p;
}

void dc_renderer::teardown() {
    if (!ctx) return;
    vkDeviceWaitIdle(ctx->device);
    wait_frame();
    if (frame_fence) {
        vkDestroyFence(ctx->device, frame_fence, nullptr);
        frame_fence = nullptr;
    }
    if (rtt_renderer) {
        rtt_renderer->teardown();
        rtt_renderer.reset();
    }
    for (auto &c : copies) if (c.buffer) vmaDestroyBuffer(allocator, c.buffer, static_cast<VmaAllocation>(c.allocation));
    copies.clear();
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
    auto kill_pipe = [&](VkPipeline &p) {
        if (p) {
            vkDestroyPipeline(ctx->device, p, nullptr);
            p = nullptr;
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
    auto kill_dsl = [&](VkDescriptorSetLayout &l) {
        if (l) {
            vkDestroyDescriptorSetLayout(ctx->device, l, nullptr);
            l = nullptr;
        }
    };
    kill_dsl(dsl_tex);
    kill_dsl(dsl_oit);
    kill_dsl(dsl_oit_resolve);
    auto kill_pl = [&](VkPipelineLayout &l) {
        if (l) {
            vkDestroyPipelineLayout(ctx->device, l, nullptr);
            l = nullptr;
        }
    };
    kill_pl(pl_snap);
    kill_pl(pl_modvol);
    kill_pl(pl_modshadow);
    kill_pl(pl_resolve);
    kill_pl(pl_oit_append);
    kill_pl(pl_oit_resolve);
    auto kill_sh = [&](VkShaderModule &m) {
        if (m) {
            vkDestroyShaderModule(ctx->device, m, nullptr);
            m = nullptr;
        }
    };
    kill_sh(snap_vs);
    kill_sh(snap_fs);
    kill_sh(modvol_fs);
    kill_sh(modshadow_fs);
    kill_sh(resolve_vs);
    kill_sh(resolve_fs);
    kill_sh(snap_oit_fs);
    kill_sh(snap_oit_nolock_fs);
    kill_sh(oit_resolve_fs);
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
#endif
