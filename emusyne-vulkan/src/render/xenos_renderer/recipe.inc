// XBOX360_DEBUG_NO_ZCLIP=1 (a debugging aid): every draw's depth clamped rather than clipped, as with
// PA_CL_CLIP_CNTL's CLIP_DISABLE.
static bool debug_no_zclip() {
    static const bool on = test_env("XBOX360_DEBUG_NO_ZCLIP") != nullptr;
    return on;
}

u64 xenos_renderer::recipe::key() const {
    static_assert(sizeof(recipe) == 136 && std::is_trivially_copyable_v<recipe>);
    u32 words[sizeof(recipe) / 4];
    std::memcpy(words, this, sizeof words);
    u64 h = 0xcbf29ce484222325ull;
    for (const u32 w : words) h = mix(h, w);
    return h;
}

xenos_renderer::recipe xenos_renderer::recipe_of(const X::render_command &c, u32 interpolators, u32 param_gen,
                                                 const formats *in_pass, bool rounds) const {
    recipe r;
    r.vs = c.vs->hash;
    r.ps = c.ps->hash;
    r.interpolators = interpolators;
    r.param_gen = param_gen;
    r.prim = c.initiator & 0x3f;
    // A rectangle list (VGT_DI_PRIM_TYPE 8), the chip's screen-space rectangle: not clipped against the
    // near and far planes, its depth clamped (the host's depth clamp, as with CLIP_DISABLE). Rise of the
    // Tomb Raider builds its colour-grading LUT with rectangles whose z/w comes out -9 (a full-screen
    // quad at z 0.5 through its camera's projection): clipped here, the LUT left as stale EDRAM and its
    // menus washed out; drawn, the LUT a smooth grading table.
    constexpr u32 RECTANGLE_LIST_PRIM = 8;
    // PA_SU_SC_MODE_CNTL's culling and winding (bits 0-2); bit 3 alpha to mask (RB_COLORCONTROL bit 4:
    // the multisample state's alpha to coverage; packs made before had it 0, their meaning kept); bit 4
    // clipping off (PA_CL_CLIP_CNTL CLIP_DISABLE, bit 16): the host's depth clamp, where it has one
    // (make_pipeline; packs made before had it 0: those draws' pipelines are made again).
    r.mode = (c.reg(CTX::PA_SU_SC_MODE_CNTL) & 7) | ((c.reg(CTX::RB_COLORCONTROL) & 0x10) ? 8u : 0u) |
             (((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) || r.prim == RECTANGLE_LIST_PRIM || debug_no_zclip()) && vk->depth_clamp ? 0x10u : 0u);
    r.depth = c.reg(CTX::RB_DEPTHCONTROL);
    r.msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    r.mask = c.reg(CTX::RB_COLOR_MASK) & 0xffff;
    // Each colour target the draw uses: its format and blending.
    for (u32 i = 0; i < 4; ++i)
        if ((c.color_targets() >> i) & 1) {
            r.color[i] = color_format((c.reg(CTX::color_info(i)) >> 16) & 0xf);
            r.blend[i] = c.reg(CTX::blend_control(i));
        }
    // XBOX360_PS_PROBE (a debugging aid, xenos_shader_spirv.cpp): the probed pixel shader's draws unblended, so a
    // target dump shows the register itself, not it blended over what was there.
    static const u64 probed = test_env("XBOX360_PS_PROBE") ? std::strtoull(test_env("XBOX360_PS_PROBE"), nullptr, 16) : 0;
    if (probed && c.ps && c.ps->hash == probed)
        for (u32 i = 0; i < 4; ++i)
            if ((c.color_targets() >> i) & 1) r.blend[i] = 0x00010001;
    // In a pass of other targets: the pass's attachments where the draw writes no colour (or uses no
    // target), untouched.
    if (in_pass)
        for (u32 i = 0; i < 4; ++i)
            if (!((c.color_targets() >> i) & 1) || !((r.mask >> (4 * i)) & 0xf)) {
                r.color[i] = (*in_pass)[i];
                r.blend[i] = 0x00010001;
                r.mask &= ~(0xfu << (4 * i));
            }
    // Primitive restart: indices from memory, PA_SU_SC_MODE_CNTL's multi_prim_ib_ena (bit 21), a
    // strip or fan (Vulkan restarts no lists).
    r.restart = (c.indices >= 0 || c.index_key) && ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) && (r.prim == 3 || r.prim == 5 || r.prim == 6);
    // The inspector's wireframe: triangles over more than six vertices as their edges (a screen's
    // quad or triangle, post-processing's, stays whole).
    r.wire = wireframe && (r.prim == 4 || r.prim == 5 || r.prim == 6 || r.prim == 13) && (c.initiator >> 16) > 6;
    // The pixel shader's depth export, where SQ_PROGRAM_CNTL's PS_EXPORT_MODE (bits 27-30, Xenia's
    // name) turns it on: one shader can be drawn both ways. BioShock Infinite builds its half-size
    // depth for occlusion queries with a shader that exports the scene's depth (mode 3) and draws
    // its query boxes with the same shader, mode 0: with its export on there, each box took the
    // depth under it, failed the test and its query counted none. Bit 0 taken as the switch
    // (inferred: its modes 2, 4 and 6 come with shaders that export no depth, 3 with one that does).
    const u32 export_mode = (c.reg(CTX::SQ_PROGRAM_CNTL) >> 27) & 0xf;
    r.depth_export = c.ps->program.exports_depth && (export_mode & 1) ? 1u : 0u;
    // A depth-only draw (RB_MODECONTROL 5) whose pixel shader writes no depth: its kills do not
    // discard (Xenia's notes: no pixel shader runs in that mode unless it writes depth). Mass
    // Effect's occlusion query boxes are drawn so, their pixel shader ending in Direct3D's alpha
    // test (alpha 0 against 0.5): run for its kills, every box counted none and what it stood for
    // went undrawn (the Normandy's cockpit, its crew).
    if ((c.reg(CTX::RB_MODECONTROL) & 7) == 5 && !r.depth_export) r.depth_export = 2;
    // The tests before the shader (EARLY_TESTS) where the draw drops no pixel after them: early_possible, and the alpha
    // test off (RB_COLORCONTROL bit 3).
    if (rounds) r.depth_export |= ROUNDS_DEPTH;
    if (tests_early && early_possible(r.depth_export, r.mode, c.ps->kills) && !(c.reg(CTX::RB_COLORCONTROL) & 8)) r.depth_export |= EARLY_TESTS;
    // The conversion each slot the pixel shader samples needs, for its module's fetches (xenos_fetch_result's `known`).
    // XBOX360_FETCH_CODES=0 (a test switch): none named, each fetch takes the draw's.
    static const bool named = !(test_env("XBOX360_FETCH_CODES") && test_env("XBOX360_FETCH_CODES")[0] == '0');
    u32 sampled = 0;
    for (u32 m = c.ps->fetch_slots; m; m &= m - 1, ++sampled) {
        const u32 *f = &c.fetch[6 * static_cast<u32>(std::countr_zero(m))];
        const u32 code = fetch_code(f);
        if (!fetch_common(code, f)) r.depth_export |= SLOTS_ANY;
        if (named && sampled < r.fetches.size()) r.fetches[sampled] = static_cast<u16>(0x8000u | code | fetch_bound(f));
    }
    // Whether the constants the pixel shader reads are all of an ordinary size (xenos_shader_generator::module). Not known of
    // those an export of the GPU's has still to write.
    if (named && c.rare().constant_reads.empty()) {
        u32 largest = 0;
        if (c.taken_ps != c.ps.get()) largest = ~0u; // (its words are another's)
        else
            for (const u16 i : c.ps->constant_words) largest = std::max(largest, c.alu[c.alu_vs + i] & 0x7fffffffu);
        r.depth_export |= largest < (127u + xenos_shader_generator::CONSTANT_BOUND) << 23 ? CONSTANTS_BOUNDED : CONSTANTS_ANY;
    } else if (named) {
        r.depth_export |= CONSTANTS_ANY;
    }
    // What the draw's boolean constants turn off, left out of its shaders. The chip jumps over it: every material of a game's one
    // large shader had run the parts of all the others and dropped them. XBOX360_GUARDS=0 (a test switch): so still.
    static const bool by_guards = !(test_env("XBOX360_GUARDS") && test_env("XBOX360_GUARDS")[0] == '0');
    if (by_guards && !(c.vs->program.guards.empty() && c.ps->program.guards.empty()))
        r.depth_export |= GUARDS_KNOWN, r.vs_guards = c.vs_met, r.ps_guards = c.ps_met;
    if (c.ps->program.exports_depth && !(export_mode & 1))
        report_unmodelled("xenos renderer", "a pixel shader's depth export off (SQ_PROGRAM_CNTL PS_EXPORT_MODE bit 0 clear): the rasterised depth, by mode", export_mode);
    if ((export_mode & 1) && !c.ps->program.exports_depth)
        report_unmodelled("xenos renderer", "SQ_PROGRAM_CNTL PS_EXPORT_MODE bit 0 with a pixel shader that exports no depth: ignored, by mode", export_mode);
    if (export_mode & ~1u)
        report_unmodelled("xenos renderer", "SQ_PROGRAM_CNTL PS_EXPORT_MODE bits 1-3: not modelled, by mode", export_mode);
    // (3 and 4, tests: every program's, and those of half the recipes, so that a depth pre-pass and the pass after it differ in it.)
    const int mode = general_mode();
    return (mode == 2 && has_general(*c.ps)) || mode == 3 || (mode == 4 && r.key() & 1) ? general_of(r) : r;
}

int xenos_renderer::general_mode() {
    static const int mode = [] {
        const char *e = test_env("XBOX360_GENERAL");
        return e ? std::atoi(e) : 1;
    }();
    return mode;
}

void xenos_renderer::draw_inputs(const X::render_command &c, u32 &interpolators, u32 &param_gen) {
    interpolators = std::min(16u, ((c.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) + 1);
    // The generated parameters' register (SQ_CONTEXT_MISC bits 8-15) where SQ_PROGRAM_CNTL asks for them.
    param_gen = ((c.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) ? (c.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff : xenos_shader_generator::NO_PARAM_GEN;
}
