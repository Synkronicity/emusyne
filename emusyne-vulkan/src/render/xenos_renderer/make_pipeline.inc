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
