namespace {
// An EDRAM tile's size in a target's pixels: 80x16 samples of 32 bits; 2x MSAA's samples are two
// rows of a pixel (80x8 pixels), 4x's two by two (40x8: Xenia's layout, as documentation). A 64-bit
// target's (16:16:16:16, fixed or float) samples take two 32-bit places each: half as wide.
bool wide_target(bool depth, u32 format) { return !depth && (format == 5 || format == 7 || format == 0xf); }
u32 tile_width(u32 msaa, bool wide) { return (msaa == 2 ? 40 : 80) >> (wide ? 1 : 0); }
u32 tile_height(u32 msaa) { return msaa ? 8 : 16; }
} // namespace

VkRenderPass xenos_renderer::colour_pass(VkFormat format, u32 msaa) {
    if (const auto found = colour_passes.find({format, msaa}); found != colour_passes.end()) return found->second;
    VkAttachmentDescription a{};
    a.format = format;
    a.samples = samples_of(msaa);
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;
    // As pass_for's: after and before the attachments' other uses and copies.
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return colour_passes[{format, msaa}] = pass;
}

void xenos_renderer::copies_ahead() {
    if (test_env("XBOX360_COPIES_AHEAD") && test_env("XBOX360_COPIES_AHEAD")[0] == '0') return;
    const auto start = std::chrono::steady_clock::now();
    std::vector<VkFormat> colours;
    for (u32 format = 0; format < 16; ++format)
        if (const VkFormat host = color_format(format); std::ranges::find(colours, host) == colours.end()) colours.push_back(host);
    u32 made = 0;
    for (const u32 msaa : {0u, 1u, 2u})
        for (const bool source_ms : {false, true})
            for (const bool other_kind : {false, true}) {
                made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind) != VK_NULL_HANDLE;
                if (stencil_by_bits) made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind, true) != VK_NULL_HANDLE;
                for (const VkFormat colour : colours) made += copy_pipeline(false, msaa, colour, source_ms, other_kind) != VK_NULL_HANDLE;
            }
    copy_pipelines_late = copy_pipelines_late_ns = 0;
    copies_made_ahead = true;
    job_now.copies = job_now.copies_ns = 0;
    std::fprintf(stderr, "[xenos] the %u pipelines that copy between targets built in %.0f ms, before the machine starts\n", made,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

VkPipeline xenos_renderer::copy_pipeline(bool depth, u32 msaa, VkFormat format, bool source_ms, bool other_kind, bool stencil_bit) {
    const bool by_bits = depth && stencil_by_bits;
    const auto key = std::make_tuple(depth, msaa, depth ? VK_FORMAT_UNDEFINED : format, source_ms, other_kind, stencil_bit, by_bits);
    if (const auto found = copy_pipelines.find(key); found != copy_pipelines.end()) return found->second;
    const auto made_from = std::chrono::steady_clock::now();
    const VkRenderPass pass = depth ? pass_for(formats{}, msaa) : colour_pass(format, msaa);
    if (!pass) return VK_NULL_HANDLE;
    const bool ms = msaa != 0;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, copy_modules[0], "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                 copy_modules[1 + (by_bits ? (other_kind ? 20 : 16) : depth ? (other_kind ? 12 : 4) : other_kind ? 8 : 0) + (ms ? 2 : 0) + (source_ms ? 1 : 0)], "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    // Each sample its own invocation (the shader reads gl_SampleID): the source's same sample.
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, msaa);
    multisample.sampleShadingEnable = ms ? VK_TRUE : VK_FALSE;
    multisample.minSampleShading = 1.0f;
    // Depth and stencil written as they come (the stencil exported), whatever is there.
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (depth) {
        depth_stencil.depthTestEnable = depth_stencil.depthWriteEnable = VK_TRUE;
        depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        depth_stencil.stencilTestEnable = VK_TRUE;
        depth_stencil.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 0};
        // By bits: the depth's draw puts the stencil at 0 (the reference above); a bit's leaves the depth, its write mask set at the draw.
        if (by_bits && stencil_bit) depth_stencil.depthWriteEnable = VK_FALSE, depth_stencil.front.reference = 0xff;
        depth_stencil.back = depth_stencil.front;
    }
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = depth ? 0 : 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = by_bits && stencil_bit ? 3 : 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pDepthStencilState = &depth_stencil;
    gi.pColorBlendState = &blend;
    gi.pDynamicState = &dynamic;
    gi.layout = copy_layout;
    gi.renderPass = pass;
    VkPipeline p{};
    // XBOX360_STENCIL_BY_BITS, a test: 2 takes the export's pipelines as refused, 3 as made but null.
    static const char refuse_export = test_env("XBOX360_STENCIL_BY_BITS") ? test_env("XBOX360_STENCIL_BY_BITS")[0] : '\0';
    const bool refuse = depth && !by_bits && (refuse_export == '2' || refuse_export == '3');
    const VkResult r = refuse ? refuse_export == '2' ? VK_ERROR_UNKNOWN : VK_SUCCESS : vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gi, nullptr, &p);
    // (A success and no pipeline is a refusal too: by all signs what Intel's driver on Windows answers for the export's.)
    if (r != VK_SUCCESS || !p) {
        p = VK_NULL_HANDLE;
        std::fprintf(stderr, "[xenos renderer] a copy's pipeline refused (%d%s): %s, msaa %u, source %s, %s\n", static_cast<int>(r), r == VK_SUCCESS ? ", a null handle" : "",
                     depth ? by_bits ? "depth, its stencil by bits" : "depth, its stencil exported" : "colour", msaa, source_ms ? "multisampled" : "single",
                     other_kind ? "of the other kind" : "of its kind");
        // A device may list the export and refuse a pipeline with it (Intel's on Windows): by bits from here on (draw_copies
        // takes its pipelines anew).
        if (depth && !by_bits) stencil_by_bits = true;
    }
    const u64 took = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - made_from).count());
    ++copy_pipelines_late, copy_pipelines_late_ns += took;
    ++job_now.copies, job_now.copies_ns += took;
    // (One made at a copy after those made ahead, each said: there should be none.)
    if (copies_made_ahead)
        std::fprintf(stderr, "[xenos] a pipeline that copies between targets made at its copy, %.1f ms: %s, msaa %u, host format %u, source %s, %s%s\n", static_cast<double>(took) / 1e6,
                     depth ? "depth" : "colour", msaa, static_cast<unsigned>(format), source_ms ? "multisampled" : "single", other_kind ? "of the other kind" : "of its kind",
                     stencil_bit ? ", a stencil bit" : "");
    return copy_pipelines[key] = p;
}

VkImageView xenos_renderer::stencil_view(const target &t) {
    if (const auto found = stencil_views.find(t.img.handle); found != stencil_views.end()) return found->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t.img.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = t.img.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    VkImageView view{};
    if (vkCreateImageView(device, &vi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    return stencil_views[t.img.handle] = view;
}
