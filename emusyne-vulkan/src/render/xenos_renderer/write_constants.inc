i32 signed15(u32 v) { return static_cast<i32>(v << 17) >> 17; }

// A draw's constants block, at `k` (mapped, write-combined: written once, in order, never read): what its shaders read of the
// constants, the fetch constants and what the renderer adds.
void write_constants(u8 *k, const X::render_command &c, const u32 *vertex_base, const u32 *binding, bool gamma_as_linear, bool nudged, bool open_layouts) {
    c.put_constants(k);
    for (u32 left = c.fetch_taken; left; left &= left - 1) {
        const u32 at = X::render_command::FETCH_PART * static_cast<u32>(std::countr_zero(left));
        std::memcpy(k + FETCH_AT + 4 * at, c.fetch.data() + at, 4 * X::render_command::FETCH_PART);
    }
    const u32 vertex_slots = c.vs ? c.vs->fetch_slots : 0, pixel_slots = c.ps ? c.ps->fetch_slots : 0;
    fetch_fast_of(c.fetch.data(), k + FETCH_FAST_AT, vertex_slots | pixel_slots, vertex_slots | (nudged ? pixel_slots : 0));
    // (Sixteen slots at a time, those its fetch constants' parts hold: two parts of sixteen vertex slots, six of sixteen textures.)
    for (u32 g = 0; g < 6; ++g)
        if ((c.fetch_taken >> (2 * g)) & 3) std::memcpy(k + VERTEX_BASE_AT + 64 * g, vertex_base + 16 * g, 64);
    for (u32 g = 0; g < 2; ++g)
        if ((c.fetch_taken >> (6 * g)) & 0x3f) std::memcpy(k + TEXTURE_BINDING_AT + 64 * g, binding + 16 * g, 64);
    // (Above the alpha test's bits the depth target's format, for a pixel shader that rounds: xenos_rounded.)
    const u32 alpha[2] = {(c.reg(CTX::RB_COLORCONTROL) & 0xf) | ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) << 4, c.reg(CTX::RB_ALPHA_REF)};
    std::memcpy(k + ALPHA_AT, alpha, sizeof alpha);
    if (open_layouts && c.vs && c.vs->layout.bound) {
        std::memcpy(k + OPEN_LAYOUT_AT, c.vs->layout.table.data(), c.vs->layout.table.size() * sizeof c.vs->layout.table[0]);
        std::memcpy(k + OPEN_OUTS_AT, c.vs->layout.outs.data(), X::UCODE::open_layout::OUTS);
    }
    // The guards met: each stage's first 32, then (at the block's end) its next 32.
    const u32 met[2] = {static_cast<u32>(c.vs_met), static_cast<u32>(c.ps_met)};
    std::memcpy(k + GUARDS_AT, met, sizeof met);
    const u32 met_hi[2] = {static_cast<u32>(c.vs_met >> 32), static_cast<u32>(c.ps_met >> 32)};
    std::memcpy(k + GUARDS_HI_AT, met_hi, sizeof met_hi);
    {
        const u32 off = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const bool moved = (c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1;
        const i32 window[2] = {moved ? signed15(off) : 0, moved ? signed15(off >> 16) : 0};
        const u32 prim = c.initiator & 0x3f, kind = prim == 1 ? 1u : (prim == 2 || prim == 3) ? 2u : 0u;
        std::memcpy(k + WINDOW_AT, window, sizeof window);
        std::memcpy(k + PRIMITIVE_AT, &kind, 4);
    }
    {
        // Each colour target's exponent bias (RB_COLORn_INFO bits 20-25, signed): its output times 2^bias.
        float scale[4];
        for (u32 i = 0; i < 4; ++i) scale[i] = std::ldexp(1.0f, static_cast<i32>(c.reg(CTX::color_info(i)) << 6) >> 26);
        std::memcpy(k + COLOR_SCALE_AT, scale, sizeof scale);
    }
    std::memcpy(k + LOOPS_AT, c.loops.data(), sizeof c.loops);
    {
        // The targets held as half floats whose own formats hold less (xenos.frag's xenos_held):
        // 2:10:10:10 unsigned normalised, 7e3 (2:10:10:10 float, and as 16:16:16:16), 16:16:16:16 fixed.
        u32 clamped = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u32 g = (c.reg(CTX::color_info(i)) >> 16) & 0xf;
            // (An 8:8:8:8 gamma target held linear, gamma_as_linear: clamped as unsigned normalised, encoded
            // on its way into EDRAM's bytes.)
            clamped |= (g == 2 || (g == 1 && gamma_as_linear) ? 1u : g == 3 || g == 0xc ? 0x10u : g == 4 || g == 5 ? 0x100u : g == 1 ? 0x1000u : 0u) << i;
        }
        std::memcpy(k + CLAMP_AT, &clamped, 4);
    }
}
