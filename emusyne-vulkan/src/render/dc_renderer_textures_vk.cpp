#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
namespace {
const u32 rtt_view_cs_spv[] = {
#include "dc_rtt_view.comp.spv.inc"
};
constexpr size_t rtt_view_cs_bytes = sizeof(rtt_view_cs_spv);
}

void dc_renderer::upload_level(VkImage img, u32 level, u32 level_w, u32 level_h, const u32 *pixels) {
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(level_w) * level_h * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation staging_alloc{};
    VmaAllocationInfo staging_info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &baci, &staging, &staging_alloc, &staging_info) != VK_SUCCESS) return;
    memcpy(staging_info.pMappedData, pixels, static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, staging_alloc, 0, bytes);

    VkCommandBuffer cmd = batch_cb ? batch_cb : begin_cmd();
    img_barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT, level);
    VkBufferImageCopy region = {};
    region.bufferRowLength = level_w;
    region.bufferImageHeight = level_h;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    region.imageExtent = {level_w, level_h, 1};
    vkCmdCopyBufferToImage(cmd, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    img_barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, level);
    if (batch_cb) {
        batch_staging.emplace_back(staging, static_cast<void *>(staging_alloc));
        batch_bytes += bytes;
        return;
    }
    submit_wait(cmd);
    vmaDestroyBuffer(allocator, staging, staging_alloc);
}

void dc_renderer::begin_upload_batch()
{
    if (batch_cb) return;
    batch_cb = begin_cmd();
    batch_bytes = 0;
}

void dc_renderer::end_upload_batch()
{
    if (!batch_cb) return;
    VkCommandBuffer cmd = batch_cb;
    batch_cb = nullptr;
    submit_wait(cmd);
    for (auto &staged : batch_staging) vmaDestroyBuffer(allocator, staged.first, static_cast<VmaAllocation>(staged.second));
    batch_staging.clear();
    batch_bytes = 0;
}

dc_renderer::vtex dc_renderer::make_texture(u32 w, u32 h, const u32 *pixels, u32 levels) {
    vtex tex{};
    VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = color_format;
    image_info.extent = {w, h, 1};
    image_info.mipLevels = levels;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation allocation{};
    if (vmaCreateImage(allocator, &image_info, &aci, &tex.img, &allocation, nullptr) != VK_SUCCESS) {
        printf("[tex] make_texture vmaCreateImage FAILED w=%u h=%u levels=%u\n", w, h, levels);
        return {};
    }
    tex.alloc = allocation;
    tex.view = make_view(tex.img, color_format, VK_IMAGE_ASPECT_COLOR_BIT, levels);
    upload_level(tex.img, 0, w, h, pixels);
    return tex;
}

void dc_renderer::destroy_tex(vtex &tex) {
    if (tex.view) {
        vkDestroyImageView(ctx->device, tex.view, nullptr);
        tex.view = nullptr;
    }
    if (tex.img) {
        vmaDestroyImage(allocator, tex.img, static_cast<VmaAllocation>(tex.alloc));
        tex.img = nullptr;
        tex.alloc = nullptr;
    }
}

VkImage dc_renderer::get_texture(const DREAMCAST::HOLLY::texture_source &source, const TCW &tcw, const TSP_WORD &tsp, VkImageView &out_view) {
    u64 key = (static_cast<u64>(tcw.normal.u) << 6) | (tsp.u & 0x3F);
    auto it = texcache.find(key);
    if (it != texcache.end() && it->second.last_frame == frame_counter) {
        out_view = it->second.t.view;
        return it->second.t.img;
    }
    const bool decoded = it != texcache.end() && !it->second.view.drawing;
    if (decoded && DREAMCAST::HOLLY::texture_version(source, tcw, tsp) == it->second.dependency) {
        it->second.last_frame = frame_counter;
        out_view = it->second.t.view;
        return it->second.t.img;
    }
    u64 hash = DREAMCAST::HOLLY::texture_source_hash(source, tcw, tsp);
    const auto dep = DREAMCAST::HOLLY::texture_version(source, tcw, tsp);
    if (it != texcache.end()) {
        if (decoded && it->second.hash == hash) {
            it->second.last_frame = frame_counter;
            it->second.dependency = dep;
            out_view = it->second.t.view;
            return it->second.t.img;
        }
        if (it->second.t.img != white_tex.img) destroy_tex(it->second.t);
    }
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto decode_start = std::chrono::steady_clock::now();
#endif
    u32 w = 8u << tsp.tex_u_size;
    bool mip = tcw.normal.mipmapped;
    u32 h = mip ? w : (8u << tsp.tex_v_size);
    u32 levels = mip ? (tsp.tex_u_size + 3 + 1) : 1;
    std::vector<u32> pixels(static_cast<size_t>(w) * h);
    DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, pixels.data(), 0);
    vtex tex = make_texture(w, h, pixels.data(), levels);
    if (tex.img) {
        for (u32 L = 1; L < levels; L++) {
            u32 level_w = w >> L;
            std::vector<u32> level_pixels(static_cast<size_t>(level_w) * level_w);
            DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, level_pixels.data(), L);
            upload_level(tex.img, L, level_w, level_w, level_pixels.data());
        }
    } else {
        printf("dc_renderer_vk: texture create failed -> white fallback\n");
        tex = white_tex;
    }
    texcache[key] = {tex, hash, frame_counter, dep};
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_decode_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - decode_start) .count());
#endif
    out_view = tex.view;
    return tex.img;
}

dc_renderer::DecodeResult dc_renderer::decode_cpu(const DREAMCAST::HOLLY::texture_source &source, const TCW &tcw, const TSP_WORD &tsp) {
    DecodeResult result;
    result.key = (static_cast<u64>(tcw.normal.u) << 6) | (tsp.u & 0x3F);
    result.hash = DREAMCAST::HOLLY::texture_source_hash(source, tcw, tsp);
    result.dependency = DREAMCAST::HOLLY::texture_version(source, tcw, tsp);
    result.w = 8u << tsp.tex_u_size;
    bool mip = tcw.normal.mipmapped;
    result.h = mip ? result.w : (8u << tsp.tex_v_size);
    result.levels = mip ? (tsp.tex_u_size + 3 + 1) : 1;
    result.px.resize(static_cast<size_t>(result.w) * result.h);
    DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, result.px.data(), 0);
    for (u32 L = 1; L < result.levels; L++) {
        u32 level_w = result.w >> L;
        result.mips.emplace_back(static_cast<size_t>(level_w) * level_w);
        DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, result.mips.back().data(), L);
    }
    result.ok = true;
    return result;
}

void dc_renderer::prewarm_textures(const DREAMCAST::HOLLY::texture_source &source, const snapshot &pass) {
    if (!g_work_pool.active()) {
        g_work_pool.start_default();
        if (!g_work_pool.active()) return;
    }
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto prewarm_start = std::chrono::steady_clock::now();
#endif
    struct Want { TCW tcw; TSP_WORD tsp; };
    std::vector<Want> want;
    std::unordered_set<u64> seen;
    for (i32 li = 0; li < 6; li++) for (const auto &poly : pass.lists[li]) {
        if (!poly.pcw.texture) continue;
        u64 key = (static_cast<u64>(poly.tcw.normal.u) << 6) | (poly.tsp_word.u & 0x3F);
        if (!seen.insert(key).second) continue;
        auto it = texcache.find(key);
        if (it != texcache.end() && it->second.last_frame == frame_counter) continue;
        if (it != texcache.end() && !it->second.view.drawing &&
            DREAMCAST::HOLLY::texture_version(source, poly.tcw, poly.tsp_word) == it->second.dependency) continue;
        want.push_back({poly.tcw, poly.tsp_word});
    }
    if (want.empty()) return;
    std::vector<DecodeResult> results(want.size());
    g_work_pool.parallel_for(static_cast<i32>(want.size()), [&](i32 i) { results[i] = decode_cpu(source, want[i].tcw, want[i].tsp); });
    constexpr u64 STAGING_CAP = 64ull << 20;
    begin_upload_batch();
    for (auto &result : results) {
        if (batch_bytes >= STAGING_CAP) {
            end_upload_batch();
            begin_upload_batch();
        }
        if (!result.ok) continue;
        auto it = texcache.find(result.key);
        if (it != texcache.end()) {
            if (!it->second.view.drawing && it->second.hash == result.hash) {
                it->second.last_frame = frame_counter;
                it->second.dependency = result.dependency;
                continue;
            }
            if (it->second.t.img != white_tex.img) destroy_tex(it->second.t);
        }
        vtex tex = make_texture(result.w, result.h, result.px.data(), result.levels);
        if (tex.img) {
            for (u32 L = 1; L < result.levels && (L - 1) < result.mips.size(); L++) {
                u32 level_w = result.w >> L;
                upload_level(tex.img, L, level_w, level_w, result.mips[L - 1].data());
            }
        } else tex = white_tex;
        texcache[result.key] = {tex, result.hash, frame_counter, result.dependency};
    }
    end_upload_batch();
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_prewarm_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prewarm_start).count());
#endif
}

VkSampler dc_renderer::get_sampler(const TSP_WORD &tsp, bool mipmapped) {
    u32 clamp_u = (tsp.clamp_uv >> 1) & 1, clamp_v = tsp.clamp_uv & 1;
    u32 flip_u = (tsp.flip_uv >> 1) & 1, flip_v = tsp.flip_uv & 1;
    u32 bilinear = tsp.filter_mode != 0 ? 1 : 0, mip_bit = mipmapped ? 1 : 0;
    u32 trilinear = tsp.filter_mode >= 2 ? 1 : 0;
    u32 key = (trilinear << 6) | (mip_bit << 5) | (bilinear << 4) | (clamp_u << 3) | (clamp_v << 2) | (flip_u << 1) | flip_v;
    auto it = samplers.find(key);
    if (it != samplers.end()) return it->second;
    auto mode = [](u32 clamp, u32 flip) {
        return clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
             : flip   ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    };
    VkFilter filter = bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerCreateInfo sampler_info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.minFilter = filter;
    sampler_info.magFilter = filter;
    sampler_info.mipmapMode = (trilinear && mip_bit) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = mode(clamp_u, flip_u);
    sampler_info.addressModeV = mode(clamp_v, flip_v);
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.minLod = 0.0f;
    sampler_info.maxLod = mipmapped ? 1000.0f : 0.0f;
    VkSampler sampler{};
    vkCreateSampler(ctx->device, &sampler_info, nullptr, &sampler);
    samplers[key] = sampler ? sampler : ctx->sampler_nearest;
    return samplers[key];
}

VkDescriptorSet dc_renderer::tex_descriptor(VkImageView view, VkSampler smp) {
    auto key = std::make_pair(view, smp);
    auto it = frame_desc.find(key);
    if (it != frame_desc.end()) return it->second;
    VkDescriptorSetAllocateInfo alloc_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc_info.descriptorPool = desc_pool;
    alloc_info.descriptorSetCount = 1;
    alloc_info.pSetLayouts = &dsl_tex;
    VkDescriptorSet set{};
    if (vkAllocateDescriptorSets(ctx->device, &alloc_info, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo image_desc = {smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo fog_desc = {fog_table_buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2] = {};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &image_desc;
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &fog_desc;
    vkUpdateDescriptorSets(ctx->device, 2, writes, 0, nullptr);
    frame_desc[key] = set;
    return set;
}


VkBuffer dc_renderer::view_table() {
    if (owner) return owner->view_table();
    if (view_table_buf) return view_table_buf;
    std::vector<u8> memory(static_cast<size_t>(8) << 20);
    for (u32 v = 0; v < 65536; ++v) {
        memory[static_cast<size_t>(v) * 2] = static_cast<u8>(v);
        memory[static_cast<size_t>(v) * 2 + 1] = static_cast<u8>(v >> 8);
    }
    const DREAMCAST::HOLLY::texture_source source{memory.data(), nullptr, nullptr, nullptr, 0, 0};
    std::vector<u32> table(static_cast<size_t>(3) * 65536);
    for (u32 format = 0; format < 3; ++format) {
        TCW tcw{};
        tcw.normal.pixel_format = format;
        tcw.normal.scan_order = 1;
        TSP_WORD tsp{};
        tsp.tex_u_size = tsp.tex_v_size = 5;
        DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, table.data() + static_cast<size_t>(format) * 65536, 0);
    }
    const VkDeviceSize bytes = table.size() * 4;
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &view_table_buf, &allocation, &info) != VK_SUCCESS) {
        view_table_buf = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    view_table_alloc = allocation;
    std::memcpy(info.pMappedData, table.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, allocation, 0, bytes);
    return view_table_buf;
}

bool dc_renderer::make_view_pipeline() {
    if (pipe_view) return true;
    if (view_pipeline_failed) return false;
    view_pipeline_failed = true;
    view_cs = load_spv(rtt_view_cs_spv, rtt_view_cs_bytes);
    VkDescriptorSetLayoutBinding bindings[3]{};
    for (u32 i = 0; i < 3; ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set_layout_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_layout_info.bindingCount = 3;
    set_layout_info.pBindings = bindings;
    if (!view_cs || vkCreateDescriptorSetLayout(ctx->device, &set_layout_info, nullptr, &dsl_view) != VK_SUCCESS) return false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 7 * sizeof(u32)};
    VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &dsl_view;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(ctx->device, &layout_info, nullptr, &pl_view) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.module = view_cs;
    pipeline_info.stage.pName = "main";
    pipeline_info.layout = pl_view;
    if (vkCreateComputePipelines(ctx->device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipe_view) != VK_SUCCESS) {
        pipe_view = VK_NULL_HANDLE;
        return false;
    }
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * view_sets};
    VkDescriptorPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = view_sets;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &size;
    if (vkCreateDescriptorPool(ctx->device, &pool_info, nullptr, &view_pool) != VK_SUCCESS) return false;
    view_pipeline_failed = false;
    return true;
}

void dc_renderer::make_views() {
    std::vector<const rtt_view *> wanted = collect_wanted_views();
    if (wanted.empty() || !make_view_pipeline()) return;
    const VkBuffer table = view_table();
    if (!table) return;
    std::vector<std::pair<VkBuffer, VmaAllocation>> scratch;
    VkCommandBuffer cmd = begin_cmd();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_view);
    u32 sets = 0;
    const auto flush = [&] {
        submit_wait(cmd);
        for (auto &[buffer, allocation] : scratch) vmaDestroyBuffer(allocator, buffer, allocation);
        scratch.clear();
        vkResetDescriptorPool(ctx->device, view_pool, 0);
        sets = 0;
    };
    for (const rtt_view *view : wanted) {
        if (sets == view_sets) {
            flush();
            cmd = begin_cmd();
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_view);
        }
        const guest_copy &source_copy = *copy_of(view->copy);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(view->width) * view->height * 4;
        VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer_info.size = bytes;
        buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        VkBuffer texels{};
        VmaAllocation texels_alloc{};
        if (vmaCreateBuffer(allocator, &buffer_info, &aci, &texels, &texels_alloc, nullptr) != VK_SUCCESS) continue;
        scratch.emplace_back(texels, texels_alloc);
        VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image_info.imageType = VK_IMAGE_TYPE_2D;
        image_info.format = color_format;
        image_info.extent = {view->width, view->height, 1};
        image_info.mipLevels = 1;
        image_info.arrayLayers = 1;
        image_info.samples = VK_SAMPLE_COUNT_1_BIT;
        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        vtex tex{};
        VmaAllocation image_alloc{};
        if (vmaCreateImage(allocator, &image_info, &aci, &tex.img, &image_alloc, nullptr) != VK_SUCCESS) continue;
        tex.alloc = image_alloc;
        tex.view = make_view(tex.img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);

        VkDescriptorSetAllocateInfo alloc_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc_info.descriptorPool = view_pool;
        alloc_info.descriptorSetCount = 1;
        alloc_info.pSetLayouts = &dsl_view;
        VkDescriptorSet set{};
        vkAllocateDescriptorSets(ctx->device, &alloc_info, &set);
        ++sets;
        write_view_descriptors(set, source_copy, table, texels);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_view, 0, 1, &set, 0, nullptr);
        const u32 push[7] = {view->first, view->row_stride, view->width, view->height, view->format, view->packmode, view->kval};
        vkCmdPushConstants(cmd, pl_view, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vkCmdDispatch(cmd, (view->width * view->height + 63) / 64, 1, 1);
        record_view_copy(cmd, view, texels, tex);
        auto it = texcache.find(view->texture);
        if (it != texcache.end() && it->second.t.img != white_tex.img) destroy_tex(it->second.t);
        texcache[view->texture] = {tex, 0, frame_counter, {}, *view};
    }
    flush();
}

std::vector<const dc_renderer::rtt_view *> dc_renderer::collect_wanted_views() {
    std::vector<const rtt_view *> wanted;
    for (const rtt_view &view : views) {
        const auto it = texcache.find(view.texture);
        if (it != texcache.end() && it->second.view == view) {
            it->second.last_frame = frame_counter;
            continue;
        }
        const guest_copy *source_copy = copy_of(view.copy);
        const u64 last = static_cast<u64>(view.first) + static_cast<u64>(view.height - 1) * view.row_stride + view.width;
        if (!source_copy || source_copy->drawing != view.drawing || !view.width || !view.height || last * 4 > source_copy->bytes || view.format > 2 ||
            view.packmode > 3) {
            static bool told;
            if (!told) std::fprintf(stderr, "[dc] a texture's view of render %llu is not in its copy; it decodes VRAM\n",
                                    static_cast<unsigned long long>(view.drawing));
            told = true;
            continue;
        }
        wanted.push_back(&view);
    }
    return wanted;
}

void dc_renderer::write_view_descriptors(VkDescriptorSet set, const guest_copy &source_copy, VkBuffer table, VkBuffer texels) {
    const VkDescriptorBufferInfo infos[3] = {{source_copy.buffer, 0, VK_WHOLE_SIZE}, {table, 0, VK_WHOLE_SIZE}, {texels, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[3]{};
    for (u32 i = 0; i < 3; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(ctx->device, 3, writes, 0, nullptr);
}

void dc_renderer::record_view_copy(VkCommandBuffer cmd, const rtt_view *view, VkBuffer texels, const vtex &tex) {
    VkBufferMemoryBarrier made{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    made.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    made.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    made.srcQueueFamilyIndex = made.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    made.buffer = texels;
    made.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &made,
                         0, nullptr);
    img_barrier(cmd, tex.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = view->width;
    region.bufferImageHeight = view->height;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {view->width, view->height, 1};
    vkCmdCopyBufferToImage(cmd, texels, tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    img_barrier(cmd, tex.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

#endif
