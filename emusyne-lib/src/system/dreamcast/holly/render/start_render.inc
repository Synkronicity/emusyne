
template<bool do_debug>
void core::start_render() {
    if (ta_async_on) {
        if (ta_stage_idx) {
            ta_async_submit(ta_stage);
            ta_stage_idx = 0;
        }
#if DC_TA_PROF
        u64 drain_start_ns = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
        ta_q.drain();
#if DC_TA_PROF
        dbg_ta_drain_ns += static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()) - drain_start_ns;
#endif
    }
    ta_bind_render_buffer(0);
#if DC_RENDLOG
    ta_hash_latch();
#endif
    if (bench_parse_only) {
        render_happened = true;
        for (auto &list : ta.poly_lists) list.clear();
        for (auto &groups : ta.modvol_groups) groups.clear();
        ta.modvol_group_active = false;
        bus->sb.raise_interrupt(hirq_render_done_isp, RENDER_DONE_BASE_CYC);
        bus->sb.raise_interrupt(hirq_render_done_tsp, RENDER_DONE_BASE_CYC + RENDER_DONE_BASE_CYC / 16);
        bus->sb.raise_interrupt(hirq_render_done_video, RENDER_DONE_BASE_CYC + RENDER_DONE_BASE_CYC / 8);
        return;
    }
#if DC_SUBSYS_TIMING
    u64 render_start_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()) .count());
#endif
    bool first_render_of_frame = !render_happened;
    setup_setpix();
    render_happened = true;
    memset(cpu_fb_pages, 0, sizeof cpu_fb_pages);
    hscale_xmul = ((SCALER_CTL.u >> 16) & 1) ? 0.5f : 1.0f;
    finish_modvol_group();

#if DC_DIAG
    if (g_dump_req.load(std::memory_order_acquire) && g_dump_f) {
        fprintf(g_dump_f, "\n=== START_RENDER (Op:%zu OpMV:%zu Tr:%zu TrMV:%zu PT:%zu Spr:%zu) ===\n",
            ta.poly_lists[0].size(), ta.poly_lists[1].size(), ta.poly_lists[2].size(),
            ta.poly_lists[3].size(), ta.poly_lists[4].size(), ta.poly_lists[5].size());
        fprintf(g_dump_f, "FPU_SHAD_SCALE scale=%u bit8=%u  ISP_BACKGND shadow=%u tag=%06x off=%u\n",
            FPU_SHAD_SCALE.scale & 0xFF, FPU_SHAD_SCALE.intensity_shadow_enable,
            ISP_BACKGND_T.shadow, ISP_BACKGND_T.tag_addr, ISP_BACKGND_T.tag_offset);
        auto dump_shadow_receivers = [&](i32 list_index, const char *name) {
            u32 shadow = 0, tex = 0, depth[8]{};
            for (auto &poly : ta.poly_lists[list_index]) {
                shadow += poly.pcw.shadow ? 1 : 0;
                tex += poly.pcw.texture ? 1 : 0;
                depth[poly.isp_tsp_word.depth_compare_mode & 7]++;
            }
            fprintf(g_dump_f, "%s shadow=%u/%zu tex=%u depth[0..7]=%u,%u,%u,%u,%u,%u,%u,%u\n",
                name, shadow, ta.poly_lists[list_index].size(), tex,
                depth[0], depth[1], depth[2], depth[3], depth[4], depth[5], depth[6], depth[7]);
        };
        auto dump_modvols = [&](i32 list_index, const char *name) {
            u32 instr[8]{}, pcw_vol = 0, pcw_shadow = 0;
            for (auto &poly : ta.poly_lists[list_index]) {
                instr[poly.isp_tsp_word.depth_compare_mode & 7]++;
                pcw_vol += poly.pcw.volume ? 1 : 0;
                pcw_shadow += poly.pcw.shadow ? 1 : 0;
            }
            fprintf(g_dump_f, "%s tris=%zu groups=%zu pcw.vol=%u pcw.shad=%u instr[N,I,O,3,4,5,6,7]=%u,%u,%u,%u,%u,%u,%u,%u\n",
                name, ta.poly_lists[list_index].size(), ta.modvol_groups[list_index].size(), pcw_vol, pcw_shadow,
                instr[0], instr[1], instr[2], instr[3], instr[4], instr[5], instr[6], instr[7]);
            for (u32 i = 0; i < ta.modvol_groups[list_index].size(); i++) {
                auto &group = ta.modvol_groups[list_index][i];
                fprintf(g_dump_f, "  group%u first=%u count=%u instr=%u pcw.vol=%u pcw.shad=%u cull=%u pcw=%08x isp=%08x\n",
                    i, group.first, group.count, group.isp.depth_compare_mode, group.pcw.volume, group.pcw.shadow,
                    group.isp.culling_mode, group.pcw.u, group.isp.u);
            }
        };
        dump_shadow_receivers(0, "Opaque");
        dump_shadow_receivers(4, "PunchThrough");
        dump_shadow_receivers(2, "Translucent");
        dump_modvols(1, "OpaqueMV");
        dump_modvols(3, "TranslucentMV");
        fclose(g_dump_f);
        g_dump_f = nullptr;
        g_dump_req.store(false, std::memory_order_release);
    }

#endif

    rtt_tex_snap = nullptr;
    if (!skip_software_raster && !render_skip && (FB_W_SOF1.u & 0x0100'0000u)) {
        u32 base = FB_W_SOF1.u & 0x7F'FFFFu;
        u32 size = 0x80'0000u - base;
        if (size > 0x8'0000u) size = 0x8'0000u;
        rtt_tex_snap_buf.assign(RAM + base, RAM + base + size);
        rtt_tex_snap = rtt_tex_snap_buf.data();
        rtt_tex_lo = base;
        rtt_tex_hi = base + size;
    }

    // ISP_BACKGND_T points to an ISP/TSP/TCW + 3 vertices in the param area, addressed through
    // the 32-bit-area interleave exactly as the CORE reads its object lists.
    {
        u32 bg_param_addr = PARAM_BASE + (ISP_BACKGND_T.tag_addr << 2);
        touch_area32(bg_param_addr & 0x7FFFFC, (bg_param_addr & 0x7FFFFC) + 4);
        u32 isp = static_cast<u32>(cR32(RAM, pvr_map32(bg_param_addr)));
        bool tex = (isp >> 25) & 1, uv16 = (isp >> 22) & 1;
        u32 vstride = (3 + ISP_BACKGND_T.skip * (ISP_BACKGND_T.shadow + 1)) * 4; // bytes per vertex
        u32 vbase = bg_param_addr + 12 + (ISP_BACKGND_T.shadow ? 8 : 0) + ISP_BACKGND_T.tag_offset * vstride;
        u32 color_offset = 12 + (tex ? (uv16 ? 4 : 8) : 0); // x,y,z, optional UV, then packed base colour
        touch_area32((vbase + color_offset) & 0x7FFFFC, ((vbase + color_offset) & 0x7FFFFC) + 4);
        u32 packed_color = static_cast<u32>(cR32(RAM, pvr_map32(vbase + color_offset)));
        u32 r = (packed_color >> 16) & 0xFF, g = (packed_color >> 8) & 0xFF, b = packed_color & 0xFF;
        if (capture_hw_snap) {
            hw_snap.bg_r = r / 255.0f;
            hw_snap.bg_g = g / 255.0f;
            hw_snap.bg_b = b / 255.0f;
            hw_snap.fb_addr = FB_W_SOF1.u;
            hw_snap.fb_stride = FB_W_LINESTRIDE.u * 8;
            hw_snap.fb_packmode = FB_W_CTRL.fb_packmode;
            hw_snap.fb_read_depth = FB_R_CTRL.fb_depth;
            hw_snap.fb_concat = FB_R_CTRL.fb_concat;
            hw_snap.fb_dither = FB_W_CTRL.fb_dither;
            capture_registers(hw_snap.regs);
            hw_snap.clip_x0 = static_cast<u16>(FB_X_CLIP.min);
            hw_snap.clip_x1 = static_cast<u16>(FB_X_CLIP.max);
            hw_snap.clip_y0 = static_cast<u16>(FB_Y_CLIP.min);
            hw_snap.clip_y1 = static_cast<u16>(FB_Y_CLIP.max);
            hw_snap.hscale = (SCALER_CTL.u >> 16) & 1; // hscale=1: geometry is in 2x-horizontal space
            // RTT target (bit 24): the render size is the texture buffer's, not the screen:
            // width from the line stride / bytes-per-pixel, height from the pixel clip.
            if (FB_W_SOF1.u & 0x0100'0000u) {
                u32 bpp = fb_bpp(FB_W_CTRL.fb_packmode);
                hw_snap.fb_w = bpp ? (FB_W_LINESTRIDE.u * 8) / bpp : 640;
                hw_snap.fb_h = FB_Y_CLIP.max + 1;
            } else {
                hw_snap.fb_w = 640;
                hw_snap.fb_h = 480;
            }
            region_extent(hw_snap.region_w, hw_snap.region_h);
        }
        if (!skip_software_raster && !render_skip) {
            // The pixel clip, FB_X/Y_CLIP, gates the whole tile-accumulator->FB writeback,
            // background included: FB content outside the rect persists.
            const f32 bg_red = r / 255.0f, bg_green = g / 255.0f, bg_blue = b / 255.0f;
            for (i32 y = static_cast<i32>(y_min); y <= static_cast<i32>(y_max) && y < 480; y++)
                for (i32 x = static_cast<i32>(x_min); x <= static_cast<i32>(x_max) && x < 640; x++)
                    fb_write_pixel<do_debug>(x, y, 1.0f, bg_red, bg_green, bg_blue);
        }
    }

  if (!skip_software_raster && !render_skip) {
    memset(depth_buf, 0, 640 * 480 * sizeof(f32));

    if constexpr (do_debug) {
        bool debug_view_visible = bus->dbg.image_views.render_debug.get().image.is_visible;
        if (debug_view_visible) {
            auto &capture = render_dbg.buf[render_dbg.wbuf];
            capture.snap.clear();
            capture.snap_list.clear();
            capture.pixel.assign(640 * 480, -1);
            capture.fb_addr = FB_W_SOF1.u;
            capture.fb_stride = FB_W_LINESTRIDE.u * 8;
            capture.fb_packmode = FB_W_CTRL.fb_packmode;
            render_dbg.cur_pixel = capture.pixel.data();
        } else {
            render_dbg.cur_pixel = nullptr;
        }
    }

    blend_on = false;
    for (auto &poly : ta.poly_lists[0]) {
        set_poly_tex(poly);
        depth_cmp = poly.isp_tsp_word.depth_compare_mode;
        depth_write = !poly.isp_tsp_word.z_write_disable;
        if constexpr (do_debug) if (render_dbg.cur_pixel) {
            auto &capture = render_dbg.buf[render_dbg.wbuf];
            capture.snap.push_back(poly);
            capture.snap_list.push_back(0);
            render_dbg.cur_idx = static_cast<i32>(capture.snap.size()) - 1;
        }
        draw_tri<do_debug>(&poly.vtx[0], &poly.vtx[1], &poly.vtx[2]);
    }

    alpha_test = true;
    alpha_ref = PT_ALPHA_REF / 255.0f; // 0x005F811C punch-through threshold
    for (auto &poly : ta.poly_lists[4]) {
        set_poly_tex(poly);
        depth_cmp = poly.isp_tsp_word.depth_compare_mode;
        depth_write = !poly.isp_tsp_word.z_write_disable;
        if constexpr (do_debug) if (render_dbg.cur_pixel) {
            auto &capture = render_dbg.buf[render_dbg.wbuf];
            capture.snap.push_back(poly);
            capture.snap_list.push_back(4);
            render_dbg.cur_idx = static_cast<i32>(capture.snap.size()) - 1;
        }
        draw_tri<do_debug>(&poly.vtx[0], &poly.vtx[1], &poly.vtx[2]);
    }
    alpha_test = false;

    apply_modvols_sw<do_debug>(ta.poly_lists[1], ta.modvol_groups[1]);
    prep_modvol_translu(ta.poly_lists[3], ta.modvol_groups[3]);

    // DC auto-sort, sec. 3.4.2.1: farthest first; Z is 1/W so farthest == smallest Z.
    // Equal-Z ties resolve earlier-submitted = farther, per the manual.
    std::vector<POLY *> sorted;
    sorted.reserve(ta.poly_lists[2].size());
    for (auto &poly : ta.poly_lists[2]) sorted.push_back(&poly);
    std::stable_sort(sorted.begin(), sorted.end(), [](POLY *lhs, POLY *rhs) {
        return (lhs->vtx[0].z + lhs->vtx[1].z + lhs->vtx[2].z) < (rhs->vtx[0].z + rhs->vtx[1].z + rhs->vtx[2].z);
    });

    blend_on = true;
    depth_write = false;
    depth_cmp = 6; // auto-sort disables the per-poly depth compare: always "greater or equal"
    for (POLY *poly_ptr : sorted) {
        POLY &poly = *poly_ptr;
        set_poly_tex(poly);
        blend_src = poly.tsp_word.SRC_alpha_instr;
        blend_dst = poly.tsp_word.DST_alpha_instr;
        if constexpr (do_debug) if (render_dbg.cur_pixel) {
            auto &capture = render_dbg.buf[render_dbg.wbuf];
            capture.snap.push_back(poly);
            capture.snap_list.push_back(2);
            render_dbg.cur_idx = static_cast<i32>(capture.snap.size()) - 1;
        }
        draw_tri<do_debug>(&poly.vtx[0], &poly.vtx[1], &poly.vtx[2]);
    }
    blend_on = false;
    tex_on = false;
    modvol_t_active = false;
    rtt_tex_snap = nullptr;

    if constexpr (do_debug) if (render_dbg.cur_pixel) {
        auto &capture = render_dbg.buf[render_dbg.wbuf];
        for (i32 list_index : {1, 3, 5})
            for (auto &poly : ta.poly_lists[list_index]) {
                capture.snap.push_back(poly);
                capture.snap_list.push_back(static_cast<u8>(list_index));
            }
    }

    if constexpr (do_debug) if (render_dbg.cur_pixel) std::swap(render_dbg.wbuf, render_dbg.rbuf);
  }

#if DC_RENDLOG
    {
        u64 geo_hash = 0xcbf29ce484222325ull;
        for (auto &list : ta.poly_lists) for (auto &poly : list) for (u32 vi = 0; vi < poly.num_vtx; vi++) {
            u32 bits[3];
            memcpy(bits, &poly.vtx[vi].x, 12);
            for (u32 word : bits) geo_hash = (geo_hash ^ word) * 0x100000001b3ull;
        }
        fprintf(stderr, "[rend vbl%llu] geohash=%016llx hash=%016llx dmas=%llu sqb=%llu wrb=%llu bytes=%llu FB_W=%08x FB_R=%08x PARAM=%08x TAISP=%08x OL=%08x live=%08x park=%08x  O=%zu OMV=%zu T=%zu TMV=%zu PT=%zu Spr=%zu%s\n",
                (unsigned long long)g_vbl_count, (unsigned long long)geo_hash, (unsigned long long)ta_hash_last,
                (unsigned long long)dbg_ta_dmas, (unsigned long long)dbg_ta_sq_bursts, (unsigned long long)dbg_ta_wr_bursts,
                (unsigned long long)ta_bytes, FB_W_SOF1.u, FB_R_SOF1.u, PARAM_BASE, TA_ISP_BASE, TA_OL_BASE.u, ta_live_base, ta_parked_base,
                ta.poly_lists[0].size(), ta.poly_lists[1].size(), ta.poly_lists[2].size(),
                ta.poly_lists[3].size(), ta.poly_lists[4].size(), ta.poly_lists[5].size(),
                (FB_W_SOF1.u & 0x0100'0000u) ? "  RTT(bit24)" : "");
    }
#endif
    if (capture_hw_snap) {
        std::lock_guard<std::mutex> lock(render_passes_mtx);
        for (i32 i = 0; i < 6; i++) {
            hw_snap.lists[i].swap(ta.poly_lists[i]);
            hw_snap.modvol_groups[i].swap(ta.modvol_groups[i]);
        }
        hw_snap.fb_direct = false;
        hw_snap.seq++;
        if (first_render_of_frame) {
            render_passes.clear();
            render_frame_seq++;
        }
        if (render_passes.size() < 64) render_passes.push_back(hw_snap);
        const u64 seen = inspect_seen_seq.load(std::memory_order_relaxed);
        if (seen && render_frame_seq >= seen && render_frame_seq - seen <= 4) {
          if (!inspect_history_offset && !inspect_hold) {
            InspectFrame frame;
            frame.id = inspect_next_id++;
            frame.geo = hw_snap;
            for (i32 li = 0; li < 6; li++) {
                for (auto &poly : hw_snap.lists[li]) {
                    if (!poly.pcw.texture) continue;
                    const u64 key = inspect_texkey(poly.tcw, poly.tsp_word);
                    if (frame.tex_map.count(key)) continue;
                    const u64 hash = texture_source_hash(poly.tcw, poly.tsp_word);
                    frame.tex_map.emplace(key, hash);
                    auto pool_entry = inspect_tex_pool.find(hash);
                    if (pool_entry == inspect_tex_pool.end()) {
                        u32 vbase, vsize;
                        texture_vram_range(poly.tcw, poly.tsp_word, vbase, vsize);
                        TexEntry entry;
                        entry.vbase = vbase;
                        entry.vsize = vsize;
                        entry.refs = 0;
                        entry.bytes.resize(vsize);
                        const u32 first = std::min(vsize, 0x800000u - vbase);
                        memcpy(entry.bytes.data(), RAM + vbase, first);
                        if (first < vsize) memcpy(entry.bytes.data() + first, RAM, vsize - first);
                        pool_entry = inspect_tex_pool.emplace(hash, std::move(entry)).first;
                    }
                    bool dup = false;
                    for (u64 existing : frame.tex_hashes) if (existing == hash) {
                        dup = true;
                        break;
                    }
                    if (!dup) {
                        frame.tex_hashes.push_back(hash);
                        pool_entry->second.refs++;
                    }
                }
            }
            frame.clut.assign(PALETTE_RAM, PALETTE_RAM + 1024);
            frame.pal_ctrl = PAL_RAM_CTRL;
            inspect_history.push_back(std::move(frame));
            while (inspect_history.size() > inspect_history_max) {
                for (u64 hash : inspect_history.front().tex_hashes) {
                    auto it = inspect_tex_pool.find(hash);
                    if (it != inspect_tex_pool.end() && --it->second.refs == 0) inspect_tex_pool.erase(it);
                }
                inspect_history.pop_front();
            }
            if (inspect_history_offset >= inspect_history.size())
                inspect_history_offset = static_cast<u32>(inspect_history.size()) - 1;
          }
        } else if (!inspect_history.empty()) {
            inspect_history.clear();
            inspect_tex_pool.clear();
            inspect_history_offset = 0;
            inspect_hold = false;
        }
    }


    if (capture_hw_snap && host_renderer.hand_over && !render_skip) host_renderer.hand_over(host_renderer.context, hw_snap);

    if (!skip_software_raster && !render_skip)
        mark_framebuffer_written(FB_W_SOF1.u, (FB_Y_CLIP.max + 1) * FB_W_LINESTRIDE.u * 8);

    for (auto &list : ta.poly_lists) list.clear();
    for (auto &groups : ta.modvol_groups) groups.clear();
    ta.modvol_group_active = false;

    const u64 render_bytes = ta_bytes;
    ta_bytes = 0;
    ta_unbind_render_buffer();
    i64 render_done_delay = static_cast<i64>(RENDER_DONE_BASE_CYC + render_bytes * RENDER_DONE_CYC_PER_BYTE);
    if (render_done_delay > RENDER_DONE_MAX_CYC) render_done_delay = RENDER_DONE_MAX_CYC;
    bus->sb.raise_interrupt(hirq_render_done_isp, render_done_delay);
    bus->sb.raise_interrupt(hirq_render_done_tsp, render_done_delay + render_done_delay / 16);
    bus->sb.raise_interrupt(hirq_render_done_video, render_done_delay + render_done_delay / 8);
#if DC_SUBSYS_TIMING
    dbg_t_render += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()) .count()) - render_start_ns;
#endif
}

