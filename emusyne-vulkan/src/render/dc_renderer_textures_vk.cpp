#include "render/dc_renderer_vk_internal.h"

#ifdef JSM_VULKAN
namespace {
const u32 rtt_view_cs_spv[] = {
#include "dc_rtt_view.comp.spv.inc"
};
constexpr size_t rtt_view_cs_bytes = sizeof(rtt_view_cs_spv);
}

void dc_renderer::upload_level(VkImage img, u32 level, u32 lw, u32 lh, const u32 *px) {
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(lw) * lh * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo baci = {};
    baci.usage = VMA_MEMORY_USAGE_AUTO;
    baci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer staging{};
    VmaAllocation salloc{};
    VmaAllocationInfo sinfo{};
    if (vmaCreateBuffer(allocator, &bi, &baci, &staging, &salloc, &sinfo) != VK_SUCCESS) return;
    memcpy(sinfo.pMappedData, px, static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, salloc, 0, bytes);

    VkCommandBuffer cb = batch_cb ? batch_cb : begin_cmd();
    img_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT, level);
    VkBufferImageCopy reg = {};
    reg.bufferRowLength = lw;
    reg.bufferImageHeight = lh;
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    reg.imageExtent = {lw, lh, 1};
    vkCmdCopyBufferToImage(cb, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    img_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, level);
    if (batch_cb) {
        batch_staging.emplace_back(staging, static_cast<void *>(salloc));
        batch_bytes += bytes;
        return;
    }
    submit_wait(cb);
    vmaDestroyBuffer(allocator, staging, salloc);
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
    VkCommandBuffer cb = batch_cb;
    batch_cb = nullptr;
    submit_wait(cb);
    for (auto &s : batch_staging) vmaDestroyBuffer(allocator, s.first, static_cast<VmaAllocation>(s.second));
    batch_staging.clear();
    batch_bytes = 0;
}

dc_renderer::vtex dc_renderer::make_texture(u32 w, u32 h, const u32 *px, u32 levels) {
    vtex t{};
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = color_format;
    ii.extent = {w, h, 1};
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocation a{};
    if (vmaCreateImage(allocator, &ii, &aci, &t.img, &a, nullptr) != VK_SUCCESS) {
        printf("[tex] make_texture vmaCreateImage FAILED w=%u h=%u levels=%u\n", w, h, levels);
        return {};
    }
    t.alloc = a;
    t.view = make_view(t.img, color_format, VK_IMAGE_ASPECT_COLOR_BIT, levels);
    upload_level(t.img, 0, w, h, px);
    return t;
}

void dc_renderer::destroy_tex(vtex &t) {
    if (t.view) {
        vkDestroyImageView(ctx->device, t.view, nullptr);
        t.view = nullptr;
    }
    if (t.img) {
        vmaDestroyImage(allocator, t.img, static_cast<VmaAllocation>(t.alloc));
        t.img = nullptr;
        t.alloc = nullptr;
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
    auto _dec0 = std::chrono::steady_clock::now();
#endif
    u32 w = 8u << tsp.tex_u_size;
    bool mip = tcw.normal.mipmapped;
    u32 h = mip ? w : (8u << tsp.tex_v_size);
    u32 levels = mip ? (tsp.tex_u_size + 3 + 1) : 1;
    std::vector<u32> px(static_cast<size_t>(w) * h);
    DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, px.data(), 0);
    vtex t = make_texture(w, h, px.data(), levels);
    if (t.img) {
        for (u32 L = 1; L < levels; L++) {
            u32 lw = w >> L;
            std::vector<u32> lpx(static_cast<size_t>(lw) * lw);
            DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, lpx.data(), L);
            upload_level(t.img, L, lw, lw, lpx.data());
        }
    } else {
        printf("dc_renderer_vk: texture create failed -> white fallback\n");
        t = white_tex;
    }
    texcache[key] = {t, hash, frame_counter, dep};
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_decode_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - _dec0) .count());
#endif
    out_view = t.view;
    return t.img;
}

dc_renderer::DecodeResult dc_renderer::decode_cpu(const DREAMCAST::HOLLY::texture_source &source, const TCW &tcw, const TSP_WORD &tsp) {
    DecodeResult r;
    r.key = (static_cast<u64>(tcw.normal.u) << 6) | (tsp.u & 0x3F);
    r.hash = DREAMCAST::HOLLY::texture_source_hash(source, tcw, tsp);
    r.dependency = DREAMCAST::HOLLY::texture_version(source, tcw, tsp);
    r.w = 8u << tsp.tex_u_size;
    bool mip = tcw.normal.mipmapped;
    r.h = mip ? r.w : (8u << tsp.tex_v_size);
    r.levels = mip ? (tsp.tex_u_size + 3 + 1) : 1;
    r.px.resize(static_cast<size_t>(r.w) * r.h);
    DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, r.px.data(), 0);
    for (u32 L = 1; L < r.levels; L++) {
        u32 lw = r.w >> L;
        r.mips.emplace_back(static_cast<size_t>(lw) * lw);
        DREAMCAST::HOLLY::decode_texture_to_rgba(source, tcw, tsp, r.mips.back().data(), L);
    }
    r.ok = true;
    return r;
}

void dc_renderer::prewarm_textures(const DREAMCAST::HOLLY::texture_source &source, const snapshot &s) {
    if (!g_work_pool.active()) {
        g_work_pool.start_default();
        if (!g_work_pool.active()) return;
    }
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    auto _p0 = std::chrono::steady_clock::now();
#endif
    struct Want { TCW tcw; TSP_WORD tsp; };
    std::vector<Want> want;
    std::unordered_set<u64> seen;
    for (i32 li = 0; li < 6; li++) for (const auto &p : s.lists[li]) {
        if (!p.pcw.texture) continue;
        u64 key = (static_cast<u64>(p.tcw.normal.u) << 6) | (p.tsp_word.u & 0x3F);
        if (!seen.insert(key).second) continue;
        auto it = texcache.find(key);
        if (it != texcache.end() && it->second.last_frame == frame_counter) continue;
        if (it != texcache.end() && !it->second.view.drawing &&
            DREAMCAST::HOLLY::texture_version(source, p.tcw, p.tsp_word) == it->second.dependency) continue;
        want.push_back({p.tcw, p.tsp_word});
    }
    if (want.empty()) return;
    std::vector<DecodeResult> results(want.size());
    g_work_pool.parallel_for(static_cast<i32>(want.size()), [&](i32 i) { results[i] = decode_cpu(source, want[i].tcw, want[i].tsp); });
    constexpr u64 STAGING_CAP = 64ull << 20;
    begin_upload_batch();
    for (auto &r : results) {
        if (batch_bytes >= STAGING_CAP) {
            end_upload_batch();
            begin_upload_batch();
        }
        if (!r.ok) continue;
        auto it = texcache.find(r.key);
        if (it != texcache.end()) {
            if (!it->second.view.drawing && it->second.hash == r.hash) {
                it->second.last_frame = frame_counter;
                it->second.dependency = r.dependency;
                continue;
            }
            if (it->second.t.img != white_tex.img) destroy_tex(it->second.t);
        }
        vtex t = make_texture(r.w, r.h, r.px.data(), r.levels);
        if (t.img) {
            for (u32 L = 1; L < r.levels && (L - 1) < r.mips.size(); L++) {
                u32 lw = r.w >> L;
                upload_level(t.img, L, lw, lw, r.mips[L - 1].data());
            }
        } else t = white_tex;
        texcache[r.key] = {t, r.hash, frame_counter, r.dependency};
    }
    end_upload_batch();
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_prewarm_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - _p0).count());
#endif
}

VkSampler dc_renderer::get_sampler(const TSP_WORD &tsp, bool mipmapped) {
    u32 cu = (tsp.clamp_uv >> 1) & 1, cv = tsp.clamp_uv & 1;
    u32 fu = (tsp.flip_uv >> 1) & 1, fv = tsp.flip_uv & 1;
    u32 lin = tsp.filter_mode != 0 ? 1 : 0, mm = mipmapped ? 1 : 0;
    u32 tri = tsp.filter_mode >= 2 ? 1 : 0;
    u32 key = (tri << 6) | (mm << 5) | (lin << 4) | (cu << 3) | (cv << 2) | (fu << 1) | fv;
    auto it = samplers.find(key);
    if (it != samplers.end()) return it->second;
    auto mode = [](u32 clamp, u32 flip) {
        return clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
             : flip ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    };
    VkFilter f = lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.minFilter = f;
    si.magFilter = f;
    si.mipmapMode = (tri && mm) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = mode(cu, fu);
    si.addressModeV = mode(cv, fv);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.minLod = 0.0f;
    si.maxLod = mipmapped ? 1000.0f : 0.0f;
    VkSampler s{};
    vkCreateSampler(ctx->device, &si, nullptr, &s);
    samplers[key] = s ? s : ctx->sampler_nearest;
    return samplers[key];
}

VkDescriptorSet dc_renderer::tex_descriptor(VkImageView view, VkSampler smp) {
    auto key = std::make_pair(view, smp);
    auto it = frame_desc.find(key);
    if (it != frame_desc.end()) return it->second;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = desc_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl_tex;
    VkDescriptorSet set{};
    if (vkAllocateDescriptorSets(ctx->device, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo di = {smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo fi = {fog_table_buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[2] = {};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w[0].dstSet = set;
    w[0].dstBinding = 0;
    w[0].descriptorCount = 1;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[0].pImageInfo = &di;
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w[1].dstSet = set;
    w[1].dstBinding = 1;
    w[1].descriptorCount = 1;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[1].pBufferInfo = &fi;
    vkUpdateDescriptorSets(ctx->device, 2, w, 0, nullptr);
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
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation a{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &bi, &aci, &view_table_buf, &a, &info) != VK_SUCCESS) {
        view_table_buf = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    view_table_alloc = a;
    std::memcpy(info.pMappedData, table.data(), static_cast<size_t>(bytes));
    vmaFlushAllocation(allocator, a, 0, bytes);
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
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 3;
    dl.pBindings = bindings;
    if (!view_cs || vkCreateDescriptorSetLayout(ctx->device, &dl, nullptr, &dsl_view) != VK_SUCCESS) return false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 7 * sizeof(u32)};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = 1;
    li.pSetLayouts = &dsl_view;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(ctx->device, &li, nullptr, &pl_view) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = view_cs;
    ci.stage.pName = "main";
    ci.layout = pl_view;
    if (vkCreateComputePipelines(ctx->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe_view) != VK_SUCCESS) {
        pipe_view = VK_NULL_HANDLE;
        return false;
    }
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * view_sets};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = view_sets;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &size;
    if (vkCreateDescriptorPool(ctx->device, &pi, nullptr, &view_pool) != VK_SUCCESS) return false;
    view_pipeline_failed = false;
    return true;
}

void dc_renderer::make_views() {
    std::vector<const rtt_view *> wanted = collect_wanted_views();
    if (wanted.empty() || !make_view_pipeline()) return;
    const VkBuffer table = view_table();
    if (!table) return;
    std::vector<std::pair<VkBuffer, VmaAllocation>> scratch;
    VkCommandBuffer cb = begin_cmd();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_view);
    u32 sets = 0;
    const auto flush = [&] {
        submit_wait(cb);
        for (auto &[buffer, allocation] : scratch) vmaDestroyBuffer(allocator, buffer, allocation);
        scratch.clear();
        vkResetDescriptorPool(ctx->device, view_pool, 0);
        sets = 0;
    };
    for (const rtt_view *v : wanted) {
        if (sets == view_sets) {
            flush();
            cb = begin_cmd();
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_view);
        }
        const guest_copy &c = *copy_of(v->copy);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(v->width) * v->height * 4;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        VkBuffer texels{};
        VmaAllocation texels_alloc{};
        if (vmaCreateBuffer(allocator, &bi, &aci, &texels, &texels_alloc, nullptr) != VK_SUCCESS) continue;
        scratch.emplace_back(texels, texels_alloc);
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = color_format;
        ii.extent = {v->width, v->height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        vtex t{};
        VmaAllocation image_alloc{};
        if (vmaCreateImage(allocator, &ii, &aci, &t.img, &image_alloc, nullptr) != VK_SUCCESS) continue;
        t.alloc = image_alloc;
        t.view = make_view(t.img, color_format, VK_IMAGE_ASPECT_COLOR_BIT);

        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = view_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl_view;
        VkDescriptorSet set{};
        vkAllocateDescriptorSets(ctx->device, &ai, &set);
        ++sets;
        write_view_descriptors(set, c, table, texels);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl_view, 0, 1, &set, 0, nullptr);
        const u32 push[7] = {v->first, v->row_stride, v->width, v->height, v->format, v->packmode, v->kval};
        vkCmdPushConstants(cb, pl_view, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vkCmdDispatch(cb, (v->width * v->height + 63) / 64, 1, 1);
        record_view_copy(cb, v, texels, t);
        auto it = texcache.find(v->texture);
        if (it != texcache.end() && it->second.t.img != white_tex.img) destroy_tex(it->second.t);
        texcache[v->texture] = {t, 0, frame_counter, {}, *v};
    }
    flush();
}

std::vector<const dc_renderer::rtt_view *> dc_renderer::collect_wanted_views() {
    std::vector<const rtt_view *> wanted;
    for (const rtt_view &v : views) {
        const auto it = texcache.find(v.texture);
        if (it != texcache.end() && it->second.view == v) {
            it->second.last_frame = frame_counter;
            continue;
        }
        const guest_copy *c = copy_of(v.copy);
        const u64 last = static_cast<u64>(v.first) + static_cast<u64>(v.height - 1) * v.row_stride + v.width;
        if (!c || c->drawing != v.drawing || !v.width || !v.height || last * 4 > c->bytes || v.format > 2 ||
            v.packmode > 3) {
            static bool told;
            if (!told) std::fprintf(stderr, "[dc] a texture's view of render %llu is not in its copy; it decodes VRAM\n",
                                    static_cast<unsigned long long>(v.drawing));
            told = true;
            continue;
        }
        wanted.push_back(&v);
    }
    return wanted;
}

void dc_renderer::write_view_descriptors(VkDescriptorSet set, const guest_copy &c, VkBuffer table, VkBuffer texels) {
    const VkDescriptorBufferInfo infos[3] = {{c.buffer, 0, VK_WHOLE_SIZE}, {table, 0, VK_WHOLE_SIZE}, {texels, 0, VK_WHOLE_SIZE}};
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

void dc_renderer::record_view_copy(VkCommandBuffer cb, const rtt_view *v, VkBuffer texels, const vtex &t) {
    VkBufferMemoryBarrier made{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    made.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    made.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    made.srcQueueFamilyIndex = made.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    made.buffer = texels;
    made.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &made,
                         0, nullptr);
    img_barrier(cb, t.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region = {};
    region.bufferRowLength = v->width;
    region.bufferImageHeight = v->height;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {v->width, v->height, 1};
    vkCmdCopyBufferToImage(cb, texels, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    img_barrier(cb, t.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

#endif
