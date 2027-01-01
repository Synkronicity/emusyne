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
