// Its vertices moved by the window offset, where PA_SU_SC_MODE_CNTL says so.
void window_offset(const render_command &out, i32 &ox, i32 &oy) {
    ox = oy = 0;
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
        const u32 off = out.reg(CTX::PA_SC_WINDOW_OFFSET);
        ox = static_cast<i32>(off << 17) >> 17;
        oy = static_cast<i32>(off << 1) >> 17;
    }
}

// A draw with no viewport transform (PA_CL_VTE_CNTL: screen-space positions, not divided by W)
// under Direct3D's unbounded window scissor (8192): the pixels its vertices reach, where the vertex
// shader passes a fetched 32-bit float position straight to its export (a max of one register with
// itself: Direct3D's screen-space quads). Its target, pass and EDRAM claim are bounded by it; the
// scissor alone had made BioShock Infinite's 128x128 targets 8192 rows tall, over every EDRAM tile.
// (Xenia estimates the same extent by running the vertex shader on the CPU.) False where it cannot
// say: the scissor bounds the draw then.
bool screen_extent(const render_command &out, const std::vector<float> &xs, const std::vector<float> &ys, u32 &x1, u32 &y1) {
    if (((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) < 8192) return false;
    const u32 prim = out.initiator & 0x3f;
    float mx = 0.0f, my = 0.0f;
    for (size_t i = 0; i < xs.size(); ++i) mx = std::max(mx, xs[i]), my = std::max(my, ys[i]);
    // A rectangle's fourth corner: its diagonal's ends less the third corner (the diagonal the
    // longest of the three sides between them).
    if (prim == 8)
        for (size_t i = 0; i + 2 < xs.size(); i += 3) {
            const auto d = [&](size_t a, size_t b) { return (xs[i + a] - xs[i + b]) * (xs[i + a] - xs[i + b]) + (ys[i + a] - ys[i + b]) * (ys[i + a] - ys[i + b]); };
            const float d01 = d(0, 1), d12 = d(1, 2), d02 = d(0, 2);
            const size_t c = d12 >= d01 && d12 >= d02 ? 0 : d02 >= d01 ? 1 : 2; // the corner off the diagonal
            const size_t a = c == 0 ? 1 : 0, b = c == 2 ? 1 : 2;
            mx = std::max(mx, xs[i + a] + xs[i + b] - xs[i + c]), my = std::max(my, ys[i + a] + ys[i + b] - ys[i + c]);
        }
    i32 ox, oy;
    window_offset(out, ox, oy);
    // One past the last pixel a sample at most mx reaches: a pixel's samples lie within 0.375 of its
    // centre, whichever half-pixel convention, so none of pixel ceil(mx + 0.375) is covered. Tight,
    // not a pixel over: a 4x-MSAA surface's EDRAM rows are 8 pixels, so a rectangle to 359.5 taken
    // as reaching 361 claimed a tile row past the surface (Dishonored's 640x360 4x depth clear over
    // its 8:8:8:8 colour target's first row of tiles, whose bits then came back as a red bar).
    x1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(mx + 0.375f)) + ox, 1, 16384));
    y1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(my + 0.375f)) + oy, 1, 16384));
    return true;
}

// The pixels a draw of one upright rectangle covers whole (render_command::cover_x0): a rectangle list's three corners, two
// of its sides along the axes. A pixel's samples lie within 0.375 of its centre (a single-sampled one's at it; the wider
// bound for all), its centre at its number or half past it by PA_SU_VTX_CNTL bit 0.
void rectangle_cover(const std::vector<float> &xs, const std::vector<float> &ys, render_command &out, bool &exact) {
    exact = false;
    if ((out.initiator & 0x3f) != 8 || xs.size() != 3) return;
    const auto upright = [&](size_t corner, size_t a, size_t b) {
        return (xs[corner] == xs[a] && ys[corner] == ys[b]) || (xs[corner] == xs[b] && ys[corner] == ys[a]);
    };
    if (!upright(0, 1, 2) && !upright(1, 0, 2) && !upright(2, 0, 1)) return;
    const auto [x0, x1] = std::minmax_element(xs.begin(), xs.end());
    const auto [y0, y1] = std::minmax_element(ys.begin(), ys.end());
    const float centre = out.reg(CTX::PA_SU_VTX_CNTL) & 1 ? 0.5f : 0.0f;
    const u32 msaa = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    const float reach = msaa ? 0.375f : 0.0f;
    i32 ox, oy;
    window_offset(out, ox, oy);
    out.cover_x0 = static_cast<i32>(std::ceil(*x0 - centre + reach)) + ox, out.cover_y0 = static_cast<i32>(std::ceil(*y0 - centre + reach)) + oy;
    // (A sample on the right or bottom edge is not the rectangle's.)
    out.cover_x1 = static_cast<i32>(std::ceil(*x1 - centre - reach)) + ox, out.cover_y1 = static_cast<i32>(std::ceil(*y1 - centre - reach)) + oy;
    if (out.cover_x1 <= out.cover_x0 || out.cover_y1 <= out.cover_y0) out.cover_x0 = out.cover_y0 = out.cover_x1 = out.cover_y1 = 0;
    // (No pixel partly in it: every one a sample reaches has all of them in.)
    exact = out.cover_x1 > out.cover_x0 && std::ceil(*x0 - centre - reach) == std::ceil(*x0 - centre + reach) && std::ceil(*y0 - centre - reach) == std::ceil(*y0 - centre + reach) &&
            std::ceil(*x1 - centre - reach) == std::ceil(*x1 - centre + reach) && std::ceil(*y1 - centre - reach) == std::ceil(*y1 - centre + reach);
}

// The vertex fetch whose first `components` an export of the vertex shader's hands on as they are (a max of the register with
// itself, 32-bit floats, no other step writing it between); null where it is anything else. `what`: 62 the position, 0-15.
const UCODE::vertex_fetch *handed_on(const shader &s, u64 met, u32 what, u32 components) {
    const auto &steps = s.program.steps;
    const u32 mask = (1u << components) - 1;
    size_t at = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &st = steps[i];
        if (st.what == UCODE::step::kind::loop_start) return nullptr;
        if (st.what != UCODE::step::kind::alu || !st.op.exporting || !UCODE::runs(st, met) || st.op.vector_dest != what) continue;
        if (at != steps.size()) return nullptr;
        at = i;
    }
    if (at == steps.size()) return nullptr;
    const auto &a = steps[at].op;
    const auto &p = a.src[0], &q = a.src[1];
    if (a.vector_op != UCODE::V_MAX || (a.vector_mask & mask) != mask || (a.scalar_mask & mask) || a.vector_clamp || steps[at].predicated || steps[at].saved ||
        !p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative)
        return nullptr;
    for (u32 k = 0; k < components; ++k)
        if (p.swizzle[k] != k || q.swizzle[k] != k) return nullptr;
    const u32 reg = p.index;
    const UCODE::vertex_fetch *f = nullptr;
    for (size_t i = 0; i < at; ++i) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.what == UCODE::step::kind::vertex_fetch && st.vfetch.dst_reg == reg) {
            for (u32 k = 0; k < components; ++k)
                if (st.vfetch.dst_swizzle[k] != k) return nullptr;
            if (st.predicated || st.saved) return nullptr;
            f = &st.vfetch;
        } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.dst_reg == reg) {
            return nullptr;
        } else if (st.what == UCODE::step::kind::alu && !st.op.exporting) {
            if ((st.op.vector_dest == reg && st.op.vector_mask) || (st.op.scalar_dest == reg && st.op.scalar_mask)) return nullptr;
        }
    }
    const u32 has = !f ? 0 : f->format == VF_32_32_32_32_FLOAT ? 4 : f->format == VF_32_32_32_FLOAT ? 3 : f->format == VF_32_32_FLOAT ? 2 : 0;
    return has >= components ? f : nullptr;
}

// Those components at the draw's three vertices, where they are the same at each. (screen_positions has found it a draw whose
// vertices are fetched by their index, not indexed.)
bool same_at_each(const render_command &out, const UCODE::vertex_fetch &f, u32 components, const u8 *ram, u64 ram_size, std::array<float, 4> &value) {
    const i32 m = out.vertices[f.slot];
    u32 lo = 0, hi = 0;
    if ((m < 0 && !out.vertex_keys[f.slot]) || !index_range(out, lo, hi) || hi - lo != 2) return false;
    std::span<const u8> bytes;
    if (m >= 0) bytes = out.memory[static_cast<size_t>(m)].bytes;
    else {
        const u32 at = (out.fetch[2 * f.slot] & ~3u) + 4 * out.vertex_skip[f.slot], n = out.vertex_bytes[f.slot];
        if (u64{at} + n > ram_size) return false;
        bytes = std::span<const u8>(ram + at, n);
    }
    const u32 endian = out.fetch[2 * f.slot + 1] & 3, skip = out.vertex_skip[f.slot];
    std::array<u32, 4> first{};
    for (u64 v = lo; v <= hi; ++v) {
        const u64 w = v * f.stride + f.offset;
        if (w < skip || 4 * (w - skip + components) > bytes.size()) return false;
        for (u32 k = 0; k < components; ++k) {
            u32 word;
            std::memcpy(&word, bytes.data() + 4 * (w - skip + k), 4);
            word = swap(word, endian);
            if (v == lo) first[k] = word;
            else if (first[k] != word) return false;
        }
    }
    for (u32 k = 0; k < components; ++k) value[k] = std::bit_cast<float>(first[k]);
    return true;
}

// render_command::flat, of a draw whose rectangle covers whole pixels alone.
void flat_rectangle(render_command &out, const u8 *ram, u64 ram_size) {
    std::array<float, 4> v{};
    if (const auto *f = handed_on(*out.vs, out.vs_met, 62, 3)) {
        // Its depth: the third component alone need be the same.
        UCODE::vertex_fetch z = *f;
        z.offset += 2;
        // Outside 0 to 1 it is brought to the nearer where nothing is clipped (Rise of the Tomb Raider's clears of its colour through
        // the depth: -3.7e-9).
        const bool unclipped = (out.reg(CTX::PA_CL_CLIP_CNTL) >> 16) & 1;
        if (same_at_each(out, z, 1, ram, ram_size, v) && ((v[0] >= 0.0f && v[0] <= 1.0f) || (unclipped && std::isfinite(v[0]))))
            out.flat |= render_command::FLAT_DEPTH, out.flat_z = std::clamp(v[0], 0.0f, 1.0f);
    }
    // Its colour: the pixel shader one step, an interpolator to its first output.
    const UCODE::step *only = nullptr;
    for (const auto &st : out.ps->program.steps) {
        if (!UCODE::runs(st, out.ps_met)) continue;
        if (st.what != UCODE::step::kind::alu) return;
        const auto &a = st.op;
        if (!a.exporting && !a.vector_mask && !a.scalar_mask && a.scalar_op == UCODE::S_RETAIN_PREV) continue; // a nop
        if (only) return;
        only = &st;
    }
    if (!only || !only->op.exporting || only->op.vector_dest != 0 || only->op.vector_mask != 0xf || only->op.scalar_mask || only->op.vector_clamp ||
        only->predicated || only->saved || only->op.vector_op != UCODE::V_MAX || only->op.scalar_op != UCODE::S_RETAIN_PREV)
        return;
    const auto &p = only->op.src[0], &q = only->op.src[1];
    const std::array<u8, 4> as_is{0, 1, 2, 3};
    if (!p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative ||
        p.swizzle != as_is || q.swizzle != as_is || p.index > ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) || p.index > 15)
        return;
    // (The generated parameters may stand in that register.)
    if (((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) && ((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) == p.index) return;
    if (const auto *f = handed_on(*out.vs, out.vs_met, p.index, 4); f && same_at_each(out, *f, 4, ram, ram_size, out.flat_color)) out.flat |= render_command::FLAT_COLOR;
}
