
void core::render_inspect(u32 *out) {
    inspect_tex_ptr = nullptr;
    render_snapshot_t snap;
    std::unordered_map<u64, TexEntry> hist_pool;
    std::unordered_map<u64, u64> hist_map;
    std::vector<u32> hist_clut;
    u32 hist_pal_ctrl = 0;
    bool historical = false;
    u64 shown = 0;
    {
        std::lock_guard<std::mutex> lock(render_passes_mtx);
        if (!inspect_history.empty()) {
            if (inspect_history_offset >= inspect_history.size())
                inspect_history_offset = static_cast<u32>(inspect_history.size()) - 1;
            const InspectFrame &frame = inspect_history[inspect_history.size() - 1 - inspect_history_offset];
            shown = inspect_shown_id = frame.id;
            snap = frame.geo;
            hist_map = frame.tex_map;
            hist_clut = frame.clut;
            hist_pal_ctrl = frame.pal_ctrl;
            for (u64 hash : frame.tex_hashes) {
                auto it = inspect_tex_pool.find(hash);
                if (it != inspect_tex_pool.end()) hist_pool.emplace(hash, it->second);
            }
            historical = true;
        } else {
            if (inspect_pass_sel >= render_passes.size())
                inspect_pass_sel = render_passes.empty() ? 0 : static_cast<u32>(render_passes.size()) - 1;
            snap = render_passes.empty() ? hw_snap : render_passes[inspect_pass_sel];
            shown = (1ull << 63) | render_frame_seq;
        }
    }
    if (historical) {
        inspect_hist_map = &hist_map;
        inspect_hist_tex = &hist_pool;
        inspect_hist_clut = &hist_clut;
        inspect_hist_pal_ctrl = hist_pal_ctrl;
    }
    hscale_xmul = snap.hscale ? 0.5f : 1.0f;

    if (shown != inspect_last_seq) {
        inspect_last_seq = shown;
        for (auto &disabled : inspect_disabled) disabled.clear();
        render_dbg.sel_snap = -1;
        render_dbg.has_sel = false;
    }
    sw_inspect_out = out;
    auto &capture = render_dbg.buf[render_dbg.wbuf];
    capture.snap.clear();
    capture.snap_list.clear();
    capture.snap_idx.clear();
    capture.pixel.assign(640 * 480, -1);
    capture.fb_addr = snap.fb_addr;
    capture.fb_stride = snap.fb_stride;
    capture.fb_packmode = snap.fb_packmode;
    render_dbg.cur_pixel = capture.pixel.data();

    for (i32 y = 0; y < 480; y++) for (i32 x = 0; x < 640; x++)
        fb_write_pixel<true>(x, y, 1.0f, snap.bg_r, snap.bg_g, snap.bg_b);
    memset(depth_buf, 0, 640 * 480 * sizeof(f32));

    auto draw_one = [&](POLY &poly, u8 list_index, u32 poly_index) {
        capture.snap.push_back(poly);
        capture.snap_list.push_back(list_index);
        capture.snap_idx.push_back(poly_index);
        render_dbg.cur_idx = static_cast<i32>(capture.snap.size()) - 1;
        if (poly_index < inspect_disabled[list_index].size() && inspect_disabled[list_index][poly_index]) return;
        set_poly_tex(poly);
        draw_tri<true>(&poly.vtx[0], &poly.vtx[1], &poly.vtx[2]);
    };

    blend_on = false;
    for (u32 j = 0; j < snap.lists[0].size(); j++) {
        auto &poly = snap.lists[0][j];
        depth_cmp = poly.isp_tsp_word.depth_compare_mode;
        depth_write = !poly.isp_tsp_word.z_write_disable;
        draw_one(poly, 0, j);
    }
    alpha_test = true;
    alpha_ref = PT_ALPHA_REF / 255.0f;
    for (u32 j = 0; j < snap.lists[4].size(); j++) {
        auto &poly = snap.lists[4][j];
        depth_cmp = poly.isp_tsp_word.depth_compare_mode;
        depth_write = !poly.isp_tsp_word.z_write_disable;
        draw_one(poly, 4, j);
    }
    alpha_test = false;
    apply_modvols_sw<true>(snap.lists[1], snap.modvol_groups[1]);
    prep_modvol_translu(snap.lists[3], snap.modvol_groups[3]);
    std::vector<u32> order;
    order.reserve(snap.lists[2].size());
    for (u32 j = 0; j < snap.lists[2].size(); j++) order.push_back(j);
    std::stable_sort(order.begin(), order.end(), [&](u32 lhs, u32 rhs) {
        auto &lhs_poly = snap.lists[2][lhs], &rhs_poly = snap.lists[2][rhs];
        return (lhs_poly.vtx[0].z + lhs_poly.vtx[1].z + lhs_poly.vtx[2].z) < (rhs_poly.vtx[0].z + rhs_poly.vtx[1].z + rhs_poly.vtx[2].z); });
    blend_on = true;
    depth_write = false;
    depth_cmp = 6;
    for (u32 j : order) {
        auto &poly = snap.lists[2][j];
        blend_src = poly.tsp_word.SRC_alpha_instr;
        blend_dst = poly.tsp_word.DST_alpha_instr;
        draw_one(poly, 2, j);
    }
    blend_on = false;
    tex_on = false;

    for (i32 list_index : {1, 3, 5})
        for (u32 j = 0; j < snap.lists[list_index].size(); j++) {
            capture.snap.push_back(snap.lists[list_index][j]);
            capture.snap_list.push_back(static_cast<u8>(list_index));
            capture.snap_idx.push_back(j);
        }

    std::swap(render_dbg.wbuf, render_dbg.rbuf);
    render_dbg.cur_pixel = nullptr;
    sw_inspect_out = nullptr;
    inspect_hist_map = nullptr;
    inspect_hist_tex = nullptr;
    inspect_hist_clut = nullptr;
    inspect_tex_ptr = nullptr;
}

