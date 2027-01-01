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
    // (make_pipeline; packs made before had it 0: those draws' pipelines are made again); bit 5 polygons as their edges
    // (render_command::as_edges; such draws stopped the machine before, so no pack has one without it).
    r.mode = (c.reg(CTX::PA_SU_SC_MODE_CNTL) & 7) | ((c.reg(CTX::RB_COLORCONTROL) & 0x10) ? 8u : 0u) |
             (((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) || r.prim == RECTANGLE_LIST_PRIM || debug_no_zclip()) && vk->depth_clamp ? 0x10u : 0u) |
             (c.as_edges() ? 0x20u : 0u);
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

void xenos_renderer::words_cleared(target &t, i32 x0, i32 y0, i32 x1, i32 y1) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, false)), th = static_cast<i32>(tile_height(t.msaa)), per_row = (static_cast<i32>(t.pitch) + tw - 1) / tw;
    const i32 w = static_cast<i32>(t.width), h = static_cast<i32>(t.height);
    for (i32 ty = std::max(0, (y0 + th - 1) / th); ty * th < h && std::min(ty * th + th, h) <= y1; ++ty)
        for (i32 tx = std::max(0, (x0 + tw - 1) / tw); tx < per_row && tx * tw < w && std::min(tx * tw + tw, w) <= x1; ++tx)
            t.word_tile((t.base + static_cast<u32>(ty * per_row + tx)) % EDRAM_TILES, false);
}

bool xenos_renderer::depth_rounds(const X::render_command &c, const target *zt) const {
    if (!zt || !zt->words()) return false;
    const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), test = (dc >> 4) & 7;
    const bool equal = test == 2 || test == 5;
    if (!(dc & 2) || !(equal || ((dc & 4) && zt->words_equal(batch_number))) || c.flat) return false;
    if (zt->samples == VK_SAMPLE_COUNT_1_BIT) return !equal || zt->unrounded_at <= zt->words_at || ((dc & 4) && zt->words_equal(batch_number));
    report_unmodelled("xenos renderer", "a draw testing for equal depth, or writing depth, among depths that came back from EDRAM's words in a multisampled "
                                        "target: its own not rounded as those are (it would take a run of the pixel shader for each sample)", zt->msaa);
    return false;
}

u32 xenos_renderer::unblended_of(const recipe &r) {
    u32 unblended = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 b = r.blend[i];
        const VkFormat color = static_cast<VkFormat>(r.color[i]);
        if (color != VK_FORMAT_UNDEFINED && (b & 0x1fff1fff) != 0x00010001 && !blendable(color)) {
            report_unmodelled("xenos renderer", "a draw blending into a colour format the device cannot blend: drawn unblended");
            unblended |= 1u << i;
        }
    }
    return unblended;
}

xenos_renderer::fixed_state xenos_renderer::fixed_state_of(const recipe &r, u32 unblended) {
    const u32 prim = r.prim, mode = r.mode, depth = r.depth, mask = r.mask;
    fixed_state s;
    auto &[primitives, restart, raster, depth_stencil, attachments, attachment_count, msaa, coverage] = s;
    msaa = r.msaa, coverage = (r.mode & 8) != 0;
    // A rectangle list is drawn as two triangles a rectangle (xenos.vert).
    primitives = prim == 8 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topology(prim);
    restart = r.restart != 0;
    // PA_SU_SC_MODE_CNTL: bit 0 culls front faces, bit 1 back faces; bit 2 front faces are clockwise.
    raster.polygonMode = r.wire || (mode & 0x20) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.cullMode = ((mode & 1) ? VK_CULL_MODE_FRONT_BIT : 0) | ((mode & 2) ? VK_CULL_MODE_BACK_BIT : 0);
    // A rectangle list is never culled (inferred; no source states it): Dishonored (17559) builds
    // the half-size depth its occlusion queries test from a rectangle drawn with back faces culled
    // and the face bit set (PA_SU_SC_MODE_CNTL 0x18006), its three corners (drawn in their own
    // order, xenos.vert) back-facing by the rules that hold for this renderer's triangles; on the
    // console it draws (Xenia's backends also leave non-polygon primitives unculled; whether its
    // rectangles count as polygons there was not found). Culled here, the half-size depth kept
    // the shadow maps' leftovers sharing its EDRAM (mostly the nearest depth), ~90% of the queries
    // counted none, and what they stood for went undrawn: the boat ride's heads among them.
    // XBOX360_RECT_CULL=1 (a bisecting aid): culled by the register, as before 2026-12-10.
    static const bool rect_cull = test_env("XBOX360_RECT_CULL") != nullptr;
    if (prim == 8 && !rect_cull) raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = (mode & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    // Clipping off (mode bit 4, recipe_of): depth clamped per fragment and nothing clipped at the near
    // and far planes, as the chip draws such primitives (Direct3D's fast clears, below 0).
    raster.depthClampEnable = (mode & 0x10) ? VK_TRUE : VK_FALSE;
    raster.depthBiasEnable = VK_TRUE; // each draw's slope factor (0: none); its constant is in the window transform (but for half a step of a rounded depth)
    raster.lineWidth = 1.0f;
    // RB_DEPTHCONTROL: stencil 0, z 1, z write 2, z function 4-6, stencil function 8-10, its fail,
    // pass and depth-fail operations 11-13, 14-16, 17-19 (Xenos's numbering is Vulkan's for both).
    depth_stencil.depthTestEnable = (depth & 2) != 0;
    // XBOX360_DEBUG_UNTESTED_EMPTY=1 (a bisecting aid): draws that write neither colour nor depth (an
    // occlusion query's box) drawn with no depth test, whether a query counts none for its test.
    static const bool untested_empty = test_env("XBOX360_DEBUG_UNTESTED_EMPTY") != nullptr;
    if (untested_empty && !(depth & 4) && !(mask & 0xffff)) depth_stencil.depthTestEnable = VK_FALSE;
    depth_stencil.depthWriteEnable = (depth & 2) && (depth & 4);
    depth_stencil.depthCompareOp = static_cast<VkCompareOp>((depth >> 4) & 7);
    // XBOX360_DEBUG_ZFUNC=control:function (a bisecting aid, hex control): draws whose RB_DEPTHCONTROL is
    // exactly `control` given z function `function` (0-7) instead.
    static const auto zfunc_override = [] {
        std::pair<u32, int> o{0, -1};
        if (const char *v = test_env("XBOX360_DEBUG_ZFUNC")) {
            unsigned control = 0;
            int function = -1;
            if (std::sscanf(v, "%x:%d", &control, &function) == 2) o = {control, function & 7};
        }
        return o;
    }();
    if (zfunc_override.second >= 0 && depth == zfunc_override.first)
        depth_stencil.depthCompareOp = static_cast<VkCompareOp>(zfunc_override.second);
    depth_stencil.stencilTestEnable = (depth & 1) != 0;
    depth_stencil.front.compareOp = static_cast<VkCompareOp>((depth >> 8) & 7);
    depth_stencil.front.failOp = static_cast<VkStencilOp>((depth >> 11) & 7);
    depth_stencil.front.passOp = static_cast<VkStencilOp>((depth >> 14) & 7);
    depth_stencil.front.depthFailOp = static_cast<VkStencilOp>((depth >> 17) & 7);
    depth_stencil.back = depth_stencil.front;
    // Bit 7: the back faces' own stencil, its function and operations in bits 20-31 as the front's.
    if (depth & 0x80) {
        depth_stencil.back.compareOp = static_cast<VkCompareOp>((depth >> 20) & 7);
        depth_stencil.back.failOp = static_cast<VkStencilOp>((depth >> 23) & 7);
        depth_stencil.back.passOp = static_cast<VkStencilOp>((depth >> 26) & 7);
        depth_stencil.back.depthFailOp = static_cast<VkStencilOp>((depth >> 29) & 7);
    }
    // RB_BLENDCONTROL0-3: colour source 0-4, function 5-7, destination 8-12; alpha the same from 16.
    // RB_COLOR_MASK: four bits a target. One state per colour attachment of the pass, up to the last
    // the draw uses (none written where unused).
    for (u32 i = 0; i < 4; ++i) {
        if (static_cast<VkFormat>(r.color[i]) == VK_FORMAT_UNDEFINED) continue;
        attachment_count = i + 1;
        VkPipelineColorBlendAttachmentState &attachment = attachments[i];
        const u32 b = r.blend[i];
        attachment.srcColorBlendFactor = blend_factor(b & 0x1f);
        attachment.colorBlendOp = blend_op((b >> 5) & 7);
        attachment.dstColorBlendFactor = blend_factor((b >> 8) & 0x1f);
        attachment.srcAlphaBlendFactor = blend_factor((b >> 16) & 0x1f);
        attachment.alphaBlendOp = blend_op((b >> 21) & 7);
        attachment.dstAlphaBlendFactor = blend_factor((b >> 24) & 0x1f);
        attachment.blendEnable = (b & 0x1fff1fff) != 0x00010001 && !((unblended >> i) & 1);
        attachment.colorWriteMask = (mask >> (4 * i)) & 0xf;
    }
    return s;
}

void xenos_renderer::set_state(VkCommandBuffer cb, const recipe &r, bool samples) {
    const fixed_state s = fixed_state_of(r, unblended_of(r));
    if (recorder && recorder->records(cb)) return recorder->put([vk = vk, s, samples](VkCommandBuffer to) { make_state(vk, to, s, samples); });
    make_state(vk, cb, s, samples);
}

void xenos_renderer::make_state(const vk_context *vk, VkCommandBuffer cb, const fixed_state &s, bool samples) {
    if (samples) {
        const VkSampleCountFlagBits count = samples_of(s.msaa);
        vk->CmdSetRasterizationSamples(cb, count);
        vk->CmdSetAlphaToCoverageEnable(cb, s.coverage);
        if (vk->sample_locations_2x) {
            vk->CmdSetSampleLocationsEnable(cb, count == VK_SAMPLE_COUNT_2_BIT);
            if (count == VK_SAMPLE_COUNT_2_BIT) vk->CmdSetSampleLocations(cb, &xenos_2x_places().sampleLocationsInfo);
        }
    }
    vk->CmdSetPrimitiveTopology(cb, s.topology);
    vk->CmdSetPrimitiveRestartEnable(cb, s.restart);
    vk->CmdSetPolygonMode(cb, s.raster.polygonMode);
    vk->CmdSetCullMode(cb, s.raster.cullMode);
    vk->CmdSetFrontFace(cb, s.raster.frontFace);
    if (vk->depth_clamp) vk->CmdSetDepthClampEnable(cb, s.raster.depthClampEnable);
    vk->CmdSetDepthTestEnable(cb, s.depth_stencil.depthTestEnable);
    vk->CmdSetDepthWriteEnable(cb, s.depth_stencil.depthWriteEnable);
    vk->CmdSetDepthCompareOp(cb, s.depth_stencil.depthCompareOp);
    vk->CmdSetStencilTestEnable(cb, s.depth_stencil.stencilTestEnable);
    const auto stencil = [&](VkStencilFaceFlags face, const VkStencilOpState &o) { vk->CmdSetStencilOp(cb, face, o.failOp, o.passOp, o.depthFailOp, o.compareOp); };
    stencil(VK_STENCIL_FACE_FRONT_BIT, s.depth_stencil.front);
    stencil(VK_STENCIL_FACE_BACK_BIT, s.depth_stencil.back);
    if (!s.attachment_count) return;
    VkBool32 enables[4]{};
    VkColorBlendEquationEXT equations[4]{};
    VkColorComponentFlags masks[4]{};
    for (u32 i = 0; i < s.attachment_count; ++i) {
        const VkPipelineColorBlendAttachmentState &a = s.attachments[i];
        enables[i] = a.blendEnable;
        equations[i] = {a.srcColorBlendFactor, a.dstColorBlendFactor, a.colorBlendOp, a.srcAlphaBlendFactor, a.dstAlphaBlendFactor, a.alphaBlendOp};
        masks[i] = a.colorWriteMask;
    }
    vk->CmdSetColorBlendEnable(cb, 0, s.attachment_count, enables);
    vk->CmdSetColorBlendEquation(cb, 0, s.attachment_count, equations);
    vk->CmdSetColorWriteMask(cb, 0, s.attachment_count, masks);
}

// What a pipeline leaves to the draw; `open`: all of make_state's too, `samples`: with its samples.
std::vector<VkDynamicState> xenos_renderer::dynamic_states(bool open, bool colour, bool samples) const {
    std::vector<VkDynamicState> states = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                          VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                          VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS};
    if (!open) return states;
    states.insert(states.end(),
                  {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT, VK_DYNAMIC_STATE_POLYGON_MODE_EXT,
                   VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
                   VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
                   VK_DYNAMIC_STATE_STENCIL_OP_EXT});
    if (vk->depth_clamp) states.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
    if (colour)
        states.insert(states.end(), {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                                     VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT});
    if (samples) {
        states.insert(states.end(), {VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT});
        if (vk->sample_locations_2x) states.insert(states.end(), {VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT});
    }
    return states;
}

VkPipeline xenos_renderer::pipeline_there(const X::render_command &c) const {
    if (!c.vs || !c.ps) return VK_NULL_HANDLE;
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe r = recipe_of(c, interpolators, param_gen, nullptr);
    if (r.wire) return VK_NULL_HANDLE;
    const auto found = pipelines.find(r.key());
    return found != pipelines.end() ? found->second : VK_NULL_HANDLE;
}

VkPipeline xenos_renderer::pipeline_waited(const X::render_command &c, u32 interpolators, u32 param_gen, const formats *in_pass, u32 &wait_ms, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    const auto from = std::chrono::steady_clock::now();
    bool not_ready = false;
    const VkPipeline p = pack_take(key, true, not_ready, false, wait_ms, true);
    const u64 ns = ns_since(from);
    wait_ms -= std::min(wait_ms, static_cast<u32>(ns / 1'000'000));
    ++job_now.waited, job_now.waited_ns += ns;
    if (stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw waited %.1f ms for its pipeline %016llx, not to be left out%s\n", stamp, ns / 1e6,
                     static_cast<unsigned long long>(key), p ? "" : ": not built in the time its batch has for that");
    }
    if (!p) return VK_NULL_HANDLE;
    ++draws_waited_for;
    draws_waited_ns += ns;
    pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}

VkPipeline xenos_renderer::pipeline(const X::render_command &c, u32 interpolators, u32 param_gen, std::string &error,
                                    const formats *in_pass, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    pipeline_not_ready = false;
    open_given = mixed_given = whole_given = false;
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    // Built ahead by the shader pack's threads (from an earlier run's pack, or this batch's lookahead,
    // whose recipe the pack keeps now).
    const bool async = pipeline_async && async_pipelines && pack && !r.wire;
    bool not_ready = false;
    // Where pipelines are built whole: a slower one draws for this one (found below), its own looked for when the threads have
    // built some. Each such draw went through the pack's lock and its queues: 2.1 million in a first start of Rise of the Tomb Raider.
    if (!fast_linking && async)
        if (const auto at = linked.find(key); at != linked.end()) {
            if (at->second.seen != batch_builds) {
                if (const VkPipeline p = pack_built(key)) {
                    linked.erase(at);
                    return pipelines[key] = p;
                }
                if (at->second.early)
                    if (const VkPipeline p = pack_built(at->second.early)) at->second.p = pipelines[at->second.early] = p, at->second.early = 0;
                at->second.seen = batch_builds;
            }
            general_draws += at->second.open, stageless_draws += at->second.stageless;
            if (at->second.states) open_given = whole_given = true, open_state = r;
            open_drawn(at->second, key, c);
            return at->second.p;
        }
    if (fast_linking && async) {
        const auto at = linked.find(key);
        if (fast_linking == 1 && (at == linked.end() || at->second.seen != batch_builds)) {
            if (const VkPipeline p = pack_built(key)) {
                pack_note(r, *c.vs, *c.ps);
                return pipelines[key] = p;
            }
            if (at != linked.end()) at->second.seen = batch_builds;
        }
        if (at != linked.end()) {
            ++link_draws;
            if (at->second.open) ++open_draws, stageless_draws += at->second.stageless, open_given = true, open_state = r, open_drawn(at->second, key, c);
            return at->second.p;
        }
        program_asked(*c.vs), program_asked(*c.ps);
        pack_ahead(c, in_pass, rounds); // the whole one queued where the pack does not know it, its halves in front of everything
        pack_note(r, *c.vs, *c.ps);
        if (open_states) {
            // Its program's open one until its own whole one is built.
            const recipe open = open_of(r);
            if (const VkPipeline p = linked_pipeline(open, open.key(), true)) {
                ++link_draws, ++open_draws, stageless_draws += !open.ps;
                open_given = true, open_state = r;
                linked[key] = {p, batch_builds, true, !open.ps};
                return p;
            }
            // Its pixel half alone is there: the interpreter runs its vertices until the other is.
            if (open_mixed) {
                const recipe mixed = mixed_of(open);
                u32 first, count, weight;
                if (const VkPipeline p = linked_pipeline(mixed, mixed.key(), true); p && interp_program(*c.vs, first, count, weight)) {
                    ++link_draws, ++open_draws, ++mixed_draws, stageless_draws += !open.ps;
                    open_given = mixed_given = true, open_state = r;
                    return p;
                }
            }
            ++links_without;
            pipeline_not_ready = true;
            return VK_NULL_HANDLE;
        }
        const bool longer = has_general(*c.ps);
        const recipe any = longer || stands_in() ? general_of(r) : recipe{};
        if (!longer && stands_in()) stand_in_met(r, key, any);
        if (const VkPipeline p = linked_pipeline(r, key, true)) {
            ++link_draws;
            return p;
        }
        // Its general variant (general_mode; stands_in), linked of its halves where they are there; a long program's asked for
        // behind this draw's own.
        if (longer || stands_in()) {
            const u64 any_key = any.key();
            const auto there = linked.find(any_key);
            if (const VkPipeline p = any_key == key ? VK_NULL_HANDLE : there != linked.end() ? there->second.p : linked_pipeline(any, any_key, false)) {
                ++link_draws, ++(longer ? general_draws : stand_in_draws);
                return p;
            }
            if (longer && any_key != key) general_halves(any, *c.vs, *c.ps);
        }
        // The one without early tests draws the same pixels: whole, where it is at hand.
        if (r.depth_export & EARLY_TESTS) {
            recipe plain = r;
            plain.depth_export &= ~EARLY_TESTS;
            const u64 plain_key = plain.key();
            if (const auto found = pipelines.find(plain_key); found != pipelines.end()) return found->second;
            if (const VkPipeline p = pack_built(plain_key)) return pipelines[plain_key] = p;
        }
        ++links_without;
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    if (!r.wire) program_asked(*c.vs), program_asked(*c.ps);
    // Its tests early: the pipeline without them draws the same pixels (the tests after the shader). Where that one is at
    // hand (a pack of before the early tests holds it) it draws until its own is built, with no moment's wait for that.
    VkPipeline plain_pipeline = VK_NULL_HANDLE;
    u64 plain_key = 0;
    if (r.depth_export & EARLY_TESTS) {
        recipe plain = r;
        plain.depth_export &= ~EARLY_TESTS;
        plain_key = plain.key();
        if (const auto found = pipelines.find(plain_key); found != pipelines.end()) plain_pipeline = found->second;
    }
    // A long program's general variant: the same pixels too, whatever this draw's guards, conversions and constants.
    const bool with_general = async && general_for(r, c);
    if (async && (with_general || (open_layouts && !open_states))) note_form(*c.vs); // (general_at's, stageless_for's)
    // (One with no pixel stage: its own with its vertex program's form stands in, as a general variant does.)
    const bool stageless = async && !with_general && stageless_for(r, c);
    const bool general = with_general || stageless;
    const recipe any = stageless ? stageless_at(r) : general ? general_at(r) : recipe{};
    const u64 any_key = general ? any.key() : 0;
    const bool any_open = with_general && general_open; // (it takes this draw's state: set_state)
    bool plain_open = false;
    if (general && !plain_pipeline && any_key != key)
        if (const auto found = pipelines.find(any_key); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open;
    // (Its general variant without the early tests, built for a draw with the alpha test on: the same pixels, until the early one is.)
    bool late_general = false;
    if (with_general && !plain_pipeline && any_key != key && (any.depth_export & general_keeps)) {
        recipe late = any;
        late.depth_export &= ~EARLY_TESTS;
        if (const auto found = pipelines.find(late.key()); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open, late_general = true;
    }
    // One a compile thread is building is waited for a moment only where the draw would be left out. With the interpreter
    // it is drawn meanwhile: a pipeline takes tens to hundreds of ms to build, so the moment ended without it for nearly
    // every draw, and each draw of a state being built waited one (2 ms asked last 13-16 ms on Windows: five draws of
    // such states a batch held Far Cry 3's first scene at ten pictures a second while its pipelines were built).
    if (const VkPipeline p = pack_take(key, async, not_ready, false, plain_pipeline || interp_mode ? 0 : 2)) {
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        return pipelines[key] = p;
    }
    if (async && !not_ready) {
        // Unknown to the pack: queued for its threads (the batch's lookahead queues most first).
        pack_ahead(c, in_pass, rounds);
        bool queued = false;
        if (const VkPipeline p = pack_take(key, true, queued)) { // built in the meantime
            pack_note(r, *c.vs, *c.ps);
            return pipelines[key] = p;
        }
        not_ready = queued;
    }
    if (not_ready) {
        // The pack keeps its recipe from now, not from the draw that takes the pipeline: a state drawn for less time than
        // its pipeline takes to build was never taken, and met again unbuilt at every start.
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        if (plain_pipeline) {
            general_draws += general;
            // (The late one: the early one is asked for, and takes its place when the threads have built some.)
            u64 early_key = 0;
            if (late_general) {
                if (const VkPipeline early = pack_general(any, *c.vs, *c.ps)) plain_pipeline = pipelines[any_key] = early;
                else early_key = any_key;
            }
            linked[key] = {plain_pipeline, batch_builds, general, stageless};
            linked[key].early = early_key;
            if (plain_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
            return plain_pipeline;
        }
        if (r.depth_export & EARLY_TESTS) {
            bool plain_not_ready = false;
            if (const VkPipeline p = pack_take(plain_key, true, plain_not_ready)) return pipelines[plain_key] = p;
        }
        if (general && any_key != key) {
            const u64 likely = interp_mode && !fast_linking ? interp_estimate(c, !pixels_idle(r, c)) : 0;
            // (Built among the spare jobs meanwhile, or asked for in front by pack_ahead: not asked for here.)
            if (const VkPipeline p = general_always ? pack_general(any, *c.vs, *c.ps, false, likely) : pack_built(any_key)) {
                ++general_draws;
                linked[key] = {p, batch_builds, true, stageless};
                if (any_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
                return pipelines[any_key] = p;
            }
            // Its vertex program still to compile: the interpreter's vertex stage beside its pixel program until then (general_mixed).
            if (general_mixed && any_open && !pack_vertex_compiled(any)) {
                const recipe mixed = mixed_of(any);
                const u64 mixed_key = mixed.key();
                VkPipeline p = VK_NULL_HANDLE;
                if (const auto found = pipelines.find(mixed_key); found != pipelines.end()) p = found->second;
                else if ((p = pack_general(mixed, *c.vs, *c.ps, false, likely))) pipelines[mixed_key] = p;
                u32 first, count, weight;
                if (p && interp_program(*c.vs, first, count, weight)) {
                    ++general_draws, ++mixed_draws;
                    open_given = mixed_given = whole_given = true, open_state = r;
                    return p;
                }
            }
        }
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    // Built here, the draw waiting: a stall the pack spares the next run.
    const auto start = std::chrono::steady_clock::now();
    const VkShaderModule vs = shader_module(*c.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (r.prim == 8 ? VERTEX_RECTANGLES : 0) | (r.depth_export & GUARDS_KNOWN), {}, r.vs_guards, error),
                         ps = vs ? shader_module(*c.ps, interpolators, param_gen, r.depth_export, r.fetches, r.ps_guards, error) : VK_NULL_HANDLE;
    if (!ps) return VK_NULL_HANDLE;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    VkPipeline p{};
    if (fast_linking == 2 && !r.wire) {
        // XBOX360_FAST_LINK=only where the draws build their own (a replay): the same halves, made and linked here.
        const u32 unblended = unblended_of(r);
        VkPipeline halves[2] = {make_part(r, VERTEX_HALF, vs, pass, unblended, pipeline_cache),
                                make_part(r, PIXEL_HALF, draws_pixels(r, unblended) ? ps : VK_NULL_HANDLE, pass, unblended, pipeline_cache)};
        if (halves[0] && halves[1]) p = link_halves(r, pass, unblended, halves[0], halves[1]);
        // (A linked pipeline needs its halves for as long as it is drawn with.)
        own_halves.insert(own_halves.end(), std::begin(halves), std::end(halves));
    } else p = make_pipeline(r, vs, ps, pass, unblended_of(r), pipeline_cache);
    if (!p) {
        error = "xenos renderer: a draw's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++draw_builds;
    draw_build_ns += ns;
    ++job_now.built, job_now.built_ns += ns;
    draw_build_max_ns = std::max(draw_build_max_ns, ns);
    // Each long one, stamped to set beside a hitch (the core's [xbox360 hitch] lines, a recording).
    if (ns >= 5'000'000 && stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw built its pipeline %016llx: %.1f ms (%s; vs %zu, ps %zu words)\n", stamp,
                     static_cast<unsigned long long>(key), ns / 1e6,
                     in_pass ? "for a pass of other targets" : !async ? "no background build asked" : "not queued for the pack's threads",
                     c.vs->words.size(), c.ps->words.size());
    }
    if (!r.wire) pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}

// The interpreter's push constants: the vertex skeleton's (push_block), then each stage's program
// in the steps buffer and the pixel shader's inputs (xenos_interp.vert, .frag).
struct interp_push_block {
    push_block draw;
    u32 program[4]; // the vertex shader's first step and count, the pixel shader's
    u32 inputs[4];  // the interpolators the pixel shader starts with, param_gen's register, kills discard | the vertex shader's
                    // exports << 8, the pixel shader's first register (xenos_interpreter::shape)
};

bool xenos_renderer::interp_setup() {
    // XBOX360_INTERP_DYNAMIC=0: every state baked, a pipeline each.
    static const char *dynamic = test_env("XBOX360_INTERP_DYNAMIC");
    interp_dynamic = INTERP_BUILT_AHEAD && vk->dynamic_topology && !(dynamic && *dynamic == '0');
    // Its shaders ask a subgroup whether any of it still runs a step (vote). Where the device has no such question in both stages each
    // invocation asks itself: slower, the steps then its own, and as right.
    VkPhysicalDeviceSubgroupProperties groups{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &groups};
    vkGetPhysicalDeviceProperties2(vk->phys, &properties);
    constexpr VkShaderStageFlags BOTH = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const bool vote = (groups.supportedOperations & VK_SUBGROUP_FEATURE_VOTE_BIT) && (groups.supportedStages & BOTH) == BOTH &&
                      !(test_env("XBOX360_INTERP_VOTE") && test_env("XBOX360_INTERP_VOTE")[0] == '0');
    interp_stamp = 0xcbf29ce484222325ull;
    std::vector<u32> alone;
    const auto module = [&](std::span<const u32> code, VkShaderModule &out) {
        code = with_textures(code);
        for (const u32 w : code) interp_stamp = (interp_stamp ^ w) * 0x100000001b3ull;
        if (!vote) {
            alone.assign(code.begin(), code.end());
            for (size_t at = 5; at < alone.size() && alone[at] >> 16; at += alone[at] >> 16) {
                u32 *w = &alone[at];
                if (w[0] == (2u << 16 | 17) && w[1] >= 61 && w[1] <= 68) w[1] = 1; // OpCapability GroupNonUniform*: Shader (once more)
                else if (w[0] == (5u << 16 | 335)) w[0] = 4u << 16 | 83, w[3] = w[4], w[4] = 1u << 16; // OpGroupNonUniformAny: OpCopyObject, OpNop
            }
            code = alone;
        }
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size_bytes();
        mi.pCode = code.data();
        return vkCreateShaderModule(device, &mi, nullptr, &out) == VK_SUCCESS;
    };
    using namespace xenos_interpreter;
    if (!module(xenos_interp_vs_any_spv, interp_vs[ANY]) || !module(xenos_interp_vs_small_spv, interp_vs[SMALL]) ||
        !module(xenos_interp_vs_middle_spv, interp_vs[MIDDLE]) || !module(xenos_interp_vs_rectangles_spv, interp_vs_rectangles) ||
        !module(xenos_interp_fs_any_spv, interp_fs[ANY][0]) || !module(xenos_interp_fs_depth_any_spv, interp_fs[ANY][1]) ||
        !module(xenos_interp_fs_rounded_any_spv, interp_fs[ANY][2]) || !module(xenos_interp_fs_small_spv, interp_fs[SMALL][0]) ||
        !module(xenos_interp_fs_depth_small_spv, interp_fs[SMALL][1]) || !module(xenos_interp_fs_rounded_small_spv, interp_fs[SMALL][2]) ||
        !module(xenos_interp_fs_middle_spv, interp_fs[MIDDLE][0]) || !module(xenos_interp_fs_depth_middle_spv, interp_fs[MIDDLE][1]) ||
        !module(xenos_interp_fs_rounded_middle_spv, interp_fs[MIDDLE][2]))
        return false;
    // Set 2: the steps; sets 0 and 1 the draw's own (the same set layouts, so its sets bind here too).
    const VkDescriptorSetLayoutBinding steps{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &steps;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &interp_set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayout sets[3] = {set_layout, texture_set_layout, interp_set_layout};
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(interp_push_block)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 3;
    pli.pSetLayouts = sets;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pli, nullptr, &interp_layout) != VK_SUCCESS) return false;
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 1;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &size;
    if (vkCreateDescriptorPool(device, &pci, nullptr, &interp_pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = interp_pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &interp_set_layout;
    if (vkAllocateDescriptorSets(device, &dai, &interp_set) != VK_SUCCESS) return false;
    if (!make_buffer(INTERP_STEP_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, interp_steps) || !interp_steps.mapped) return false;
    const VkDescriptorBufferInfo info{interp_steps.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = interp_set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    interp_used = 0;
    return true;
}

void xenos_renderer::interp_teardown() {
    if (stencil_bit_copies) std::fprintf(stderr, "[xenos renderer] %llu copies into depth targets with their stencil bit by bit\n", static_cast<unsigned long long>(stencil_bit_copies));
    if (linked_waits)
        std::fprintf(stderr, "[xenos] %llu draws waited for the halves of their pipelines, past what the interpreter may draw of a batch: %.1f ms in all\n",
                     static_cast<unsigned long long>(linked_waits), linked_waits_ns / 1e6);
    if (linked_late)
        std::fprintf(stderr, "[xenos] %llu more were interpreted after all, their halves not there in the time the interpreter takes: %.1f ms waited in all\n",
                     static_cast<unsigned long long>(linked_late), linked_late_ns / 1e6);
    if (interp_mode && (interp_draws || interp_refused || interp_left_out))
        std::fprintf(stderr, "[xenos] the shader interpreter drew %llu draws (%llu pipelines built here, %.1f ms; %llu states pre-built from the "
                     "pack, %llu more from the seed, %zu in use; %llu draws left out while their state's was built; %llu shaders it could not run; %u steps; "
                     "%llu shaders encoded in %.2f ms, %.1f us each; %llu further parts submitted for its draws' cost, "
                     "%llu draws too costly for it)\n",
                     static_cast<unsigned long long>(interp_draws), static_cast<unsigned long long>(interp_builds), interp_build_ns / 1e6,
                     static_cast<unsigned long long>(interp_prebuilt), static_cast<unsigned long long>(interp_seeded), interp_pipelines.size(),
                     static_cast<unsigned long long>(interp_left_out),
                     static_cast<unsigned long long>(interp_refused), interp_used, static_cast<unsigned long long>(interp_encodes),
                     interp_encode_ns / 1e6, interp_encodes ? interp_encode_ns / 1e3 / static_cast<double>(interp_encodes) : 0.0,
                     static_cast<unsigned long long>(interp_parts), static_cast<unsigned long long>(interp_costly));
    if (interp_idle)
        std::fprintf(stderr, "[xenos] %llu of its draws ran none of their pixel steps (nothing of them shows)\n",
                     static_cast<unsigned long long>(interp_idle));
    for (auto &[key, p] : interp_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    interp_pipelines.clear();
    interp_programs.clear();
    interp_used = 0;
    if (interp_steps.handle) free_buffer(interp_steps);
    interp_steps = {};
    if (interp_pool) vkDestroyDescriptorPool(device, std::exchange(interp_pool, VK_NULL_HANDLE), nullptr);
    interp_set = VK_NULL_HANDLE;
    if (interp_layout) vkDestroyPipelineLayout(device, std::exchange(interp_layout, VK_NULL_HANDLE), nullptr);
    if (interp_set_layout) vkDestroyDescriptorSetLayout(device, std::exchange(interp_set_layout, VK_NULL_HANDLE), nullptr);
    const auto drop = [&](VkShaderModule &m) { if (m) vkDestroyShaderModule(device, std::exchange(m, VK_NULL_HANDLE), nullptr); };
    std::ranges::for_each(interp_vs, drop), drop(interp_vs_rectangles);
    for (auto &kinds : interp_fs) std::ranges::for_each(kinds, drop);
}

bool xenos_renderer::interp_program(const X::shader &s, u32 &first, u32 &count, u32 &weight, const u32 *loops) {
    auto [found, added] = interp_programs.try_emplace(s.hash);
    interp_entry &e = found->second;
    if (added) {
        std::vector<u32> words;
        std::string why;
        const auto start = std::chrono::steady_clock::now();
        xenos_interpreter::shape shape;
        const bool encoded = xenos_interpreter::encode(s.program, words, shape, why);
        ++interp_encodes;
        interp_encode_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (!encoded) {
            ++interp_refused;
            report_unmodelled("xenos renderer", ("the shader interpreter cannot run a shader: " + why).c_str());
        } else if ((interp_used + words.size() / xenos_interpreter::STEP_WORDS) * xenos_interpreter::STEP_WORDS * 4 > INTERP_STEP_BYTES) {
            ++interp_refused;
            report_unmodelled("xenos renderer", "the shader interpreter's steps buffer is full: further new shaders' draws left out while built");
        } else {
            // Appended: the steps already there may be in use by batches in flight.
            const u32 steps = static_cast<u32>(words.size() / xenos_interpreter::STEP_WORDS);
            // XBOX360_INTERP_STEPS=file (tests'): every program's steps appended there, a head of five words before each.
            static const char *to = test_env("XBOX360_INTERP_STEPS");
            if (to)
                if (FILE *f = std::fopen(to, "ab")) {
                    const u32 head[5] = {steps, static_cast<u32>(s.hash), shape.first + std::max(shape.registers, 1u) + (s.program.pixel ? 0u : 100u),
                                         s.program.pixel ? shape.first : shape.exports | 1u << 20, shape.fits == xenos_interpreter::ANY};
                    std::fwrite(head, 4, 5, f), std::fwrite(words.data(), 4, words.size(), f), std::fclose(f);
                }
            std::memcpy(static_cast<u32 *>(interp_steps.mapped) + static_cast<size_t>(interp_used) * xenos_interpreter::STEP_WORDS, words.data(),
                        words.size() * 4);
            vmaFlushAllocation(vk->allocator, interp_steps.allocation, static_cast<VkDeviceSize>(interp_used) * xenos_interpreter::STEP_WORDS * 4,
                               words.size() * 4);
            e = {interp_used, steps, xenos_interpreter::weight(s.program), true, std::ranges::any_of(s.program.steps, [](const auto &st) {
                     return st.what == X::UCODE::step::kind::loop_start && st.loop != X::UCODE::DO_WHILE;
                 }), shape};
            interp_used += steps;
        }
    }
    first = e.first;
    count = e.count;
    weight = loops && e.counted_loops ? xenos_interpreter::weight(s.program, loops) : e.weight;
    return e.ok;
}

std::array<u32, 2> xenos_renderer::interp_sizes(const X::render_command &c) {
    // XBOX360_INTERP_SIZES=0 (tests'): the size that runs every program alone.
    static const bool sizes = !(test_env("XBOX360_INTERP_SIZES") && test_env("XBOX360_INTERP_SIZES")[0] == '0');
    u32 first, count, weight;
    if (!sizes || !c.vs || !c.ps || !interp_program(*c.vs, first, count, weight) || !interp_program(*c.ps, first, count, weight)) return {};
    return {interp_programs[c.vs->hash].shape.fits, interp_programs[c.ps->hash].shape.fits};
}

bool xenos_renderer::pixels_idle(const recipe &r, const X::render_command &c) {
    u32 written = 0;
    for (u32 i = 0; i < 4; ++i)
        if (r.color[i]) written |= r.mask >> (4 * i) & 0xf;
    return !written && early_possible(r.depth_export, r.mode, c.ps->kills) && !(c.reg(CTX::RB_COLORCONTROL) & 8);
}

u64 xenos_renderer::interp_estimate(const X::render_command &c, bool pixels) {
    u32 first, count, vertex, pixel;
    if (!c.vs || !c.ps || !interp_program(*c.vs, first, count, vertex) || !interp_program(*c.ps, first, count, pixel)) return 0;
    const auto sizes = interp_sizes(c);
    const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), depth_control = c.reg(CTX::RB_DEPTHCONTROL);
    const u64 across = std::min<u64>((br & 0x7fff) > (tl & 0x7fff) ? (br & 0x7fff) - (tl & 0x7fff) : 0, c.reg(CTX::RB_SURFACE_INFO) & 0x3fff);
    const u64 down = ((br >> 16) & 0x7fff) > ((tl >> 16) & 0x7fff) ? ((br >> 16) & 0x7fff) - ((tl >> 16) & 0x7fff) : 0;
    const u32 vertices = c.initiator >> 16;
    const bool fills = (c.initiator & 0x3f) == 8 || vertices <= (!(depth_control & 2) ? INTERP_PASS_VERTICES : !(depth_control & 4) ? INTERP_VOLUME_VERTICES : INTERP_OBJECT_VERTICES);
    return ((pixels ? std::min<u64>(across * down, 2621440) * pixel * INTERP_SHARE[1][sizes[1]] / (fills ? 1 : 64) : 0) +
            u64{vertices} * vertex * INTERP_SHARE[0][sizes[0]]) / 32;
}

VkPipeline xenos_renderer::interp_pipeline(const X::render_command &c, bool &kills, std::string &error, const formats *in_pass,
                                           bool *not_ready, bool rounds) {
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe whole = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    // The shaders and their inputs are the push constants' and the steps': the state alone.
    kills = !(whole.depth_export & 2);
    interp_state = whole;
    if (not_ready) *not_ready = false;
    recipe r = interp_recipe(whole, interp_sizes(c));
    if (not_ready && pack && (r.interpolators || r.param_gen)) {
        // Of the draw's own sizes where the compile threads have it built, asked of them where not: the one that runs every program,
        // built ahead for nearly every state, draws until then.
        const u64 fitting = r.key();
        interp_state_sizes = {r.interpolators, r.param_gen};
        if (const auto found = interp_pipelines.find(fitting); found != interp_pipelines.end()) return found->second;
        bool waiting = false;
        if (const VkPipeline made = pack_take(fitting, true, waiting, true, 0)) return interp_pipelines[fitting] = made;
        if (!waiting) interp_queue(r, true);
        r = interp_recipe(whole);
    }
    interp_state_sizes = {r.interpolators, r.param_gen};
    const u64 key = r.key();
    if (const auto found = interp_pipelines.find(key); found != interp_pipelines.end()) return found->second;
    if (not_ready && pack) {
        // The compile threads': built (pre-built at the pack's opening, or a batch's lookahead), else
        // queued first and the draw left out this time, as before the interpreter.
        // A few ms waited where Metal has compiled the state before (~1 ms); a first compile (~110 ms)
        // not. Built ahead: one missed is waited for a second, once. Waited for till it was built, one took 9.3 s (four
        // 32:32 float targets, the machine running), and Red Dead Redemption took its GPU for hung and stopped.
        const u32 wait_ms = leaving_out ? 0 : !INTERP_BUILT_AHEAD ? 4 : interp_waited.insert(key).second ? 1000 : 0;
        bool waiting = false;
        const auto from = std::chrono::steady_clock::now();
        VkPipeline made = pack_take(key, true, waiting, true, wait_ms);
        if (!made && !waiting && interp_queue(r, true)) made = pack_take(key, true, waiting, true, wait_ms);
        if (wait_ms) ++job_now.states, job_now.state_ns += ns_since(from);
        if (made) return interp_pipelines[key] = made;
        *not_ready = true;
        ++interp_left_out;
        return VK_NULL_HANDLE;
    }
    const auto start = std::chrono::steady_clock::now();
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    const VkPipeline p = make_interp(r, pass, unblended_of(r), interp_cache ? interp_cache : pipeline_cache);
    if (!p) {
        error = "xenos renderer: the shader interpreter's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++interp_builds;
    interp_build_ns += ns;
    ++job_now.states, job_now.state_ns += ns;
    if (interp_lines < 200) {
        ++interp_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr,
                     "[xenos] %s the shader interpreter's pipeline for a new state: %.1f ms (%llu built; prim %x mode %x mask %x depth %x "
                     "msaa %u restart %u wire %u depth export %u; colour %u %u %u %u; blend %08x %08x %08x %08x)\n",
                     stamp, ns / 1e6, static_cast<unsigned long long>(interp_builds), r.prim, r.mode, r.mask, r.depth, r.msaa, r.restart,
                     r.wire, r.depth_export, r.color[0], r.color[1], r.color[2], r.color[3], r.blend[0], r.blend[1], r.blend[2], r.blend[3]);
    }
    return interp_pipelines[key] = p;
}

VkPipeline xenos_renderer::make_pipeline(const recipe &r, VkShaderModule vs, VkShaderModule ps, VkRenderPass pass, u32 unblended,
                                         VkPipelineCache cache, VkPipelineLayout with, bool only_held) const {
    // (Every general variant in the interpreter's layout where one may stand beside its vertex stage: general_mixed.)
    if (!with && general_mixed && (r.depth_export & INPUTS_KEPT)) with = interp_layout;
    const bool of_interpreter = with && with == interp_layout;
    const fixed_state fixed = fixed_state_of(r, unblended);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = fixed.topology;
    assembly.primitiveRestartEnable = fixed.restart;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, r.msaa);
    multisample.alphaToCoverageEnable = (r.mode & 8) != 0;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = fixed.attachment_count;
    blending.pAttachments = fixed.attachments.data();
    // (A general variant's state the draw's, where general_open: every one with INPUTS_KEPT, those compiled ahead for the driver too.)
    const std::vector<VkDynamicState> states = dynamic_states((of_interpreter && interp_dynamic) || (general_open && !with && (r.depth_export & INPUTS_KEPT)),
                                                              fixed.attachment_count != 0, false);
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<u32>(states.size());
    dynamic.pDynamicStates = states.data();
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    // (The interpreter's are optimized like any other. They were not while AMD's Windows compiler took 20 s over the first of them.
    // Unoptimized it gives them more registers, half the pixels in work and scratch memory: four times the GPU time. And positions
    // off by their last bit from those of the draws' own pipelines: with the two mixed in a frame, a depth test for equal failed
    // along the edges.)
    // (No pixel shader where the draw writes no colour and drops no pixel: no_pixel_stage.)
    bool colour = false;
    for (u32 i = 0; i < fixed.attachment_count; ++i) colour |= fixed.attachments[i].colorWriteMask != 0;
    gi.stageCount = no_pixel_stage && !of_interpreter && !colour && (r.depth_export & EARLY_TESTS) ? 1 : 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex_input;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &fixed.raster;
    gi.pMultisampleState = &multisample;
    gi.pColorBlendState = &blending;
    gi.pDepthStencilState = &fixed.depth_stencil;
    gi.pDynamicState = &dynamic;
    gi.layout = with ? with : layout;
    gi.renderPass = pass;
    // (`only_held`: none where the driver would have to compile, VK_PIPELINE_COMPILE_REQUIRED.)
    if (only_held) gi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) != VK_SUCCESS || !p) return VK_NULL_HANDLE;
    // XBOX360_SHADER_ISA=folder (with VK_AMD_shader_info): each pipeline's shaders' statistics and disassembly, by hash.
    static const char *isa = test_env("XBOX360_SHADER_ISA");
    static const auto info = isa ? reinterpret_cast<PFN_vkGetShaderInfoAMD>(vkGetDeviceProcAddr(device, "vkGetShaderInfoAMD")) : nullptr;
    if (info)
        for (const VkShaderStageFlagBits stage : {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT}) {
            VkShaderStatisticsInfoAMD stats{};
            size_t n = sizeof stats, bytes = 0;
            info(device, p, stage, VK_SHADER_INFO_TYPE_STATISTICS_AMD, &n, &stats);
            if (info(device, p, stage, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &bytes, nullptr) != VK_SUCCESS) continue;
            std::string text(bytes, 0);
            info(device, p, stage, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &bytes, text.data());
            char path[512];
            std::snprintf(path, sizeof path, "%s/%s_%016llx.txt", isa, stage == VK_SHADER_STAGE_VERTEX_BIT ? "vs" : "ps",
                          static_cast<unsigned long long>(stage == VK_SHADER_STAGE_VERTEX_BIT ? r.vs : r.ps));
            if (of_interpreter)
                std::snprintf(path, sizeof path, "%s/%s_interp_%u_d%u_p%u.txt", isa, stage == VK_SHADER_STAGE_VERTEX_BIT ? "vs" : "ps",
                              stage == VK_SHADER_STAGE_VERTEX_BIT ? r.interpolators : r.param_gen, r.depth_export, r.prim);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fprintf(f, "; vgprs %u, sgprs %u, scratch %zu bytes\n", stats.resourceUsage.numUsedVgprs, stats.resourceUsage.numUsedSgprs,
                             static_cast<size_t>(stats.resourceUsage.scratchMemUsageInBytes));
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        }
    return p;
}

u64 xenos_renderer::part_key(const recipe &r, part which) {
    u64 h = 0xcbf29ce484222325ull ^ which;
    const auto add = [&](std::initializer_list<u64> values) {
        for (const u64 v : values) h = (h ^ v) * 0x100000001b3ull, h ^= h >> 31;
    };
    if (r.depth_export & OPEN_STATE) add({OPEN_STATE});
    if (which == VERTEX_INPUT) {
        add({r.prim, r.restart});
        return h;
    }
    add({r.mode, r.msaa, r.color[0], r.color[1], r.color[2], r.color[3]});
    if (which == VERTEX_HALF) add({r.vs, r.prim == 8, r.depth_export & GUARDS_KNOWN, r.vs_guards, r.depth, r.prim, r.wire});
    if (which == PIXEL_HALF) {
        add({r.ps, r.interpolators, r.param_gen, r.depth_export, r.ps_guards, r.depth, r.mask});
        for (const u16 f : r.fetches) add({f});
    }
    if (which == OUTPUTS) add({r.blend[0], r.blend[1], r.blend[2], r.blend[3], r.mask, r.depth_export});
    return h;
}

bool xenos_renderer::draws_pixels(const recipe &r, u32 unblended) const {
    if (!no_pixel_stage || !(r.depth_export & EARLY_TESTS)) return true;
    const fixed_state fixed = fixed_state_of(r, unblended);
    for (u32 i = 0; i < fixed.attachment_count; ++i)
        if (fixed.attachments[i].colorWriteMask) return true;
    return false;
}

VkPipeline xenos_renderer::make_interp(const recipe &r, VkRenderPass pass, u32 unblended, VkPipelineCache cache) const {
    // XBOX360_INTERP_JOINED=0: whole ones, as where parts are not linked fast.
    static const char *joined = test_env("XBOX360_INTERP_JOINED");
    if (fast_linking != 1 || !interp_dynamic || !cache || (joined && *joined == '0'))
        return make_pipeline(r, interp_vertex(r), interp_pixel(r), pass, unblended, cache, interp_layout);
    const u32 kind = r.depth_export & ROUNDS_DEPTH ? 2 : r.depth_export & 3 ? 1 : 0;
    const auto code = [&](part which, VkShaderModule module, u32 at) {
        const std::lock_guard one(interp_code[at]);
        return make_part(r, which, module, pass, unblended, cache, interp_layout);
    };
    VkPipeline parts[4] = {make_part(r, VERTEX_INPUT, VK_NULL_HANDLE, pass, unblended, cache, interp_layout),
                           code(VERTEX_HALF, interp_vertex(r), r.prim == 8 ? 3 : r.interpolators),
                           code(PIXEL_HALF, interp_pixel(r), 4 + 3 * r.param_gen + kind),
                           make_part(r, OUTPUTS, VK_NULL_HANDLE, pass, unblended, cache, interp_layout)};
    VkPipeline p{};
    if (parts[0] && parts[1] && parts[2] && parts[3]) {
        VkPipelineLibraryCreateInfoKHR from{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, parts};
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &from};
        gi.layout = interp_layout;
        if (vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    }
    for (const VkPipeline part : parts)
        if (part) vkDestroyPipeline(device, part, nullptr);
    return p ? p : make_pipeline(r, interp_vertex(r), interp_pixel(r), pass, unblended, cache, interp_layout);
}

VkPipeline xenos_renderer::make_part(const recipe &r, part which, VkShaderModule module, VkRenderPass pass, u32 unblended, VkPipelineCache cache,
                                     VkPipelineLayout with) const {
    const fixed_state fixed = fixed_state_of(r, unblended);
    VkGraphicsPipelineLibraryCreateInfoEXT library{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, module, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = fixed.topology;
    assembly.primitiveRestartEnable = fixed.restart;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    const bool open = with || (r.depth_export & OPEN_STATE), samples_set = open && !with && vk->dynamic_samples;
    // (Set while drawing, they are ignored here; the same for all, as RADV compiled a program again for the other coverage.)
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, samples_set ? 0 : r.msaa);
    multisample.alphaToCoverageEnable = !samples_set && (r.mode & 8);
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = fixed.attachment_count;
    blending.pAttachments = fixed.attachments.data();
    // (make_pipeline's.)
    const std::vector<VkDynamicState> states = dynamic_states(open, fixed.attachment_count != 0, samples_set);
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<u32>(states.size());
    dynamic.pDynamicStates = states.data();
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &library};
    gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    // A pixel half stands in until the draw's own whole pipeline is there, and a draw may stand still for it: without the driver's
    // optimizations it is there sooner. 732 of them in Rise of the Tomb Raider's first start on a Steam Deck: 48 s of work for 69, and
    // draws waited 0.9 s for 1.8. (Not a vertex half: its positions would differ in their last bits from the whole one's.)
    // XBOX360_HALVES_QUICK=0: optimized.
    static const char *quick = test_env("XBOX360_HALVES_QUICK");
    if (which == PIXEL_HALF && open && !with && !(quick && *quick == '0')) gi.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    gi.pDynamicState = &dynamic;
    switch (which) {
        case VERTEX_INPUT:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
            gi.pVertexInputState = &vertex_input;
            gi.pInputAssemblyState = &assembly;
            break;
        case VERTEX_HALF:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
            gi.pViewportState = &viewport;
            gi.pRasterizationState = &fixed.raster;
            break;
        case PIXEL_HALF:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
            gi.pDepthStencilState = &fixed.depth_stencil;
            gi.pMultisampleState = &multisample;
            break;
        case OUTPUTS:
            library.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
            gi.pColorBlendState = &blending;
            gi.pMultisampleState = &multisample;
            break;
        case WHOLE:
        case EXPORT: return VK_NULL_HANDLE;
    }
    if (module) gi.stageCount = 1, gi.pStages = &stage;
    if (which != VERTEX_INPUT) gi.layout = with ? with : open ? open_layout() : layout, gi.renderPass = pass;
    VkPipeline p{};
    return vkCreateGraphicsPipelines(device, cache, 1, &gi, nullptr, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

VkPipeline xenos_renderer::linked_pipeline(const recipe &r, u64 key, bool ask) {
    if (const auto found = linked.find(key); found != linked.end()) return found->second.p;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return VK_NULL_HANDLE;
    const u32 unblended = unblended_of(r);
    // (Both asked for, whichever is missing.)
    const VkPipeline vertex = pack_half(r, VERTEX_HALF, pass, unblended, ask), pixel = pack_half(r, PIXEL_HALF, pass, unblended, ask);
    if (!vertex || !pixel) {
        // Without the early tests the draw's pixels are the same: those halves will do where they are built.
        if (!vertex || !(r.depth_export & EARLY_TESTS)) return VK_NULL_HANDLE;
        recipe plain = r;
        plain.depth_export &= ~EARLY_TESTS;
        const VkPipeline p = linked_pipeline(plain, plain.key(), false);
        link_plain_draws += p != VK_NULL_HANDLE;
        return p;
    }
    const VkPipeline p = link_halves(r, pass, unblended, vertex, pixel);
    if (p) linked[key] = {p, batch_builds};
    return p;
}

VkPipeline xenos_renderer::link_halves(const recipe &r, VkRenderPass pass, u32 unblended, VkPipeline vertex, VkPipeline pixel) {
    const auto start = std::chrono::steady_clock::now();
    const auto small = [&](part which) {
        auto [at, fresh] = small_parts.try_emplace(part_key(r, which));
        if (fresh) at->second = make_part(r, which, VK_NULL_HANDLE, pass, unblended, VK_NULL_HANDLE);
        return at->second;
    };
    const VkPipeline parts[4] = {small(VERTEX_INPUT), vertex, pixel, small(OUTPUTS)};
    if (!parts[0] || !parts[3]) return VK_NULL_HANDLE;
    VkPipelineLibraryCreateInfoKHR from{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, parts};
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &from};
    gi.layout = r.depth_export & OPEN_STATE ? open_layout() : layout;
    VkPipeline p{};
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &p) != VK_SUCCESS || !p) return VK_NULL_HANDLE;
    ++links_made;
    link_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    return p;
}

void xenos_renderer::say_links() {
    const auto now = std::chrono::steady_clock::now();
    if (link_said == std::chrono::steady_clock::time_point{}) link_said = now;
    if (now - link_said < std::chrono::minutes(1)) return;
    if (link_draws != link_said_draws) {
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s the last minute's draws on linked pipelines: %llu, %llu of them on open ones, of %llu commands\n", stamp,
                     static_cast<unsigned long long>(link_draws - link_said_draws), static_cast<unsigned long long>(open_draws - open_said_draws),
                     static_cast<unsigned long long>(link_commands - link_said_commands));
    }
    link_said = now, link_said_draws = link_draws, open_said_draws = open_draws, link_said_commands = link_commands;
}

void xenos_renderer::programs_found(std::vector<X::found_program> &&found, bool pass_done, u64 pass_ns, bool disc) {
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard guard(early.lock);
    if (pass_done) ++early.passes, early.busy_ns += pass_ns, early.most_ns = std::max(early.most_ns, pass_ns);
    for (const X::found_program &p : found)
        if (const u64 hash = X::shader_hash(p.pixel, p.words); early.known.emplace(hash, now).second) {
            early.pixel += p.pixel;
            static const bool dumps = test_env("XBOX360_FOUND_DUMP") != nullptr;
            if (dumps) early.found_words.emplace_back(p.pixel, p.words);
            if (p.pixel && early.asked.contains(hash))
                if (const auto m = std::ranges::find(early.misses, hash, &early_programs::missed_program::hash); m != early.misses.end())
                    m->found_after = std::chrono::duration<float>(now - m->at).count();
            if (!p.pixel) {
                if (auto vs = X::parse_shader(false, p.words); vs->parsed && vs->program.memory_export) {
                    early.exports.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                } else if (open_layouts && vs->parsed && vs->layout.hash && early.forms_known.insert(vs->layout.hash).second) {
                    if (vs->layout.coarse) early.coarse[vs->layout.coarse].emplace_back(vs->layout.hash, vs->words);
                    early.forms_new.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                }
                continue;
            }
            // (Three words an instruction, about: only those that may be long are parsed.)
            // With open_states every program's, and with general_first.
            const bool every = open_states || general_first;
            if (!general_mode() || (!every && p.words.size() < 2 * GENERAL_STEPS)) continue;
            const auto ps = X::parse_shader(true, p.words);
            if (!ps->parsed || (!every && !is_long(*ps))) continue;
            early.to_build.push_back({ps, std::min(16u, ((p.program_control >> 8) & 0x3f) + 1),
                                      (p.program_control >> 18) & 1 ? (p.context_misc >> 8) & 0xff : xenos_shader_generator::NO_PARAM_GEN,
                                      outputs_of(*ps), early.passes + 1, disc});
            if (open_states) early.all[early.to_build.back().outputs].push_back(early.to_build.back());
            early.fresh.store(true, std::memory_order_release);
            // (XBOX360_PIPELINE_TIMES=1)
            static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
            if (each) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos found] %s ps %016llx, %zu steps, writes %x\n", stamp, static_cast<unsigned long long>(hash), ps->program.steps.size(), ps->program.colors);
            }
        }
}

void xenos_renderer::program_asked(const X::shader &s) {
    const std::lock_guard guard(early.lock);
    if (!early.asked.insert(s.hash).second) return;
    ++(s.pixel ? early.asked_pixel : early.asked_vertex);
    if (open_layouts && !s.pixel) {
        const bool known = s.layout.hash && early.forms_known.contains(s.layout.hash);
        if (s.layout.hash) ++early.forms_asked, early.forms_asked_known += known;
        if (!known || !s.layout.bound) early.forms_missed.push_back({s.hash, s.layout.hash, s.layout.bound ? nullptr : s.layout.why_not ? s.layout.why_not : "not parsed"});
    }
    const auto k = early.known.find(s.hash);
    if (k == early.known.end()) {
        if (s.pixel) {
            early.missed.store(true, std::memory_order_relaxed);
            early.misses.push_back({s.hash, static_cast<u32>(s.program.steps.size()), std::chrono::steady_clock::now()});
            static const bool explain = test_env("XBOX360_SCAN_MISSES") != nullptr;
            if (explain) early.to_explain.push_back({s.hash, s.words});
        }
        return;
    }
    if (!s.pixel) ++early.known_vertex;
    else early.ahead_s.push_back(std::chrono::duration<float>(std::chrono::steady_clock::now() - k->second).count());
}

// XBOX360_FOUND_DUMP=file (a test's; a game's code: under /tmp only): the programs found in memory, as notes/x360-interp-bench's
// vsmatch.py reads them (pixel or not, the words' count, the hash's halves; the words).
void xenos_renderer::dump_found() {
    const char *to = test_env("XBOX360_FOUND_DUMP");
    FILE *out = to ? std::fopen(to, "wb") : nullptr;
    if (!out) return;
    for (const auto &[pixel, words] : early.found_words) {
        const u64 hash = X::shader_hash(pixel, words);
        const u32 head[4] = {pixel ? 1u : 0u, static_cast<u32>(words.size()), static_cast<u32>(hash), static_cast<u32>(hash >> 32)};
        std::fwrite(head, 4, 4, out);
        std::fwrite(words.data(), 4, words.size(), out);
    }
    std::fclose(out);
}

void xenos_renderer::print_early() {
    const std::lock_guard guard(early.lock);
    if (!early.passes && early.forms_fitted) // (a replay: no pass over memory, the programs its draws bring alone)
        std::fprintf(stderr, "[xenos] %llu bound vertex programs took the module of one known with interpolators taken out\n", static_cast<unsigned long long>(early.forms_fitted));
    if (!early.passes) return;
    auto &a = early.ahead_s;
    std::ranges::sort(a);
    const auto at = [&](double q) { return a.empty() ? 0.f : a[static_cast<size_t>(q * static_cast<double>(a.size() - 1))]; };
    std::fprintf(stderr, "[xenos] programs found in the game's memory: %zu (%llu pixel) in %llu passes of %.0f ms each, %.0f at most; of %llu pixel programs "
                         "new to a draw here %zu were known, %.1f s before it at the median, %.1f at the 10th in a hundred; of %llu vertex programs %llu\n",
                 early.known.size(), static_cast<unsigned long long>(early.pixel), static_cast<unsigned long long>(early.passes),
                 static_cast<double>(early.busy_ns) / 1e6 / static_cast<double>(early.passes), static_cast<double>(early.most_ns) / 1e6,
                 static_cast<unsigned long long>(early.asked_pixel), a.size(), at(.5), at(.1), static_cast<unsigned long long>(early.asked_vertex),
                 static_cast<unsigned long long>(early.known_vertex));
    if (open_layouts)
        std::fprintf(stderr, "[xenos] vertex programs but for their layout: %zu found, %llu halves built ahead; of %llu new to a draw here %llu were known, %llu more as one known "
                             "with interpolators taken out\n", early.forms_known.size(), static_cast<unsigned long long>(early.forms_queued),
                     static_cast<unsigned long long>(early.forms_asked), static_cast<unsigned long long>(early.forms_asked_known), static_cast<unsigned long long>(early.forms_fitted));
    dump_found();
    for (const auto &m : early.forms_missed)
        std::fprintf(stderr, "[xenos] vertex program %016llx not built ahead: %s\n", static_cast<unsigned long long>(m.hash),
                     m.why ? m.why : early.forms_known.contains(m.form) ? "found after its draw" : "not found");
    if (early.looks)
        std::fprintf(stderr, "[xenos] %llu looks between the passes at the places they come at (%llu pages of 64 KB at the end), %.1f ms each, %.1f at most: %llu programs first seen there\n",
                     static_cast<unsigned long long>(early.looks), static_cast<unsigned long long>(early.looks_pages),
                     static_cast<double>(early.looks_ns) / 1e6 / static_cast<double>(early.looks), static_cast<double>(early.looks_most) / 1e6,
                     static_cast<unsigned long long>(early.looks_found));
    if (!early.misses.empty()) {
        std::string names;
        size_t later = 0;
        for (const auto &m : early.misses) {
            char one[64];
            std::snprintf(one, sizeof one, m.found_after < 0 ? " %016llx (%u steps)" : " %016llx (%u, +%.1f s)", static_cast<unsigned long long>(m.hash), m.steps, m.found_after);
            names += one, later += m.found_after >= 0;
        }
        std::fprintf(stderr, "[xenos] the %zu pixel programs a draw had before they were found, %zu of them found afterwards:%s\n", early.misses.size(), later, names.c_str());
    }
    if (early.queued && open_states)
        std::fprintf(stderr, "[xenos] found programs' open halves queued before a draw asked for them: %llu, for the %zu likeliest target sets of their number of outputs "
                             "(%llu for the likeliest, %llu for others of other samples, %llu of other formats alone; %zu not yet queued)\n",
                     static_cast<unsigned long long>(early.queued), SETS_AHEAD, static_cast<unsigned long long>(early.queued_in[0]),
                     static_cast<unsigned long long>(early.queued_in[1]), static_cast<unsigned long long>(early.queued_in[2]), open_wishes.size());
    else if (early.queued)
        std::fprintf(stderr, "[xenos] long programs built before a draw asked for them: %llu asked for, %zu waiting for a state to be drawn in, %llu taken by a draw as they were\n",
                     static_cast<unsigned long long>(early.queued), early.to_build.size(), static_cast<unsigned long long>(early.taken));
}
