#include "render/dc_renderer_vk_internal.h"
#include "helpers/test_env.h"

#ifdef JSM_VULKAN
dc_renderer::guest_copy *dc_renderer::copy_for(u32 copy, u64 bytes) {
    if (copy == no_copy || owner) return nullptr;
    if (copy >= copies.size()) copies.resize(static_cast<size_t>(copy) + 1);
    guest_copy &c = copies[copy];
    if (c.buffer && c.bytes >= bytes) return &c;
    if (c.buffer) {
        wait_frame();
        vmaDestroyBuffer(allocator, c.buffer, static_cast<VmaAllocation>(c.allocation));
    }
    c = {};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocation a{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &bi, &aci, &c.buffer, &a, &info) != VK_SUCCESS) {
        c = {};
        return nullptr;
    }
    c.allocation = a;
    c.pixels = static_cast<u32 *>(info.pMappedData);
    c.bytes = bytes;
    return &c;
}

const dc_renderer::guest_copy *dc_renderer::copy_of(u32 copy) const {
    const std::vector<guest_copy> &all = owner ? owner->copies : copies;
    return copy < all.size() && all[copy].buffer ? &all[copy] : nullptr;
}

void dc_renderer::render_display(const snapshot &pass, const u32 *seed, u32 *out, u32 copy, u64 drawing) {
    guest_copy *c = out ? copy_for(copy, static_cast<u64>(640) * 480 * 4) : nullptr;
    if (c) c->drawing = drawing;
    if (!render_pass_internal(pass, false, seed, c, out) || (out && !c))
        if (out && !read_guest_rgba(out)) std::memset(out, 0, static_cast<size_t>(640) * 480 * 4);
}

void dc_renderer::render_rtt(const snapshot &pass, u32 *out, u32 copy, u64 drawing) {
    const u32 w = std::clamp(pass.fb_w, 1u, 2048u);
    const u32 h = std::clamp(pass.fb_h, 1u, 2048u);
    guest_copy *c = copy_for(copy, static_cast<u64>(w) * h * 4);
    const auto keep = [&] {
        if (!c) return;
        std::memcpy(c->pixels, out, static_cast<size_t>(w) * h * 4);
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(c->allocation), 0, VK_WHOLE_SIZE);
        c->drawing = drawing;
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
    const u32 rw = std::min(w, rtt_renderer->width), rh = std::min(h, rtt_renderer->height);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            out[static_cast<size_t>(y) * w + x] = (x < rw && y < rh && drawn.size() >= static_cast<size_t>(rw) * rh) ? drawn[static_cast<size_t>(y) * rw + x] : 0;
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

bool dc_renderer::render_pass_internal(const snapshot &s, bool to_vram, const u32 *seed, const guest_copy *copy,
                                           u32 *out) {
    if (!initialized) return false;
    wait_frame();
    reconfigure();
    // FB_X/Y_CLIP pixel-writeback window: a degenerate window means the CORE writes nothing to the framebuffer.
    if (!to_vram && s.writes_nothing()) return false;
    const DREAMCAST::HOLLY::texture_source textures = textures_for(s);

    frame_counter++;
    memcpy(fog_table_map, s.regs.fog_table, sizeof(s.regs.fog_table));
    vmaFlushAllocation(allocator, static_cast<VmaAllocation>(fog_table_alloc), 0, sizeof(s.regs.fog_table));
    for (auto it = texcache.begin(); it != texcache.end();) {
        if (frame_counter - it->second.last_frame > 64) {
            if (it->second.t.img != white_tex.img) destroy_tex(it->second.t);
            it = texcache.erase(it);
        } else ++it;
    }
    make_views();
#if DC_RENDER_DIAG
    auto _rs0 = std::chrono::steady_clock::now();
    u64 _rs_prewarm0 = dbg_prewarm_ns, _rs_decode0 = dbg_decode_ns, _rs_pipe0 = dbg_pipe_ns, _rs_pipes0 = dbg_pipes;
    u64 _rs_submits0 = dbg_submits, _rs_gpuexec0 = dbg_gpuexec_ns;
#endif
    prewarm_textures(textures, s);
    const f32 fb_w = s.fb_w ? static_cast<f32>(s.fb_w) : 640.0f;
    const f32 fb_h = s.fb_h ? static_cast<f32>(s.fb_h) : 480.0f;
    const f32 ndc_w = fb_w * (s.hscale ? 2.0f : 1.0f);
    const f32 clip_xmul = s.hscale ? 0.5f : 1.0f;

    auto finite = [](f32 v) { return v < 1e30f && v > -1e30f; };
    f32 fzmax = 0.0f;
    for (i32 li : {0, 4, 2}) for (const auto &p : s.lists[li]) for (u32 i = 0; i < 3; i++)
        if (finite(p.vtx[i].z) && p.vtx[i].z > fzmax) fzmax = p.vtx[i].z;
    if (fzmax <= 0.0f) fzmax = 1.0f;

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

    auto emit = [&](const POLY &p, bool translu, bool atest) {
        for (u32 i = 0; i < 3; i++)
            if (!finite(p.vtx[i].x) || !finite(p.vtx[i].y) || !finite(p.vtx[i].z)) return;
        {
            const auto &a = p.vtx[0], &b = p.vtx[1], &c = p.vtx[2];
            f32 area = (a.x - c.x) * (b.y - c.y) - (a.y - c.y) * (b.x - c.x);
            if (s.regs.cull_tri(area, p.isp_tsp_word.culling_mode)) return;
        }
        u32 fc = p.tsp_word.fog_ctrl;
        u32 fcol = (fc == 1) ? s.regs.fog_col_vert : s.regs.fog_col_ram;
        VkImageView view = white_tex.view;
        VkSampler smp = ctx->sampler_nearest;
        i32 fog_exp = static_cast<i32>(static_cast<i8>(s.regs.fog_density & 0xFF));
        f32 fog_density = (((s.regs.fog_density >> 8) & 0xFF) / 128.0f) *
                            powf(2.0f, static_cast<f32>(fog_exp));
        FSU u = {0, 0, atest ? 1 : 0, s.regs.pt_alpha_ref / 255.0f, static_cast<i32>(p.pcw.offset),
                  ((fcol >> 16) & 0xFF) / 255.0f, ((fcol >> 8) & 0xFF) / 255.0f, (fcol & 0xFF) / 255.0f,
                  0, 0, 0, 0, 0,
                  static_cast<i32>(fc), fog_density};
        const bool bump = p.pcw.texture && p.tcw.normal.pixel_format == 4;
        if (p.pcw.texture) {
            get_texture(textures, p.tcw, p.tsp_word, view);
            smp = get_sampler(p.tsp_word, p.tcw.normal.mipmapped);
            u.tex_en = 1;
            u.shading = static_cast<i32>(p.tsp_word.tex_shading_instruction);
            u.bump = bump ? 1 : 0;
        }
        const bool zwrite = !p.isp_tsp_word.z_write_disable;
        VkPipeline pipe = translu ? get_translu_pipeline(p.tsp_word.SRC_alpha_instr, p.tsp_word.DST_alpha_instr)
                                  : get_opaque_pipeline(static_cast<u32>(p.isp_tsp_word.depth_compare_mode), zwrite);
        if (translu) u.blend_id = static_cast<i32>(((p.tsp_word.SRC_alpha_instr & 7) << 3) | (p.tsp_word.DST_alpha_instr & 7));
        u32 voff = static_cast<u32>(verts.size());
        for (u32 i = 0; i < 3; i++) {
            const auto &v = p.vtx[i];
            f32 ndcx = (v.x / ndc_w) * 2.0f - 1.0f;
            f32 ndcy = 1.0f - (v.y / fb_h) * 2.0f;
            f32 d = v.z / fzmax;
            if (d < 0) d = 0;
            if (d > 1) d = 1;
            verts.push_back({ndcx, ndcy, d, 1.0f, v.r, v.g, v.b, v.a, v.u * v.z, v.v * v.z, v.z,
                              v.offset.r, v.offset.g, v.offset.b, v.offset.a});
        }
        items.push_back({voff, view, smp, pipe, u, p.user_clip_mode, p.clip_x0, p.clip_y0, p.clip_x1, p.clip_y1});
    };

    for (const auto &p : s.lists[0]) emit(p, false, false);
    for (const auto &p : s.lists[4]) emit(p, false, true);
    const u32 opaque_pt_items = static_cast<u32>(items.size());
    std::vector<const POLY *> sorted;
    sorted.reserve(s.lists[2].size());
    for (const auto &p : s.lists[2]) sorted.push_back(&p);
    std::stable_sort(sorted.begin(), sorted.end(), [](const POLY *a, const POLY *b) {
        return (a->vtx[0].z + a->vtx[1].z + a->vtx[2].z) < (b->vtx[0].z + b->vtx[1].z + b->vtx[2].z);
    });
    for (const POLY *pp : sorted) emit(*pp, true, false);

    const bool mv_enable = true;
    const f32 mv_scale = (s.regs.shad_scale & 0xFF) / 256.0f;
    struct MVSeg { u32 voff, vcount; bool or_mode, closes, excl; };
    std::vector<MVSeg> mv1_segs, mv3_segs;
    u32 quad_voff = 0;
    auto append_mv = [&](u32 list, std::vector<MVSeg> &segs) {
        std::vector<MODVOL_GROUP> fallback;
        const auto *groups = &s.modvol_groups[list];
        if (groups->empty() && !s.lists[list].empty()) {
            fallback.push_back({static_cast<u8>(list), 0, static_cast<u32>(s.lists[list].size()),
                                 s.lists[list][0].pcw, s.lists[list][0].isp_tsp_word});
            groups = &fallback;
        }
        for (const auto &g : *groups) {
            u32 first = g.first;
            u32 end = g.first + g.count;
            if (first >= s.lists[list].size()) continue;
            if (end > s.lists[list].size()) end = static_cast<u32>(s.lists[list].size());
            u32 voff = static_cast<u32>(verts.size());
            for (u32 j = first; j < end; j++) {
                const auto &p = s.lists[list][j];
                const auto &a = p.vtx[0], &b = p.vtx[1], &c = p.vtx[2];
                f32 area = (a.x - c.x) * (b.y - c.y) - (a.y - c.y) * (b.x - c.x);
                if (s.regs.cull_tri(area, g.isp.culling_mode)) continue;
                for (u32 i = 0; i < 3; i++) {
                    const auto &v = p.vtx[i];
                    f32 ndcx = (v.x / ndc_w) * 2.0f - 1.0f;
                    f32 ndcy = 1.0f - (v.y / fb_h) * 2.0f;
                    f32 d = v.z / fzmax;
                    if (d < 0) d = 0;
                    if (d > 1) d = 1;
                    verts.push_back({ndcx, ndcy, d, 1.0f, 0, 0, 0, 0, 0, 0, v.z, 0, 0, 0, 0});
                }
            }
            u32 vcount = static_cast<u32>(verts.size()) - voff;
            u32 instr = g.isp.depth_compare_mode;
            bool closes = instr == 1 || instr == 2;
            if (vcount || closes) segs.push_back({voff, vcount, !g.pcw.volume && instr > 0, closes, instr == 2});
        }
    };
    // Intel GPUs, Iris Plus 640 on Windows: the fast clear left tiles that a later blend read back wrong.
    // A draw leaves no fast-cleared tile behind.
    static const bool bg_draw = [this] {
        VkPhysicalDeviceProperties pp{};
        vkGetPhysicalDeviceProperties(ctx->phys, &pp);
        const char *e = test_env("DC_VK_BG_DRAW");
        const bool on = e ? atoi(e) != 0 : pp.vendorID == 0x8086;
        if (on) printf("[dc-vk] background, depth and stencil written by a full-screen draw, not load-op clears (%s)\n",
                       e ? "DC_VK_BG_DRAW" : "Intel GPU");
        return on;
    }();
    const bool has_mv = mv_enable && (!s.lists[1].empty() || !s.lists[3].empty());
    if (has_mv) {
        if (!s.lists[1].empty()) append_mv(1, mv1_segs);
        if (!s.lists[3].empty()) append_mv(3, mv3_segs);
    }
    if (has_mv || bg_draw) {
        quad_voff = static_cast<u32>(verts.size());
        const f32 qx[6] = {-1, 1, -1, -1, 1, 1}, qy[6] = {-1, -1, 1, 1, -1, 1};
        for (i32 i = 0; i < 6; i++) verts.push_back({qx[i], qy[i], 0.0f, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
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

    u32 rw = width, rh = height, rss = ss;
    if (to_vram) {
        rw = static_cast<u32>(fb_w);
        rh = static_cast<u32>(fb_h);
        rss = 1;
        if (rw > width) {
            printf("dc_renderer: RTT %ux%u exceeds %ux%u target; clamping\n", rw, rh, width, height);
            rw = width;
        }
        if (rh > height) rh = height;
    }
    const i32 tw = static_cast<i32>(rw * rss), th = static_cast<i32>(rh * rss);
    const f32 sx = tw / fb_w, sy = th / fb_h;

    // Partial FB_X/Y_CLIP writeback window: the persisting content outside the window is the framebuffer
    // at the write address.
    const bool wb_clip = !to_vram &&
        (s.clip_x0 > 0 || s.clip_y0 > 0 || static_cast<f32>(s.clip_x1 + 1) < fb_w || static_cast<f32>(s.clip_y1 + 1) < fb_h);
    i32 gx0 = 0, gy0 = 0, gx1 = tw, gy1 = th;
    if (wb_clip) {
        gx0 = static_cast<i32>(s.clip_x0 * sx);
        gy0 = static_cast<i32>(s.clip_y0 * sy);
        gx1 = static_cast<i32>((s.clip_x1 + 1) * sx);
        gy1 = static_cast<i32>((s.clip_y1 + 1) * sy);
        gx0 = gx0 < 0 ? 0 : gx0;
        gy0 = gy0 < 0 ? 0 : gy0;
        gx1 = gx1 > tw ? tw : gx1;
        gy1 = gy1 > th ? th : gy1;
        seed_target(s, seed, static_cast<u32>(tw), static_cast<u32>(th));
    }

    VkCommandBuffer cb = begin_cmd();

    bool oit = !to_vram && (oit_mode == oit_t::abuffer) && ensure_oit_targets();
    if (oit) {
        vkCmdFillBuffer(cb, pcount_buf, 0, VK_WHOLE_SIZE, 0u);
        VkBufferMemoryBarrier cbar = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        cbar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        cbar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        cbar.srcQueueFamilyIndex = cbar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        cbar.offset = 0;
        cbar.size = VK_WHOLE_SIZE;
        cbar.buffer = pcount_buf;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 1, &cbar, 0, nullptr);
    }

    img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    img_barrier(cb, depth_img, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkRenderingAttachmentInfoKHR catt = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    catt.imageView = color_view;
    catt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    catt.loadOp = wb_clip ? VK_ATTACHMENT_LOAD_OP_LOAD : bg_draw ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    catt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    catt.clearValue.color = {{s.bg_r, s.bg_g, s.bg_b, 1.0f}};
    VkRenderingAttachmentInfoKHR datt = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    datt.imageView = depth_view;
    datt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    datt.loadOp = bg_draw ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    datt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    datt.clearValue.depthStencil = {0.0f, 0};
    VkRenderingAttachmentInfoKHR satt = datt;
    VkRenderingInfoKHR ri = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
    ri.renderArea = {{0, 0}, {static_cast<u32>(tw), static_cast<u32>(th)}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &catt;
    ri.pDepthAttachment = &datt;
    ri.pStencilAttachment = &satt;
    ctx->CmdBeginRendering(cb, &ri);
    if (!bg_draw && wb_clip && gx1 > gx0 && gy1 > gy0) {
        VkClearAttachment cl = {VK_IMAGE_ASPECT_COLOR_BIT, 0, catt.clearValue};
        VkClearRect cr = {{{gx0, gy0}, {static_cast<u32>(gx1 - gx0), static_cast<u32>(gy1 - gy0)}}, 0, 1};
        vkCmdClearAttachments(cb, 1, &cl, 1, &cr);
    }

    VkViewport vpt = {0.0f, static_cast<f32>(th), static_cast<f32>(tw), -static_cast<f32>(th), 0.0f, 1.0f};
    vkCmdSetViewport(cb, 0, 1, &vpt);
    VkBuffer vbs[] = {vbuf};
    VkDeviceSize offs[] = {0};
    vkCmdBindVertexBuffers(cb, 0, 1, vbs, offs);

    VkPipeline cur = VK_NULL_HANDLE;
    struct ScState { bool set; i32 x, y, w, h; } sc{false, 0, 0, tw, th};
    auto apply_clip = [&](u8 mode, u16 cx0, u16 cy0, u16 cx1, u16 cy1) {
        i32 x = gx0, y = gy0, w = gx1 > gx0 ? gx1 - gx0 : 0, h = gy1 > gy0 ? gy1 - gy0 : 0;
        if (mode == 2) {
            i32 x0 = static_cast<i32>(static_cast<i32>(static_cast<f32>(cx0) * clip_xmul) * sx), y0 = static_cast<i32>(cy0 * sy);
            i32 x1 = static_cast<i32>(static_cast<i32>((static_cast<f32>(cx1) + 1.0f) * clip_xmul) * sx), y1 = static_cast<i32>((cy1 + 1) * sy);
            x0 = x0 < gx0 ? gx0 : x0;
            y0 = y0 < gy0 ? gy0 : y0;
            x1 = x1 > gx1 ? gx1 : x1;
            y1 = y1 > gy1 ? gy1 : y1;
            x = x0;
            y = y0;
            w = x1 > x0 ? x1 - x0 : 0;
            h = y1 > y0 ? y1 - y0 : 0;
        }
        if (!sc.set || sc.x != x || sc.y != y || sc.w != w || sc.h != h) {
            VkRect2D r = {{x, y}, {static_cast<u32>(w), static_cast<u32>(h)}};
            vkCmdSetScissor(cb, 0, 1, &r);
            sc = {true, x, y, w, h};
        }
    };
    auto reset_clip = [&]() { apply_clip(0, 0, 0, 0, 0); };
    auto draw_item = [&](const DrawItem &it) {
        apply_clip(it.clip_mode, it.cx0, it.cy0, it.cx1, it.cy1);
        if (it.pipe != cur) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, it.pipe);
            cur = it.pipe;
        }
        vkCmdPushConstants(cb, pl_snap, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FSU), &it.u);
        VkDescriptorSet set = tex_descriptor(it.view, it.smp);
        if (set) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_snap, 0, 1, &set, 0, nullptr);
        vkCmdDraw(cb, 3, 1, it.voff, 0);
    };
    auto modvol_build = [&](const std::vector<MVSeg> &segs) {
        reset_clip();
        for (const auto &sg : segs) {
            if (sg.vcount) {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sg.or_mode ? pipe_modvol_or : pipe_modvol);
                vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sg.or_mode ? 2 : 0);
                vkCmdDraw(cb, sg.vcount, 1, sg.voff, 0);
            }
            if (sg.closes) {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sg.excl ? pipe_mv_excl : pipe_mv_incl);
                vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 1);
                vkCmdDraw(cb, 6, 1, quad_voff, 0);
            }
        }
        cur = VK_NULL_HANDLE;
    };
    auto modvol_modulate = [&]() {
        reset_clip();
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_modshadow);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 1);
        const f32 sc[4] = {mv_scale, mv_scale, mv_scale, 1.0f};
        vkCmdPushConstants(cb, pl_modshadow, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sc), sc);
        vkCmdDraw(cb, 6, 1, quad_voff, 0);
        cur = VK_NULL_HANDLE;
    };

    if (bg_draw) {
        reset_clip();
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_bgfill);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        const f32 bgc[4] = {s.bg_r, s.bg_g, s.bg_b, 1.0f};
        vkCmdPushConstants(cb, pl_modshadow, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(bgc), bgc);
        vkCmdDraw(cb, 6, 1, quad_voff, 0);
        cur = VK_NULL_HANDLE;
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
        ctx->CmdEndRendering(cb);
        img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_oit_append);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_append, 1, 1, &oit_append_set, 0, nullptr);
        for (u32 i = opaque_pt_items; i < static_cast<u32>(items.size()); i++) {
            const DrawItem &it = items[i];
            apply_clip(it.clip_mode, it.cx0, it.cy0, it.cx1, it.cy1);
            vkCmdPushConstants(cb, pl_oit_append, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FSU), &it.u);
            VkDescriptorSet ts = tex_descriptor(it.view, it.smp);
            if (ts) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_append, 0, 1, &ts, 0, nullptr);
            vkCmdDraw(cb, 3, 1, it.voff, 0);
        }
        ctx->CmdEndRendering(cb);
        VkBufferMemoryBarrier wbar[2] = {};
        for (i32 i = 0; i < 2; i++) {
            wbar[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            wbar[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            wbar[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            wbar[i].srcQueueFamilyIndex = wbar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            wbar[i].offset = 0;
            wbar[i].size = VK_WHOLE_SIZE;
        }
        wbar[0].buffer = pcount_buf;
        wbar[1].buffer = node_buf;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 2, wbar, 0, nullptr);
        img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img_barrier(cb, depth_img, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        img_barrier(cb, oit_image, VK_IMAGE_ASPECT_COLOR_BIT, oit_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfoKHR ocatt = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
        ocatt.imageView = oit_view;
        ocatt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ocatt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ocatt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfoKHR ori = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
        ori.renderArea = {{0, 0}, {static_cast<u32>(tw), static_cast<u32>(th)}};
        ori.layerCount = 1;
        ori.colorAttachmentCount = 1;
        ori.pColorAttachments = &ocatt;
        ctx->CmdBeginRendering(cb, &ori);
        VkViewport ovp = {0.0f, 0.0f, static_cast<f32>(tw), static_cast<f32>(th), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &ovp);
        VkRect2D osc = {{gx0, gy0}, {static_cast<u32>(gx1 > gx0 ? gx1 - gx0 : 0), static_cast<u32>(gy1 > gy0 ? gy1 - gy0 : 0)}};
        vkCmdSetScissor(cb, 0, 1, &osc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_oit_resolve);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_oit_resolve, 0, 1, &oit_resolve_set, 0, nullptr);
        vkCmdDraw(cb, 3, 1, 0, 0);
        ctx->CmdEndRendering(cb);
        img_barrier(cb, oit_image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy cpy = {};
        cpy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cpy.dstSubresource = cpy.srcSubresource;
        cpy.srcOffset = {gx0, gy0, 0};
        cpy.dstOffset = {gx0, gy0, 0};
        cpy.extent = {static_cast<u32>(gx1 > gx0 ? gx1 - gx0 : 0), static_cast<u32>(gy1 > gy0 ? gy1 - gy0 : 0), 1};
        if (cpy.extent.width && cpy.extent.height)
            vkCmdCopyImage(cb, oit_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cpy);
        img_barrier(cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        oit_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    if (!to_vram && resolve_img) {
        img_barrier(cb, resolve_img, VK_IMAGE_ASPECT_COLOR_BIT, resolve_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfoKHR ratt = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
        ratt.imageView = resolve_view;
        ratt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ratt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ratt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfoKHR rri = {VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
        rri.renderArea = {{0, 0}, {width, height}};
        rri.layerCount = 1;
        rri.colorAttachmentCount = 1;
        rri.pColorAttachments = &ratt;
        ctx->CmdBeginRendering(cb, &rri);
        VkViewport rvp = {0.0f, static_cast<f32>(height), static_cast<f32>(width), -static_cast<f32>(height), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &rvp);
        VkRect2D rsc = {{0, 0}, {width, height}};
        vkCmdSetScissor(cb, 0, 1, &rsc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_resolve);
        struct { f32 tx, ty; i32 n, fb_depth, fb_dither, fb_concat; } ru = {
            1.0f / static_cast<f32>(width * ss),
            1.0f / static_cast<f32>(height * ss),
            static_cast<i32>(ss),
            force_32bit ? 3 : static_cast<i32>(s.fb_read_depth),
            force_32bit ? 0 : static_cast<i32>(s.fb_dither),
            static_cast<i32>(s.fb_concat)
        };
        vkCmdPushConstants(cb, pl_resolve, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ru), &ru);
        VkDescriptorSet rset = tex_descriptor(color_view, ctx->sampler_linear);
        if (rset) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_resolve, 0, 1, &rset, 0, nullptr);
        vkCmdDraw(cb, 3, 1, 0, 0);
        ctx->CmdEndRendering(cb);
        img_barrier(cb, resolve_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        resolve_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    if (to_vram) submit_wait(cb);
    else if (copy && out) {
        record_guest_copy(cb, copy->buffer);
        const VmaAllocation allocation = static_cast<VmaAllocation>(copy->allocation);
        const u32 *const pixels = copy->pixels;
        submit_frame(cb, [this, allocation, pixels, out] {
            vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
            std::memcpy(out, pixels, static_cast<size_t>(640) * 480 * 4);
        });
    } else submit_frame(cb);

    if (to_vram) {
        fb_pixels.resize(static_cast<size_t>(rw) * rh);
        read_color_rect(rw, rh, fb_pixels.data());
    }
#if DC_RENDER_DIAG
    {
        f64 total_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - _rs0).count();
        if (total_ms > 3.0) {
            fprintf(stderr, "[render-stall] frame=%llu total=%.2fms prewarm=%.2fms decode=%.2fms "
                            "pipes+%llu(%.2fms) submits+%llu gpuexec=%.2fms\n",
                    (unsigned long long)frame_counter, total_ms,
                    (dbg_prewarm_ns - _rs_prewarm0) / 1e6, (dbg_decode_ns - _rs_decode0) / 1e6,
                    (unsigned long long)(dbg_pipes - _rs_pipes0), (dbg_pipe_ns - _rs_pipe0) / 1e6,
                    (unsigned long long)(dbg_submits - _rs_submits0), (dbg_gpuexec_ns - _rs_gpuexec0) / 1e6);
        }
    }
#endif
    return true;
}


#endif
