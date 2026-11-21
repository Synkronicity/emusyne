#include "render/dc_renderer_vk_internal.h"
#include "helpers/test_env.h"

#ifdef JSM_VULKAN
dc_renderer::guest_copy *dc_renderer::copy_for(u32 copy, u64 bytes) {
    if (copy == no_copy || owner) return nullptr;
    if (copy >= copies.size()) copies.resize(static_cast<size_t>(copy) + 1);
    guest_copy &entry = copies[copy];
    if (entry.buffer && entry.bytes >= bytes) return &entry;
    if (entry.buffer) {
        wait_frame();
        vmaDestroyBuffer(allocator, entry.buffer, static_cast<VmaAllocation>(entry.allocation));
    }
    entry = {};
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_info, &aci, &entry.buffer, &allocation, &info) != VK_SUCCESS) {
        entry = {};
        return nullptr;
    }
    entry.allocation = allocation;
    entry.pixels = static_cast<u32 *>(info.pMappedData);
    entry.bytes = bytes;
    return &entry;
}

const dc_renderer::guest_copy *dc_renderer::copy_of(u32 copy) const {
    const std::vector<guest_copy> &all = owner ? owner->copies : copies;
    return copy < all.size() && all[copy].buffer ? &all[copy] : nullptr;
}

void dc_renderer::render_display(const snapshot &pass, const u32 *seed, u32 *out, u32 copy, u64 drawing) {
    guest_copy *guest = out ? copy_for(copy, static_cast<u64>(640) * 480 * 4) : nullptr;
    if (guest) guest->drawing = drawing;
    if (!render_pass_internal(pass, false, seed, guest, out) || (out && !guest))
        if (out && !read_guest_rgba(out)) std::memset(out, 0, static_cast<size_t>(640) * 480 * 4);
}

void dc_renderer::render_rtt(const snapshot &pass, u32 *out, u32 copy, u64 drawing) {
    const u32 w = std::clamp(pass.fb_w, 1u, 2048u);
    const u32 h = std::clamp(pass.fb_h, 1u, 2048u);
    guest_copy *guest = copy_for(copy, static_cast<u64>(w) * h * 4);
    const auto keep = [&] {
        if (!guest) return;
        std::memcpy(guest->pixels, out, static_cast<size_t>(w) * h * 4);
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(guest->allocation), 0, VK_WHOLE_SIZE);
        guest->drawing = drawing;
    };
    if (!rtt_renderer) {
        auto renderer = std::make_unique<dc_renderer>();
        renderer->vram_store = vram_store;
        renderer->version_store = version_store;
        renderer->owner = this;
        if (!renderer->setup(ctx, w, h)) {
            renderer->teardown();
            std::memset(out, 0, static_cast<size_t>(w) * h * 4);
            keep();
            return;
        }
        rtt_renderer = std::move(renderer);
    }
    wait_frame();
    rtt_renderer->set_render_size(w, h);
    rtt_renderer->views = views;
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    const u64 gpu0 = rtt_renderer->dbg_gpuexec_ns, submits0 = rtt_renderer->dbg_submits;
    const u64 decode0 = rtt_renderer->dbg_decode_ns, prewarm0 = rtt_renderer->dbg_prewarm_ns;
    const u64 pipe0 = rtt_renderer->dbg_pipe_ns, pipes0 = rtt_renderer->dbg_pipes;
#endif
    rtt_renderer->render_pass_internal(pass, true, nullptr);
    const std::vector<u32> &drawn = rtt_renderer->fb_pixels;
    const u32 drawn_w = std::min(w, rtt_renderer->width), drawn_h = std::min(h, rtt_renderer->height);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            out[static_cast<size_t>(y) * w + x] = (x < drawn_w && y < drawn_h && drawn.size() >= static_cast<size_t>(drawn_w) * drawn_h) ? drawn[static_cast<size_t>(y) * drawn_w + x] : 0;
    keep();
#if DC_SUBSYS_TIMING || DC_RENDER_DIAG
    dbg_gpuexec_ns += rtt_renderer->dbg_gpuexec_ns - gpu0;
    dbg_submits += rtt_renderer->dbg_submits - submits0;
    dbg_decode_ns += rtt_renderer->dbg_decode_ns - decode0;
    dbg_prewarm_ns += rtt_renderer->dbg_prewarm_ns - prewarm0;
    dbg_pipe_ns += rtt_renderer->dbg_pipe_ns - pipe0;
    dbg_pipes += rtt_renderer->dbg_pipes - pipes0;
#endif
}

bool dc_renderer::render_pass_internal(const snapshot &pass, bool to_vram, const u32 *seed, const guest_copy *copy,
                                           u32 *out) {
    if (!initialized) return false;
    wait_frame();
    reconfigure();
    // FB_X/Y_CLIP pixel-writeback window: a degenerate window means the CORE writes nothing to the framebuffer.
    if (!to_vram && pass.writes_nothing()) return false;
    const DREAMCAST::HOLLY::texture_source textures = textures_for(pass);

    frame_counter++;
    memcpy(fog_table_map, pass.regs.fog_table, sizeof(pass.regs.fog_table));
    vmaFlushAllocation(allocator, static_cast<VmaAllocation>(fog_table_alloc), 0, sizeof(pass.regs.fog_table));
    for (auto it = texcache.begin(); it != texcache.end();) {
        if (frame_counter - it->second.last_frame > 64) {
            if (it->second.t.img != white_tex.img) destroy_tex(it->second.t);
            it = texcache.erase(it);
        } else ++it;
    }
    make_views();
#if DC_RENDER_DIAG
    auto render_start = std::chrono::steady_clock::now();
    u64 prewarm_ns_before = dbg_prewarm_ns, decode_ns_before = dbg_decode_ns, pipe_ns_before = dbg_pipe_ns, pipes_before = dbg_pipes;
    u64 submits_before = dbg_submits, gpuexec_ns_before = dbg_gpuexec_ns;
#endif
    prewarm_textures(textures, pass);
    const f32 fb_w = pass.fb_w ? static_cast<f32>(pass.fb_w) : 640.0f;
    const f32 fb_h = pass.fb_h ? static_cast<f32>(pass.fb_h) : 480.0f;
    const f32 ndc_w = fb_w * (pass.hscale ? 2.0f : 1.0f);
    const f32 clip_xmul = pass.hscale ? 0.5f : 1.0f;

    auto finite = [](f32 value) { return value < 1e30f && value > -1e30f; };
    f32 max_z = 0.0f;
    for (i32 list_index : {0, 4, 2}) for (const auto &poly : pass.lists[list_index]) for (u32 i = 0; i < 3; i++)
        if (finite(poly.vtx[i].z) && poly.vtx[i].z > max_z) max_z = poly.vtx[i].z;
    if (max_z <= 0.0f) max_z = 1.0f;

    struct DrawItem {
        u32 voff;
        VkImageView view;
        VkSampler smp;
        VkPipeline pipe;
        FSU u;
        u8 clip_mode;
        u16 cx0, cy0, cx1, cy1;
    };
    std::vector<snap_vtx> verts;
    std::vector<DrawItem> items;

    auto emit = [&](const POLY &poly, bool translu, bool atest) {
        for (u32 i = 0; i < 3; i++)
            if (!finite(poly.vtx[i].x) || !finite(poly.vtx[i].y) || !finite(poly.vtx[i].z)) return;
        {
            const auto &a = poly.vtx[0], &b = poly.vtx[1], &c = poly.vtx[2];
            f32 area = (a.x - c.x) * (b.y - c.y) - (a.y - c.y) * (b.x - c.x);
            if (pass.regs.cull_tri(area, poly.isp_tsp_word.culling_mode)) return;
        }
        u32 fog_mode = poly.tsp_word.fog_ctrl;
        u32 fog_color = (fog_mode == 1) ? pass.regs.fog_col_vert : pass.regs.fog_col_ram;
        VkImageView view = white_tex.view;
        VkSampler smp = ctx->sampler_nearest;
        i32 fog_exp = static_cast<i32>(static_cast<i8>(pass.regs.fog_density & 0xFF));
        f32 fog_density = (((pass.regs.fog_density >> 8) & 0xFF) / 128.0f) * powf(2.0f, static_cast<f32>(fog_exp));
        FSU fragment_state = {0, 0, atest ? 1 : 0, pass.regs.pt_alpha_ref / 255.0f, static_cast<i32>(poly.pcw.offset),
                  ((fog_color >> 16) & 0xFF) / 255.0f, ((fog_color >> 8) & 0xFF) / 255.0f, (fog_color & 0xFF) / 255.0f,
                  0, 0, 0, 0, 0,
                  static_cast<i32>(fog_mode), fog_density};
        const bool bump = poly.pcw.texture && poly.tcw.normal.pixel_format == 4;
        if (poly.pcw.texture) {
            get_texture(textures, poly.tcw, poly.tsp_word, view);
            smp = get_sampler(poly.tsp_word, poly.tcw.normal.mipmapped);
            fragment_state.tex_en = 1;
            fragment_state.shading = static_cast<i32>(poly.tsp_word.tex_shading_instruction);
            fragment_state.bump = bump ? 1 : 0;
        }
        const bool zwrite = !poly.isp_tsp_word.z_write_disable;
        VkPipeline pipe = translu ? get_translu_pipeline(poly.tsp_word.SRC_alpha_instr, poly.tsp_word.DST_alpha_instr)
                                  : get_opaque_pipeline(static_cast<u32>(poly.isp_tsp_word.depth_compare_mode), zwrite);
        if (translu) fragment_state.blend_id = static_cast<i32>(((poly.tsp_word.SRC_alpha_instr & 7) << 3) | (poly.tsp_word.DST_alpha_instr & 7));
        u32 voff = static_cast<u32>(verts.size());
        for (u32 i = 0; i < 3; i++) {
            const auto &vertex = poly.vtx[i];
            f32 ndcx = (vertex.x / ndc_w) * 2.0f - 1.0f;
            f32 ndcy = 1.0f - (vertex.y / fb_h) * 2.0f;
            f32 depth = vertex.z / max_z;
            if (depth < 0) depth = 0;
            if (depth > 1) depth = 1;
            verts.push_back({ndcx, ndcy, depth, 1.0f, vertex.r, vertex.g, vertex.b, vertex.a, vertex.u * vertex.z, vertex.v * vertex.z, vertex.z,
                              vertex.offset.r, vertex.offset.g, vertex.offset.b, vertex.offset.a});
        }
        items.push_back({voff, view, smp, pipe, fragment_state, poly.user_clip_mode, poly.clip_x0, poly.clip_y0, poly.clip_x1, poly.clip_y1});
    };

    for (const auto &poly : pass.lists[0]) emit(poly, false, false);
    for (const auto &poly : pass.lists[4]) emit(poly, false, true);
    const u32 opaque_pt_items = static_cast<u32>(items.size());
    std::vector<const POLY *> sorted;
    sorted.reserve(pass.lists[2].size());
    for (const auto &poly : pass.lists[2]) sorted.push_back(&poly);
    std::stable_sort(sorted.begin(), sorted.end(), [](const POLY *lhs, const POLY *rhs) {
        return (lhs->vtx[0].z + lhs->vtx[1].z + lhs->vtx[2].z) < (rhs->vtx[0].z + rhs->vtx[1].z + rhs->vtx[2].z);
    });
    for (const POLY *poly_ptr : sorted) emit(*poly_ptr, true, false);

    const bool mv_enable = true;
    const f32 mv_scale = (pass.regs.shad_scale & 0xFF) / 256.0f;
    struct MVSeg { u32 voff, vcount; bool or_mode, closes, excl; };
    std::vector<MVSeg> mv1_segs, mv3_segs;
    u32 quad_voff = 0;
    auto append_mv = [&](u32 list, std::vector<MVSeg> &segs) {
        std::vector<MODVOL_GROUP> fallback;
        const auto *groups = &pass.modvol_groups[list];
        if (groups->empty() && !pass.lists[list].empty()) {
            fallback.push_back({static_cast<u8>(list), 0, static_cast<u32>(pass.lists[list].size()),
                                 pass.lists[list][0].pcw, pass.lists[list][0].isp_tsp_word});
            groups = &fallback;
        }
        for (const auto &group : *groups) {
            u32 first = group.first;
            u32 end = group.first + group.count;
            if (first >= pass.lists[list].size()) continue;
            if (end > pass.lists[list].size()) end = static_cast<u32>(pass.lists[list].size());
            u32 voff = static_cast<u32>(verts.size());
            for (u32 j = first; j < end; j++) {
                const auto &poly = pass.lists[list][j];
                const auto &a = poly.vtx[0], &b = poly.vtx[1], &c = poly.vtx[2];
                f32 area = (a.x - c.x) * (b.y - c.y) - (a.y - c.y) * (b.x - c.x);
                if (pass.regs.cull_tri(area, group.isp.culling_mode)) continue;
                for (u32 i = 0; i < 3; i++) {
                    const auto &vertex = poly.vtx[i];
                    f32 ndcx = (vertex.x / ndc_w) * 2.0f - 1.0f;
                    f32 ndcy = 1.0f - (vertex.y / fb_h) * 2.0f;
                    f32 depth = vertex.z / max_z;
                    if (depth < 0) depth = 0;
                    if (depth > 1) depth = 1;
                    verts.push_back({ndcx, ndcy, depth, 1.0f, 0, 0, 0, 0, 0, 0, vertex.z, 0, 0, 0, 0});
                }
            }
            u32 vcount = static_cast<u32>(verts.size()) - voff;
            u32 instr = group.isp.depth_compare_mode;
            bool closes = instr == 1 || instr == 2;
            if (vcount || closes) segs.push_back({voff, vcount, !group.pcw.volume && instr > 0, closes, instr == 2});
        }
    };
    // Intel GPUs, Iris Plus 640 on Windows: the fast clear left tiles that a later blend read back wrong.
    // A draw leaves no fast-cleared tile behind.
    static const bool bg_draw = [this] {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(ctx->phys, &props);
        const char *env = test_env("DC_VK_BG_DRAW");
        const bool on = env ? atoi(env) != 0 : props.vendorID == 0x8086;
        if (on) printf("[dc-vk] background, depth and stencil written by a full-screen draw, not load-op clears (%s)\n",
                       env ? "DC_VK_BG_DRAW" : "Intel GPU");
        return on;
    }();
    const bool has_mv = mv_enable && (!pass.lists[1].empty() || !pass.lists[3].empty());
    if (has_mv) {
        if (!pass.lists[1].empty()) append_mv(1, mv1_segs);
        if (!pass.lists[3].empty()) append_mv(3, mv3_segs);
    }
    if (has_mv || bg_draw) {
        quad_voff = static_cast<u32>(verts.size());
        const f32 quad_x[6] = {-1, 1, -1, -1, 1, 1}, quad_y[6] = {-1, -1, 1, 1, -1, 1};
        for (i32 i = 0; i < 6; i++) verts.push_back({quad_x[i], quad_y[i], 0.0f, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    }

    const u32 bytes = static_cast<u32>(verts.size() * sizeof(snap_vtx));
    ensure_vbuf(bytes ? bytes : 64);
    if (!vbuf) return false;
    if (bytes) {
        memcpy(vbuf_map, verts.data(), bytes);
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(vbuf_alloc), 0, bytes);
    }

    vkResetDescriptorPool(ctx->device, desc_pool, 0);
    frame_desc.clear();

    u32 target_w = width, target_h = height, target_ss = ssaa;
    if (to_vram) {
        target_w = static_cast<u32>(fb_w);
        target_h = static_cast<u32>(fb_h);
        target_ss = 1;
        if (target_w > width) {
            printf("dc_renderer: RTT %ux%u exceeds %ux%u target; clamping\n", target_w, target_h, width, height);
            target_w = width;
        }
        if (target_h > height) target_h = height;
    }
    const i32 pixel_w = static_cast<i32>(target_w * target_ss), pixel_h = static_cast<i32>(target_h * target_ss);
    const f32 scale_x = pixel_w / fb_w, scale_y = pixel_h / fb_h;

    // Partial FB_X/Y_CLIP writeback window: the persisting content outside the window is the framebuffer
    // at the write address.
    const bool wb_clip = !to_vram &&
        (pass.clip_x0 > 0 || pass.clip_y0 > 0 || static_cast<f32>(pass.clip_x1 + 1) < fb_w || static_cast<f32>(pass.clip_y1 + 1) < fb_h);
    i32 window_x0 = 0, window_y0 = 0, window_x1 = pixel_w, window_y1 = pixel_h;
    if (wb_clip) {
        window_x0 = static_cast<i32>(pass.clip_x0 * scale_x);
        window_y0 = static_cast<i32>(pass.clip_y0 * scale_y);
        window_x1 = static_cast<i32>((pass.clip_x1 + 1) * scale_x);
        window_y1 = static_cast<i32>((pass.clip_y1 + 1) * scale_y);
        window_x0 = window_x0 < 0 ? 0 : window_x0;
        window_y0 = window_y0 < 0 ? 0 : window_y0;
        window_x1 = window_x1 > pixel_w ? pixel_w : window_x1;
        window_y1 = window_y1 > pixel_h ? pixel_h : window_y1;
        seed_target(pass, seed, static_cast<u32>(pixel_w), static_cast<u32>(pixel_h));
    }

    VkCommandBuffer cmd = begin_cmd();

    bool oit = !to_vram && (oit_mode == oit_t::abuffer) && ensure_oit_targets();
    if (oit) {
        vkCmdFillBuffer(cmd, pcount_buf, 0, VK_WHOLE_SIZE, 0u);
        VkBufferMemoryBarrier count_barrier = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        count_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        count_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        count_barrier.srcQueueFamilyIndex = count_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        count_barrier.offset = 0;
        count_barrier.size = VK_WHOLE_SIZE;
        count_barrier.buffer = pcount_buf;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 1, &count_barrier, 0, nullptr);
    }

    img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    img_barrier(cmd, depth_img, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkRenderingAttachmentInfoKHR color_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    color_attachment.imageView = color_view;
    color_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_attachment.loadOp = wb_clip ? VK_ATTACHMENT_LOAD_OP_LOAD : bg_draw ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.clearValue.color = {{pass.bg_r, pass.bg_g, pass.bg_b, 1.0f}};
    VkRenderingAttachmentInfoKHR depth_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    depth_attachment.imageView = depth_view;
    depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_attachment.loadOp = bg_draw ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_attachment.clearValue.depthStencil = {0.0f, 0};
    VkRenderingAttachmentInfoKHR stencil_attachment = depth_attachment;
    VkRenderingInfoKHR rendering_info = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
    rendering_info.renderArea = {{0, 0}, {static_cast<u32>(pixel_w), static_cast<u32>(pixel_h)}};
    rendering_info.layerCount = 1;
    rendering_info.colorAttachmentCount = 1;
    rendering_info.pColorAttachments = &color_attachment;
    rendering_info.pDepthAttachment = &depth_attachment;
    rendering_info.pStencilAttachment = &stencil_attachment;
    ctx->CmdBeginRendering(cmd, &rendering_info);
    if (!bg_draw && wb_clip && window_x1 > window_x0 && window_y1 > window_y0) {
        VkClearAttachment clear_attachment = {VK_IMAGE_ASPECT_COLOR_BIT, 0, color_attachment.clearValue};
        VkClearRect clear_rect = {{{window_x0, window_y0}, {static_cast<u32>(window_x1 - window_x0), static_cast<u32>(window_y1 - window_y0)}}, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear_attachment, 1, &clear_rect);
    }

    VkViewport viewport = {0.0f, static_cast<f32>(pixel_h), static_cast<f32>(pixel_w), -static_cast<f32>(pixel_h), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkBuffer vertex_buffers[] = {vbuf};
    VkDeviceSize offsets[] = {0};
    vkCmdBindVertexBuffers(cmd, 0, 1, vertex_buffers, offsets);

    VkPipeline bound_pipe = VK_NULL_HANDLE;
    struct ScState { bool set; i32 x, y, w, h; } scissor{false, 0, 0, pixel_w, pixel_h};
    auto apply_clip = [&](u8 mode, u16 cx0, u16 cy0, u16 cx1, u16 cy1) {
        i32 x = window_x0, y = window_y0, w = window_x1 > window_x0 ? window_x1 - window_x0 : 0, h = window_y1 > window_y0 ? window_y1 - window_y0 : 0;
        if (mode == 2) {
            i32 x0 = static_cast<i32>(static_cast<i32>(static_cast<f32>(cx0) * clip_xmul) * scale_x), y0 = static_cast<i32>(cy0 * scale_y);
            i32 x1 = static_cast<i32>(static_cast<i32>((static_cast<f32>(cx1) + 1.0f) * clip_xmul) * scale_x), y1 = static_cast<i32>((cy1 + 1) * scale_y);
            x0 = x0 < window_x0 ? window_x0 : x0;
            y0 = y0 < window_y0 ? window_y0 : y0;
            x1 = x1 > window_x1 ? window_x1 : x1;
            y1 = y1 > window_y1 ? window_y1 : y1;
            x = x0;
            y = y0;
            w = x1 > x0 ? x1 - x0 : 0;
            h = y1 > y0 ? y1 - y0 : 0;
        }
        if (!scissor.set || scissor.x != x || scissor.y != y || scissor.w != w || scissor.h != h) {
            VkRect2D rect = {{x, y}, {static_cast<u32>(w), static_cast<u32>(h)}};
            vkCmdSetScissor(cmd, 0, 1, &rect);
            scissor = {true, x, y, w, h};
        }
    };
    auto reset_clip = [&]() { apply_clip(0, 0, 0, 0, 0); };
    auto draw_item = [&](const DrawItem &item) {
        apply_clip(item.clip_mode, item.cx0, item.cy0, item.cx1, item.cy1);
        if (item.pipe != bound_pipe) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, item.pipe);
            bound_pipe = item.pipe;
        }
        vkCmdPushConstants(cmd, pl_snap, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FSU), &item.u);
        VkDescriptorSet set = tex_descriptor(item.view, item.smp);
        if (set) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_snap, 0, 1, &set, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, item.voff, 0);
    };
    auto modvol_build = [&](const std::vector<MVSeg> &segs) {
        reset_clip();
        for (const auto &segment : segs) {
            if (segment.vcount) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, segment.or_mode ? pipe_modvol_or : pipe_modvol);
                vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, segment.or_mode ? 2 : 0);
                vkCmdDraw(cmd, segment.vcount, 1, segment.voff, 0);
            }
            if (segment.closes) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, segment.excl ? pipe_mv_excl : pipe_mv_incl);
                vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 1);
                vkCmdDraw(cmd, 6, 1, quad_voff, 0);
            }
        }
        bound_pipe = VK_NULL_HANDLE;
    };
    auto modvol_modulate = [&]() {
        reset_clip();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_modshadow);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 1);
        const f32 shadow_scale[4] = {mv_scale, mv_scale, mv_scale, 1.0f};
        vkCmdPushConstants(cmd, pl_modshadow, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(shadow_scale), shadow_scale);
        vkCmdDraw(cmd, 6, 1, quad_voff, 0);
        bound_pipe = VK_NULL_HANDLE;
    };

    if (bg_draw) {
        reset_clip();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_bgfill);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        const f32 bg_color[4] = {pass.bg_r, pass.bg_g, pass.bg_b, 1.0f};
        vkCmdPushConstants(cmd, pl_modshadow, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(bg_color), bg_color);
        vkCmdDraw(cmd, 6, 1, quad_voff, 0);
        bound_pipe = VK_NULL_HANDLE;
    }
    for (u32 i = 0; i < opaque_pt_items; i++) draw_item(items[i]);
    if (!mv1_segs.empty()) {
        modvol_build(mv1_segs);
        modvol_modulate();
    }

    if (!oit) {
        if (!mv3_segs.empty()) modvol_build(mv3_segs);
        for (u32 i = opaque_pt_items; i < static_cast<u32>(items.size()); i++) draw_item(items[i]);
        if (!mv3_segs.empty()) modvol_modulate();
        ctx->CmdEndRendering(cmd);
        img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_oit_append);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_append, 1, 1, &oit_append_set, 0, nullptr);
        for (u32 i = opaque_pt_items; i < static_cast<u32>(items.size()); i++) {
            const DrawItem &item = items[i];
            apply_clip(item.clip_mode, item.cx0, item.cy0, item.cx1, item.cy1);
            vkCmdPushConstants(cmd, pl_oit_append, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FSU), &item.u);
            VkDescriptorSet tex_set = tex_descriptor(item.view, item.smp);
            if (tex_set) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_append, 0, 1, &tex_set, 0, nullptr);
            vkCmdDraw(cmd, 3, 1, item.voff, 0);
        }
        ctx->CmdEndRendering(cmd);
        VkBufferMemoryBarrier write_barriers[2] = {};
        for (i32 i = 0; i < 2; i++) {
            write_barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            write_barriers[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            write_barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            write_barriers[i].srcQueueFamilyIndex = write_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            write_barriers[i].offset = 0;
            write_barriers[i].size = VK_WHOLE_SIZE;
        }
        write_barriers[0].buffer = pcount_buf;
        write_barriers[1].buffer = node_buf;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 2, write_barriers, 0, nullptr);
        img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img_barrier(cmd, depth_img, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        img_barrier(cmd, oit_image, VK_IMAGE_ASPECT_COLOR_BIT, oit_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfoKHR oit_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
        oit_attachment.imageView = oit_view;
        oit_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        oit_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        oit_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfoKHR oit_rendering_info = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
        oit_rendering_info.renderArea = {{0, 0}, {static_cast<u32>(pixel_w), static_cast<u32>(pixel_h)}};
        oit_rendering_info.layerCount = 1;
        oit_rendering_info.colorAttachmentCount = 1;
        oit_rendering_info.pColorAttachments = &oit_attachment;
        ctx->CmdBeginRendering(cmd, &oit_rendering_info);
        VkViewport oit_viewport = {0.0f, 0.0f, static_cast<f32>(pixel_w), static_cast<f32>(pixel_h), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &oit_viewport);
        VkRect2D oit_scissor = {{window_x0, window_y0}, {static_cast<u32>(window_x1 > window_x0 ? window_x1 - window_x0 : 0), static_cast<u32>(window_y1 > window_y0 ? window_y1 - window_y0 : 0)}};
        vkCmdSetScissor(cmd, 0, 1, &oit_scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_oit_resolve);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_resolve, 0, 1, &oit_resolve_set, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        ctx->CmdEndRendering(cmd);
        img_barrier(cmd, oit_image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy copy_region = {};
        copy_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy_region.dstSubresource = copy_region.srcSubresource;
        copy_region.srcOffset = {window_x0, window_y0, 0};
        copy_region.dstOffset = {window_x0, window_y0, 0};
        copy_region.extent = {static_cast<u32>(window_x1 > window_x0 ? window_x1 - window_x0 : 0), static_cast<u32>(window_y1 > window_y0 ? window_y1 - window_y0 : 0), 1};
        if (copy_region.extent.width && copy_region.extent.height)
            vkCmdCopyImage(cmd, oit_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
        img_barrier(cmd, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        oit_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    if (!to_vram && resolve_img) {
        img_barrier(cmd, resolve_img, VK_IMAGE_ASPECT_COLOR_BIT, resolve_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfoKHR resolve_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
        resolve_attachment.imageView = resolve_view;
        resolve_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        resolve_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        resolve_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfoKHR resolve_rendering_info = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
        resolve_rendering_info.renderArea = {{0, 0}, {width, height}};
        resolve_rendering_info.layerCount = 1;
        resolve_rendering_info.colorAttachmentCount = 1;
        resolve_rendering_info.pColorAttachments = &resolve_attachment;
        ctx->CmdBeginRendering(cmd, &resolve_rendering_info);
        VkViewport resolve_viewport = {0.0f, static_cast<f32>(height), static_cast<f32>(width), -static_cast<f32>(height), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &resolve_viewport);
        VkRect2D resolve_scissor = {{0, 0}, {width, height}};
        vkCmdSetScissor(cmd, 0, 1, &resolve_scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_resolve);
        struct { f32 tx, ty; i32 n, fb_depth, fb_dither, fb_concat; } resolve_push = {
            1.0f / static_cast<f32>(width * ssaa),
            1.0f / static_cast<f32>(height * ssaa),
            static_cast<i32>(ssaa),
            force_32bit ? 3 : static_cast<i32>(pass.fb_read_depth),
            force_32bit ? 0 : static_cast<i32>(pass.fb_dither),
            static_cast<i32>(pass.fb_concat)
        };
        vkCmdPushConstants(cmd, pl_resolve, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(resolve_push), &resolve_push);
        VkDescriptorSet resolve_set = tex_descriptor(color_view, ctx->sampler_linear);
        if (resolve_set) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_resolve, 0, 1, &resolve_set, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        ctx->CmdEndRendering(cmd);
        img_barrier(cmd, resolve_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        resolve_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    if (to_vram) submit_wait(cmd);
    else if (copy && out) {
        record_guest_copy(cmd, copy->buffer);
        const VmaAllocation allocation = static_cast<VmaAllocation>(copy->allocation);
        const u32 *const pixels = copy->pixels;
        submit_frame(cmd, [this, allocation, pixels, out] {
            vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
            std::memcpy(out, pixels, static_cast<size_t>(640) * 480 * 4);
        });
    } else submit_frame(cmd);

    if (to_vram) {
        fb_pixels.resize(static_cast<size_t>(target_w) * target_h);
        read_color_rect(target_w, target_h, fb_pixels.data());
    }
#if DC_RENDER_DIAG
    {
        f64 total_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - render_start).count();
        if (total_ms > 3.0) {
            fprintf(stderr, "[render-stall] frame=%llu total=%.2fms prewarm=%.2fms decode=%.2fms "
                            "pipes+%llu(%.2fms) submits+%llu gpuexec=%.2fms\n",
                    (unsigned long long)frame_counter, total_ms,
                    (dbg_prewarm_ns - prewarm_ns_before) / 1e6, (dbg_decode_ns - decode_ns_before) / 1e6,
                    (unsigned long long)(dbg_pipes - pipes_before), (dbg_pipe_ns - pipe_ns_before) / 1e6,
                    (unsigned long long)(dbg_submits - submits_before), (dbg_gpuexec_ns - gpuexec_ns_before) / 1e6);
        }
    }
#endif
    return true;
}


#endif
