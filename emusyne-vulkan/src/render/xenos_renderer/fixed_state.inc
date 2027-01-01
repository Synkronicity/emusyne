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
    raster.polygonMode = r.wire ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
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
