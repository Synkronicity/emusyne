bool capture_draw(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 color_mask = out.reg(CTX::RB_COLOR_MASK), depth = out.reg(CTX::RB_DEPTHCONTROL);
    // Nothing written: no colour, no depth or stencil (a memory export is made before, xenos_cp).
    if (!(color_mask & 0xffff) && !(depth & 3)) {
        recorded = false;
        return true;
    }
    // A tessellated draw (VGT_OUTPUT_PATH_CNTL 0x2284's path_select 1, line, triangle or quad patches
    // 0x10-0x12; Halo 3's water, by Xenia's notes): tessellation is not modelled. Not drawn, loudly,
    // the game going on without it.
    if ((out.reg(CTX::VGT_OUTPUT_PATH_CNTL) & 3) == 1 && (out.initiator & 0x3f) >= 0x10 && (out.initiator & 0x3f) <= 0x12) {
        report_unmodelled("xenos draw", "a tessellated draw (patches): not drawn (tessellation is not modelled)", out.initiator & 0x3f);
        recorded = false;
        return true;
    }
    out.what = render_command::kind::draw; // color_targets reads it
    if (color_mask & 0xfff0) report_unmodelled("xenos draw", "drawing to render targets 1-3: each its own image, by its RB_COLORn_INFO, blend and mask");
    // Alpha to mask (RB_COLORCONTROL bit 4): the host's alpha to coverage on colour 0's alpha; its
    // dither offsets (bits 24-31) not modelled, a single-sampled target's coverage by the host's rule.
    if (out.reg(CTX::RB_COLORCONTROL) & 0x10)
        report_unmodelled("xenos draw", "alpha to mask: the host's alpha to coverage (its dither offsets, bits 24-31, not modelled)",
                          out.reg(CTX::RB_COLORCONTROL) >> 24);
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 3) & 3) return fail(why, why_size, "polygon modes", out.reg(CTX::PA_SU_SC_MODE_CNTL));
    // The pixel shader's generated parameters (param_gen, bit 18): its register SQ_CONTEXT_MISC
    // bits 8-15 gets the pixel's position, facing and point coordinates (xenos.frag's
    // xenos_param_gen). Its generated index (gen_index_pix, bit 19) is not modelled yet.
    if (out.reg(CTX::SQ_PROGRAM_CNTL) & (1u << 19)) return fail(why, why_size, "the pixel shader's generated index", out.reg(CTX::SQ_PROGRAM_CNTL));
    if ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) {
        if (((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) >= 64)
            return fail(why, why_size, "the pixel shader's generated parameters past its registers", out.reg(CTX::SQ_CONTEXT_MISC));
        report_unmodelled("xenos draw", "the pixel shader's generated parameters: |xy| the pixel (less the window offset where applied), x negative on a back face, y on a point, z on a line; zw a point's coordinates, else 0 (Xenia's notes)");
    }
    for (u32 i = 0; i < 4; ++i) {
        if (!((out.color_targets() >> i) & 1)) continue;
        const u32 blend = out.reg(CTX::blend_control(i));
        for (u32 factor : {blend & 0x1f, (blend >> 8) & 0x1f, (blend >> 16) & 0x1f, (blend >> 24) & 0x1f})
            if (factor == 2 || factor == 3 || factor > 16) return fail(why, why_size, "a blend factor (unknown)", blend);
        if (((blend >> 5) & 7) > 4 || ((blend >> 21) & 7) > 4) return fail(why, why_size, "a blend function", blend);
    }
    const u32 prim = out.initiator & 0x3f;
    if ((prim < 1 || prim > 6) && prim != 8 && prim != 13)
        return fail(why, why_size, "a primitive type other than lists, strips, fans, rectangles and quads", out.initiator);
    if (prim == 13 && (out.initiator >> 16) % 4) return fail(why, why_size, "a quad list of a partial quad", out.initiator);
    if (prim == 8 && (out.initiator >> 16) % 3) return fail(why, why_size, "a rectangle list of a partial rectangle", out.initiator);
    if (!target_known(out, why, why_size)) return false;
    {
        const part_timer timed{out.capture_parts[0]};
        if (!copy_vertices(*out.vs, out.vs_met, out.ps.get(), out.ps_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (!out.needs_settle) {
        static const bool off = test_env("XBOX360_NO_SCREEN_EXTENT") != nullptr;
        u32 x1 = 0, y1 = 0;
        // (Read only for the draws that use them: an unbounded scissor's, single rectangles, and those that may be one in columns.)
        const bool unbounded = ((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) >= 8192;
        const bool single = prim == 8 && ((out.initiator >> 16) == 3 || (!(out.reg(CTX::PA_CL_VTE_CNTL) & 0x100) && rectangle_columns(out)));
        std::vector<float> xs, ys;
        bool clip_space = false;
        // XBOX360_CLIP_COVER=0 (a test switch): no cover for rectangles in clip space.
        static const bool clip_cover_off = test_env("XBOX360_CLIP_COVER") && test_env("XBOX360_CLIP_COVER")[0] == '0';
        out.cover_transformed = false;
        out.cover_exact = false;
        if (!off && (unbounded || single) && screen_positions(*out.vs, out.vs_met, out, ram, ram_size, xs, ys, clip_space) && !(clip_space && clip_cover_off)) {
            if (unbounded && !clip_space && screen_extent(out, xs, ys, x1, y1)) out.extent_x1 = x1, out.extent_y1 = y1;
            bool exact = false;
            rectangle_cover(xs, ys, out, exact);
            out.cover_exact = exact;
            out.cover_transformed = clip_space;
            out.flat = 0;
            if (exact && out.ps && !clip_space) flat_rectangle(out, ram, ram_size);
        } else {
            out.flat = 0;
        }
        // XBOX360_EXTENT_LOG=n: the first n draws' extents (0 where none), by their order.
        static long extent_log = test_env("XBOX360_EXTENT_LOG") ? std::atol(test_env("XBOX360_EXTENT_LOG")) : 0;
        // XBOX360_EXTENT_ONLY=a,b (a bisecting aid): extents for draws a to b-1 only.
        static long only_a = -1, only_b = -1;
        static const bool only = [] {
            const char *e = test_env("XBOX360_EXTENT_ONLY");
            if (!e) return false;
            only_a = std::atol(e);
            const char *c = std::strchr(e, ',');
            only_b = c ? std::atol(c + 1) : only_a + 1;
            return true;
        }();
        if (only && (extent_draw < only_a || extent_draw >= only_b)) out.extent_x1 = out.extent_y1 = 0;
        // XBOX360_TARGET_DUMP=folder,n,a-b,...: the depth, stencil and first colour target the nth
        // draws (by the same order; a to b each) see, read back before they draw (the renderer's
        // files; XBOX360_TARGET_DUMP_RECT=x0,y0,x1,y1 crops them).
        static const std::vector<std::pair<long, long>> dumps = [] {
            std::vector<std::pair<long, long>> v;
            const char *e = test_env("XBOX360_TARGET_DUMP");
            for (const char *c = e ? std::strchr(e, ',') : nullptr; c; c = std::strchr(c + 1, ',')) {
                char *end{};
                const long a = std::strtol(c + 1, &end, 10);
                v.push_back({a, *end == '-' ? std::strtol(end + 1, nullptr, 10) : a});
            }
            return v;
        }();
        // (XBOX360_TARGET_DUMP_AT_DUMP=1: none before the dump begins, numbered from its first draw.)
        static const bool at_dump = test_env("XBOX360_TARGET_DUMP_AT_DUMP") != nullptr;
        if (!at_dump || target_dump_base)
            for (const auto &[a, b] : dumps)
                if (extent_draw - target_dump_base >= a && extent_draw - target_dump_base <= b) out.dump = static_cast<u32>(extent_draw - target_dump_base) + 1;
        // XBOX360_DEBUG_ZFUNC_DRAWS=a-b:f (a bisecting aid): draws a to b (by the same order) that test
        // depth given z function f (0-7) instead of their own.
        static long zf_a = -1, zf_b = -1, zf_f = -1;
        static const bool zf = [] {
            const char *e = test_env("XBOX360_DEBUG_ZFUNC_DRAWS");
            return e && std::sscanf(e, "%ld-%ld:%ld", &zf_a, &zf_b, &zf_f) == 3;
        }();
        if (zf && extent_draw >= zf_a && extent_draw <= zf_b && (out.reg(CTX::RB_DEPTHCONTROL) & 2)) {
            u32 &dc = out.reg_of(CTX::RB_DEPTHCONTROL);
            dc = (dc & ~0x70u) | (static_cast<u32>(zf_f & 7) << 4);
        }
        if (extent_log > 0) {
            --extent_log;
            std::fprintf(stderr, "[xenos extent] draw %ld: %u,%u prim %u count %u vte %08x br %08x mode %08x woff %08x color %08x depth %08x surface %08x zc %08x cm %08x st %08x bf %08x clip %08x blend %08x colorctl %08x edram %08x vs %016llx ps %016llx\n",
                         extent_draw, out.extent_x1, out.extent_y1, out.initiator & 0x3f, out.initiator >> 16, out.reg(CTX::PA_CL_VTE_CNTL),
                         out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), out.reg(CTX::PA_SU_SC_MODE_CNTL), out.reg(CTX::PA_SC_WINDOW_OFFSET),
                         out.reg(CTX::RB_COLOR_INFO), out.reg(CTX::RB_DEPTH_INFO), out.reg(CTX::RB_SURFACE_INFO), out.reg(CTX::RB_DEPTHCONTROL), out.reg(CTX::RB_COLOR_MASK), out.reg(CTX::RB_STENCILREFMASK),
                         out.reg(CTX::RB_STENCILREFMASK_BF), out.reg(CTX::PA_CL_CLIP_CNTL), out.reg(CTX::RB_BLENDCONTROL0), out.reg(CTX::RB_COLORCONTROL),
                         out.reg(CTX::RB_MODECONTROL),
                         static_cast<unsigned long long>(out.vs->hash), static_cast<unsigned long long>(out.ps ? out.ps->hash : 0));
        }
        ++extent_draw;
    }
    {
        const part_timer timed{out.capture_parts[1]};
        if (!out.needs_settle && !copy_textures(*out.ps, out.ps_met, ram, ram_size, out, why, why_size)) return false;
        if (!out.needs_settle && !copy_textures(*out.vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (out.needs_settle) return true;
    out.what = render_command::kind::draw;
    recorded = true;
    return true;
}
