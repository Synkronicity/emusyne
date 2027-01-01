bool capture(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs,
             const std::shared_ptr<const shader> &ps, u32 initiator, u32 dma_base, u32 dma_size, render_command &out,
             bool &recorded, char *why, size_t why_size, const pending_list *pending, texture_index *textures) {
    recorded = false;
    const u64 setup_from = part_ticks();
    out.reset();
    unsettled_list = pending;
    capture_file = file, capture_dma_base = dma_base, capture_dma_size = dma_size;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept();
    held_textures = textures;
    if (textures) textures->added.clear(), textures->buffers_added.clear();
    out.initiator = initiator;
    out.take_context(file);
    // An index buffer's key's seed: its bytes, and how they are read.
    const auto index_seed = [&](u32 bytes) {
        const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
        const u32 how[4] = {bytes, (initiator >> 11) & 1, (dma_size >> 30) & 3, restart ? out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff : 0xffffffffu};
        return XXH3_64bits(how, sizeof how) ^ 0x494E444558425546ull; // "INDEXBUF"
    };
    if (textures && ((initiator >> 6) & 3) == SOURCE_DMA) {
        const bool wide = (initiator >> 11) & 1;
        const u32 bytes = (initiator >> 16) * (wide ? 4u : 2u);
        region_ahead(*textures, dma_base & ~(wide ? 3u : 1u), bytes, index_seed(bytes));
    }
    // A colour target in format 0xA (Xenia's k_2_10_10_10_AS_10_10_10_10: 2:10:10:10 unsigned
    // normalised, the same bits, filtered at 10 bits; Halo 3's): kept as format 2 in the command, so
    // the renderer and resolves take it as that target. A shared EDRAM's bits are the same.
    for (u32 i = 0; i < 4; ++i) {
        u32 &info = out.reg_of(CTX::color_info(i));
        if (((info >> 16) & 0xf) == 0xa) {
            report_unmodelled("xenos draw", "a 2:10:10:10 \"as 10:10:10:10\" target (0xA): taken as 2:10:10:10 (2)", info);
            info = (info & ~(0xfu << 16)) | (2u << 16);
        }
    }
    {
        // A draw's shaders' own; anything else reads a resolve's or a clear's rectangle by whichever slots it likes.
        const u32 mode = file[CTX::RB_MODECONTROL] & 7;
        out.fetch_taken = vs && ps && (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) ? vs->fetch_parts | ps->fetch_parts : render_command::ALL_FETCH_PARTS;
        out.take_fetch(file, out.fetch_taken);
    }
    type_texture_constants(out.fetch.data(), vs, file);
    type_texture_constants(out.fetch.data(), ps, file);
    out.capture_parts[4] += static_cast<u32>(part_ticks() - setup_from);
    // XBOX360_DEBUG_ONE_TEXTURE=address[,address...] (a debugging aid): a texture whose base is one
    // of these (dword 1 bits 12-31) reads 1 in every component (its swizzle's selectors all 5).
    static const std::vector<u32> one_textures = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ONE_TEXTURE"))
            for (const char *p = e; *p;) {
                char *end{};
                v.push_back(static_cast<u32>(std::strtoul(p, &end, 16)) & ~0xfffu);
                if (end == p) break;
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    // XBOX360_DEBUG_SWIZZLE=address:swizzle (a debugging aid): that texture's swizzle (dword 3 bits
    // 1-12, three bits a component: 0-3 x-w, 4 zero, 5 one) replaced, hex.
    static const std::pair<u32, u32> swizzle_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SWIZZLE")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xfff;
        }
        return r;
    }();
    if (swizzle_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & 0x3fu) == 6 && (c[1] & ~0xfffu) == swizzle_override.first) c[3] = (c[3] & ~(0xfffu << 1)) | (swizzle_override.second << 1);
        }
    // XBOX360_DEBUG_SIGNS=address:signs (a debugging aid): that texture's component signs (dword 0
    // bits 2-9, two bits a component from x: 0 unsigned, 1 signed, 2 unsigned biased, 3 gamma)
    // replaced, hex: 55 all signed.
    static const std::pair<u32, u32> signs_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SIGNS")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xff;
        }
        return r;
    }();
    if (signs_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & ~0xfffu) == signs_override.first) c[0] = (c[0] & ~(0xffu << 2)) | (signs_override.second << 2);
        }
    // XBOX360_DEBUG_ZERO=f3c,d3,... (a debugging aid): textures of a format (fNN, hex) or dimension
    // (dN) read as zeros (unsigned, the swizzle all zero): a normal map flat, a reflection gone.
    static const std::vector<u32> zero_kinds = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ZERO"))
            for (const char *p = e; *p;) {
                char *end{};
                const char kind = *p++;
                const u32 n = static_cast<u32>(std::strtoul(p, &end, 16));
                if (end == p || (kind != 'f' && kind != 'd')) break;
                v.push_back((kind == 'd' ? 0x100u : 0u) | n);
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    if (!zero_kinds.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) != 2) continue;
            const u32 f = c[1] & 0x3f, d = 0x100u | ((c[5] >> 9) & 3);
            if (std::find(zero_kinds.begin(), zero_kinds.end(), f) == zero_kinds.end() &&
                std::find(zero_kinds.begin(), zero_kinds.end(), d) == zero_kinds.end())
                continue;
            c[0] &= ~(0xffu << 2);
            c[3] = (c[3] & ~(0xfffu << 1)) | (0x924u << 1);
        }
    if (!one_textures.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && std::find(one_textures.begin(), one_textures.end(), c[1] & ~0xfffu) != one_textures.end())
                c[3] = (c[3] & ~(0xfffu << 1)) | (0xb6du << 1);
        }
    // The "as 16:16:16:16" formats (0x32-0x35) stay as they are: the renderer decodes them to 16-bit
    // texels and filters those (texture_as16). Unsigned, biased and gamma components keep that
    // precision (xenos_texel_signs converts the filtered value itself); signed ones and the integer
    // number format are taken from the filtered value rounded to a byte, as the 8-bit formats' are.
    for (u32 left = (vs ? vs->fetch_slots : 0) | (ps ? ps->fetch_slots : 0); left; left &= left - 1) {
        const u32 *c = &out.fetch[6 * static_cast<u32>(std::countr_zero(left))];
        if ((c[0] & 3) != 2 || !texture_as16(c[1] & 0x3f)) continue;
        bool rounded = c[3] & 1;
        for (u32 k = 0; k < 4; ++k) rounded |= ((c[0] >> (2 + 2 * k)) & 3) == 1;
        if (rounded)
            report_unmodelled("xenos draw", "an \"as 16:16:16:16\" texture's signed components or integer number format: from the "
                                            "filtered value rounded to a byte (its other components filtered at 16 bits)", (c[0] >> 2) & 0xff);
    }
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    const u32 mode = out.reg(CTX::RB_MODECONTROL) & 7;
    const u32 source = (initiator >> 6) & 3;
    if (source != SOURCE_AUTO_INDEX && source != SOURCE_DMA) return fail(why, why_size, "a draw's indices from the packet", initiator);
    if (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) {
        // Depth only (a Z pass): no colour target written whatever RB_COLOR_MASK says (Xenia's
        // GetNormalizedColorMask gives none outside colour-and-depth); the pixel shader runs only
        // for a depth it exports, its kills not discarding (the renderer's recipe_of: Mass Effect's
        // occlusion query boxes end in Direct3D's alpha test, which would kill them all).
        // Nor is its colour alpha-tested (RB_COLORCONTROL's bit 3 cleared in the command): Ridge
        // Racer 6 clears its scene's depth with a depth-only rectangle whose alpha test (greater)
        // its colour, -0.0 words, would fail everywhere (inferred: its scene draws test against
        // that clear; Xenia keeps no pixel shader in this mode unless it writes depth).
        if (mode == MODE_DEPTH) {
            out.reg_of(CTX::RB_COLOR_MASK) = 0;
            out.reg_of(CTX::RB_COLORCONTROL) &= ~0x8u;
        }
        if (!(out.reg(CTX::RB_COLOR_MASK) & 0xffff) && !(out.reg(CTX::RB_DEPTHCONTROL) & 3)) return true; // nothing written
        if (!shader_usable(vs, "vertex", why, why_size) || !shader_usable(ps, "pixel", why, why_size)) return false;
        out.vs = vs;
        out.ps = ps;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        out.ps_met = ps->met(file + UCODE::BOOL_BASE);
        // The shaders' own texture filters (UCODE::program::slot_filters) in place of their fetch
        // constants' (the pixel shader's where both fetch a slot).
        for (u32 left = ps->filter_slots | vs->filter_slots; left; left &= left - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(left));
            const u16 f = ps->program.slot_filters[slot] ? ps->program.slot_filters[slot] : vs->program.slot_filters[slot];
            u32 *c = &out.fetch[6 * slot];
            if (f && (c[0] & 3) == 2) UCODE::apply_fetch_filters(c, f);
        }
        if (textures && !textures->known.empty()) // (copy_textures's records)
            for (const shader *s : {ps.get(), vs.get()})
                for (const auto &t : s->texture_reads) __builtin_prefetch(&textures->known_at(&out.fetch[6 * t.slot], t.dimension));
        // A render target counts only where the pixel shader writes its colour (Xenia's
        // GetNormalizedColorMask): Direct3D leaves RB_COLOR_MASK at 0xFFFF with one target bound.
        // The command keeps the normalised mask in RB_COLOR_MASK's place.
        u32 written = 0;
        for (const auto &w : ps->colour_writes)
            if (shader::runs(w.guard, out.ps_met)) written |= 0xfu << (4 * w.target);
        out.reg_of(CTX::RB_COLOR_MASK) &= written;
        {
            const part_timer timed{out.capture_parts[5]};
            out.take_constants(file, vs.get(), ps.get());
        }
        if (source == SOURCE_DMA) {
            // Indices from memory (Xenia's reading of VGT_DMA_BASE and VGT_DMA_SIZE): the count
            // the initiator gives, at 16 or 32 bits (bit 11), swapped by VGT_DMA_SIZE's bits 30-31.
            if ((initiator & 0x3f) == 8) return fail(why, why_size, "an indexed rectangle list", initiator);
            out.index_32 = (initiator >> 11) & 1;
            out.index_endian = dma_size >> 30;
            const u32 bytes = (initiator >> 16) * (out.index_32 ? 4u : 2u);
            if ((dma_size & 0xffffff) < (initiator >> 16)) return fail(why, why_size, "an index buffer shorter than its draw", dma_size);
            if (overlaps_pending(dma_base & ~(out.index_32 ? 3u : 1u), bytes)) {
                out.needs_settle = true;
                out.needs_settle_why = "an index buffer in a pending resolve";
                out.needs_settle_begin = dma_base & ~(out.index_32 ? 3u : 1u), out.needs_settle_end = out.needs_settle_begin + bytes;
                return true;
            }
            const part_timer timed{out.capture_parts[2]};
            const u32 at = dma_base & ~(out.index_32 ? 3u : 1u);
            // Kept by the renderer as vertex buffers are (texture_index's held_buffers): copied only where it lacks
            // them, from their second sight. Not a quad list's (the renderer makes its triangles' indices of them).
            // XBOX360_KEEP_INDICES=0: copied for every draw, as before 2026-12-19.
            static const bool keep_indices = !(test_env("XBOX360_KEEP_INDICES") && test_env("XBOX360_KEEP_INDICES")[0] == '0');
            if (texture_index *idx = held_textures; keep_indices && idx && bytes && (initiator & 0x3f) != 13 && u64{at} + bytes <= ram_size) {
                texture_index::recent_key *region = nullptr;
                const u64 key = kept_region_key(*idx, idx->buffer_run, ram, ram_size, at, bytes, index_seed(bytes), "an index buffer",
                                                idx->buffers_kept, idx->buffers_hashed, &region);
                if (auto *const have = idx->held_of(idx->held_buffers, key, region)) {
                    out.index_key = key;
                    out.index_least = have->least, out.index_most = have->most;
                    idx->touch_buffer(*have);
                } else {
                    if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size)) return false;
                    if (seen_before(*idx, key)) {
                        index_extent(out, out.index_least, out.index_most);
                        out.index_key = key;
                        auto &entry = hold_buffer(*idx, key, bytes);
                        entry.least = out.index_least, entry.most = out.index_most;
                    }
                }
            } else if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size))
                return false;
        }
        const part_timer timed{out.capture_parts[6]};
        return capture_draw(ram, ram_size, out, recorded, why, why_size);
    }
    if (mode == MODE_COPY) {
        if (!shader_usable(vs, "vertex", why, why_size)) return false;
        out.vs = vs;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        return capture_resolve(ram, ram_size, out, recorded, why, why_size);
    }
    return fail(why, why_size, "a draw in an EDRAM mode other than colour-and-depth, depth and copy", out.reg(CTX::RB_MODECONTROL));
}

long captured_draws() { return extent_draw; }
void dump_draws_from(long draw) { target_dump_base = draw; }
