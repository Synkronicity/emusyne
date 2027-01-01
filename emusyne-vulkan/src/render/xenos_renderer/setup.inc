bool xenos_renderer::setup(vk_context *context) {
    vk = context;
    device = vk->device;
    fences->given_up = [this](VkFence fence) { return fence_lost(fence); };
    {
        // A barrier over all memory to the host stage. MoltenVK applies it to every buffer and image the device holds, under
        // the lock their creation and destruction take (MVKDevice::applyMemoryBarrier), to have Metal synchronise the
        // managed-storage ones; on a GPU sharing the host's memory (every Apple Silicon Mac: its device type integrated)
        // each visit changes nothing (needsHostReadSync), and the walk was a quarter of the submit thread's busy time in
        // Red Dead Redemption's town with ~4,000 resources held. Left out there: the host reads a batch's results only
        // once its fence has signalled. Every other driver gets the barrier. XBOX360_HOST_BARRIERS=1 keeps it.
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        vkGetPhysicalDeviceProperties2(vk->phys, &properties);
        const char *keep = test_env("XBOX360_HOST_BARRIERS");
        host_barriers = (keep && keep[0] == '1') || driver.driverID != VK_DRIVER_ID_MOLTENVK ||
                        properties.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        const char *early = test_env("XBOX360_EARLY_TESTS");
        tests_early = early ? early[0] != '0' : driver.driverID != VK_DRIVER_ID_MOLTENVK;
        // Mesa's RADV alone by itself: another driver may link as fast (NVIDIA's says so), but what a linked pipeline costs its GPU, and
        // that its pictures are the same, has been seen on RADV only. XBOX360_FAST_LINK=1: wherever the driver has it.
        const char *link = test_env("XBOX360_FAST_LINK");
        fast_linking = !vk->fast_link || (link ? link[0] == '0' : driver.driverID != VK_DRIVER_ID_MESA_RADV) ? 0 : link && link[0] == 'o' ? 2 : 1;
        const char *open = test_env("XBOX360_OPEN");
        open_states = fast_linking == 1 && general_mode() == 1 && vk->dynamic_topology ? static_cast<u8>(open && *open ? std::atoi(open) : 1) : 0;
        const char *layouts = test_env("XBOX360_OPEN_LAYOUT");
        open_layouts = open_states && !(layouts && layouts[0] == '0');
        // Where every pipeline is built whole (general_first, below): by itself on AMD's Windows driver alone, where its modules'
        // compile times and its pictures have been seen (Rise of the Tomb Raider). XBOX360_OPEN_LAYOUT=1 or 0.
        open_layouts_whole = layouts ? layouts[0] == '1' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        const char *no_pixel = test_env("XBOX360_NO_PIXEL");
        no_pixel_stage = tests_early && (no_pixel ? no_pixel[0] != '0' : driver.driverID != VK_DRIVER_ID_MOLTENVK);
        // A view's picture of four 8:8:8:8 samples averaged is written as the host's own resolve averages them (xenos_resolve.comp):
        // AMD's Windows driver's, found by its results. Another's is not known: there such a resolve is carried into its surface
        // and resolved by the host. XBOX360_VIEW_AVERAGES=1 or 0.
        const char *averages = test_env("XBOX360_VIEW_AVERAGES");
        view_averages = averages ? averages[0] != '0' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        const char *fill_pass = test_env("XBOX360_FILL_PASS");
        fill_in_pass = fill_pass ? fill_pass[0] != '0' : driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
        // Metal's compiles of a draw's pipeline measured 6 to 130 ms; AMD's on Windows 250 to 780 ms.
        const char *left_out_wait = test_env("XBOX360_LEFT_OUT_WAIT");
        left_out_wait_ms = left_out_wait ? static_cast<u32>(std::strtoul(left_out_wait, nullptr, 0)) : driver.driverID == VK_DRIVER_ID_MOLTENVK ? 250 : 1000;
        // AMD's driver, and a queue family besides ours: 2x depth is unpacked before it is read (target_barrier).
        // XBOX360_UNPACK_DEPTH=0: not.
        const char *unpack = test_env("XBOX360_UNPACK_DEPTH");
        u32 families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(vk->phys, &families, nullptr);
        if (vk->sample_locations_2x && families > 1 && !(unpack && unpack[0] == '0') &&
            (driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || driver.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE))
            unpack_family = vk->queue_family ? 0 : 1;
        // AMD's compiler on Windows takes most of a pipeline's build to inline and fold the helpers: 223 s of its time for Far
        // Cry 3's 793 pipelines, 152 s with these two. RADV's less too: a first start of Rise of the
        // Tomb Raider to its ridge on a Steam Deck, 186 s for 2,900 pipelines and 63 for the halves, 126 and 38 with them. MoltenVK gains nothing, and Metal's pictures change in a few last bits.
        // XBOX360_FETCH_PIECES, XBOX360_HELPER_COPIES=1 or 0: each on any driver.
        const char *in_pieces = test_env("XBOX360_FETCH_PIECES"), *copied = test_env("XBOX360_HELPER_COPIES");
        const bool gains = driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || driver.driverID == VK_DRIVER_ID_MESA_RADV;
        fetch_pieces = in_pieces ? in_pieces[0] != '0' : gains;
        helper_copies = copied ? copied[0] != '0' : gains;
        // A point-sampled read between two texels (fetch_nudge): NVIDIA's and Intel's GPUs take the other one. Seen with both
        // makers' drivers for Windows; Mesa's for the same chips are taken in unseen, as it is the chip that rounds.
        // XBOX360_NUDGE=1 or 0: on any driver.
        const char *nudge = test_env("XBOX360_NUDGE");
        const auto is = [&](std::initializer_list<VkDriverId> ids) { return std::find(ids.begin(), ids.end(), driver.driverID) != ids.end(); };
        nudged_reads = !fetch_pieces && (nudge ? nudge[0] != '0'
                                               : is({VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_NVK, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA}));
    }
    const std::span<const u32> pixel_skeleton = nudged_reads   ? std::span<const u32>(xenos_fs_nudged_spv)
                                                : fetch_pieces ? std::span<const u32>(xenos_fs_pieces_spv) : std::span<const u32>(xenos_fs_spv),
                               depth_skeleton = nudged_reads   ? std::span<const u32>(xenos_fs_depth_nudged_spv)
                                                : fetch_pieces ? std::span<const u32>(xenos_fs_depth_pieces_spv) : std::span<const u32>(xenos_fs_depth_spv),
                               rounded_skeleton = nudged_reads ? std::span<const u32>(xenos_fs_rounded_nudged_spv) : std::span<const u32>(xenos_fs_rounded_spv);
    texture_bindings = std::min({TEXTURE_BINDINGS, vk->props.limits.maxPerStageDescriptorSamplers, vk->props.limits.maxPerStageDescriptorSampledImages});
    // XBOX360_TEXTURE_BINDINGS=n (a test's): as on a device that takes n.
    if (const char *n = test_env("XBOX360_TEXTURE_BINDINGS")) texture_bindings = std::clamp<u32>(static_cast<u32>(std::strtoul(n, nullptr, 0)), 1, texture_bindings);
    vertex_generator.emplace(with_textures(xenos_vs_spv), false, false, helper_copies);
    rectangle_generator.emplace(with_textures(xenos_vs_rectangles_spv), false, false, helper_copies);
    pixel_generator.emplace(with_textures(pixel_skeleton), true, false, helper_copies);
    depth_pixel_generator.emplace(with_textures(depth_skeleton), true, false, helper_copies);
    rounded_pixel_generator.emplace(with_textures(rounded_skeleton), true, false, helper_copies);
    export_generator.emplace(with_textures(xenos_export_spv), false, true, helper_copies);
    if (!export_generator->usable()) {
        std::fprintf(stderr, "xenos renderer: the memory export skeleton is not usable\n");
        return false;
    }
    if (!vertex_generator->usable() || !rectangle_generator->usable() || !pixel_generator->usable() || !depth_pixel_generator->usable() ||
        !depth_pixel_generator->depth_output() || !rounded_pixel_generator->usable() || !rounded_pixel_generator->depth_output()) {
        std::fprintf(stderr, "xenos renderer: the shader skeletons lack what the translator needs\n");
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[2]{};
    // The vertex memory: a pixel shader's vertex fetches read it too.
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    // The constants block: a dynamic offset into a buffer of many draws' blocks (draw_set_of, in draw).
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 2;
    li.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayoutBinding texture_binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings,
                                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    li.bindingCount = 1;
    li.pBindings = &texture_binding;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &texture_set_layout) != VK_SUCCESS) return false;
    const VkDescriptorSetLayout draw_sets[2] = {set_layout, texture_set_layout};
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push_block)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = draw_sets;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pli, nullptr, &layout) != VK_SUCCESS) return false;
    if (interp_mode && !interp_setup()) {
        report_unmodelled("xenos renderer", "the shader interpreter could not be set up: a draw whose pipeline is being built is left out");
        interp_teardown();
        interp_mode = 0;
    }
    general_first = interp_mode && !fast_linking && general_mode() == 1 && !(test_env("XBOX360_GENERAL_FIRST") && test_env("XBOX360_GENERAL_FIRST")[0] == '0');
    general_always = general_first && !(test_env("XBOX360_GENERAL_ALWAYS") && test_env("XBOX360_GENERAL_ALWAYS")[0] == '0');
    inputs_kept = general_first && !(test_env("XBOX360_INPUTS_KEPT") && test_env("XBOX360_INPUTS_KEPT")[0] == '0');
    general_open = inputs_kept && !fast_linking && vk->dynamic_topology && !(test_env("XBOX360_GENERAL_OPEN") && test_env("XBOX360_GENERAL_OPEN")[0] == '0');
    general_mode_kept = vk->depth_clamp ? 8 : 0x18;
    general_keeps = general_first && tests_early && !(test_env("XBOX360_GENERAL_EARLY") && test_env("XBOX360_GENERAL_EARLY")[0] == '0') ? EARLY_TESTS : 0;
    // There a pair's general variant takes its vertex program's open layout as well (general_at): one module for all the layouts
    // the game binds that program with, compiled from the program as it is on the game's disc or in its memory, before its draw
    // (warm_ahead). Without it a module for each layout, compiled at its first draw.
    if (general_first && open_layouts_whole) open_layouts = true;
    open_rectangles = general_first && open_layouts && !open_states && test_env("XBOX360_OPEN_RECTANGLES") && test_env("XBOX360_OPEN_RECTANGLES")[0] == '1';
    open_mixed = open_states == 1 && interp_mode == 1 && interp_layout && interp_vs[xenos_interpreter::ANY] && [] {
        const char *e = test_env("XBOX360_MIXED");
        return !e || *e != '0';
    }();
    general_mixed = general_open && interp_mode == 1 && interp_dynamic && interp_layout && interp_vs[xenos_interpreter::ANY] && interp_vs_rectangles &&
                    !(test_env("XBOX360_GENERAL_MIXED") && test_env("XBOX360_GENERAL_MIXED")[0] == '0');
    // The compute passes over resolve destinations' GPU copies: storage buffers only.
    const auto compute = [&](const u32 *code, size_t code_bytes, u32 buffers, u32 push_bytes, VkDescriptorSetLayout &set_out,
                             VkPipelineLayout &layout_out, VkPipeline &pipeline_out) {
        VkDescriptorSetLayoutBinding b[4]{};
        for (u32 i = 0; i < buffers; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = buffers;
        sli.pBindings = b;
        if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &set_out) != VK_SUCCESS) return false;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &set_out;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        if (vkCreatePipelineLayout(device, &cli, nullptr, &layout_out) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code_bytes;
        mi.pCode = code;
        VkShaderModule module{};
        if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        ci.layout = layout_out;
        const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline_out) == VK_SUCCESS && pipeline_out;
        vkDestroyShaderModule(device, module, nullptr);
        return ok;
    };
    if (!compute(xenos_resolve_spv, sizeof xenos_resolve_spv, 3, sizeof(resolve_push), resolve_set_layout, resolve_layout, resolve_pipeline) ||
        !compute(xenos_untile_spv, sizeof xenos_untile_spv, 2, sizeof(untile_push), untile_set_layout, untile_layout, untile_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the resolve copies' compute pipelines could not be made\n");
        return false;
    }
    {
        // Memory exports' layout (their pipelines made per shader: export_pipeline).
        VkDescriptorSetLayoutBinding b[4]{};
        for (u32 i = 0; i < 4; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 4;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(export_push)};
        const VkDescriptorSetLayoutBinding sampled{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo tli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        tli.bindingCount = 1;
        tli.pBindings = &sampled;
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkDescriptorSetLayout export_sets[2]{};
        cli.setLayoutCount = 2;
        cli.pSetLayouts = export_sets;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &export_set_layout) != VK_SUCCESS ||
            vkCreateDescriptorSetLayout(device, &tli, nullptr, &export_texture_set_layout) != VK_SUCCESS ||
            (export_sets[0] = export_set_layout, export_sets[1] = export_texture_set_layout, false) ||
            vkCreatePipelineLayout(device, &cli, nullptr, &export_layout) != VK_SUCCESS) {
            std::fprintf(stderr, "xenos renderer: the memory exports' pipeline layout could not be made\n");
            return false;
        }
    }
    // Occlusion query blocks written by the GPU where guest RAM can be imported (import_ram, at the
    // first batch that writes one), with XBOX360_ZPD_ON_GPU=1. Else at retirement, by settle_samples.
    if (!compute(xenos_lay_spv, sizeof xenos_lay_spv, 3, sizeof(lay_push), lay_set_layout, lay_layout, lay_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the exported constants' compute pipeline could not be made\n");
        return false;
    }
    if (!compute(xenos_zpd_spv, sizeof xenos_zpd_spv, 4, sizeof(zpd_push), zpd_set_layout, zpd_layout, zpd_pipeline)) {
        std::fprintf(stderr, "xenos renderer: the query blocks' compute pipeline could not be made\n");
        return false;
    }
    counts_on_gpu = vk->external_memory_host && test_env("XBOX360_ZPD_ON_GPU") && test_env("XBOX360_ZPD_ON_GPU")[0] == '1';
    zpd_verify = test_env("XBOX360_ZPD_VERIFY") != nullptr;
    {
        // A multisampled depth target's resolve: its depth and stencil (sampled), the readback buffers.
        VkDescriptorSetLayoutBinding b[4]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 4;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(depth_sample_push)};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &depth_sample_set_layout;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof xenos_depth_sample_spv;
        mi.pCode = xenos_depth_sample_spv;
        VkShaderModule module{};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &depth_sample_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &depth_sample_layout) == VK_SUCCESS &&
                  vkCreateShaderModule(device, &mi, nullptr, &module) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            ci.layout = depth_sample_layout;
            ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &depth_sample_pipeline) == VK_SUCCESS && depth_sample_pipeline;
        }
        if (module) vkDestroyShaderModule(device, module, nullptr);
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the multisampled depth resolve's compute pipeline could not be made\n");
            return false;
        }
    }
    {
        // The same conversions with an image at one end (direct_resolves, direct_decodes): a pipeline for each kind of
        // target under one layout (the target, its stencil, the copy), and one for textures (the copy, the image).
        const auto off = [](const char *name) { return test_env(name) && test_env(name)[0] == '0'; };
        const auto direct = [&](std::initializer_list<VkDescriptorType> types, u32 push_bytes, VkDescriptorSetLayout &set_out, VkPipelineLayout &layout_out,
                                std::initializer_list<std::pair<const u32 *, size_t>> codes, VkPipeline *pipelines_out) {
            VkDescriptorSetLayoutBinding b[4]{};
            u32 n = 0;
            for (const VkDescriptorType type : types) b[n] = {n, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, ++n;
            VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sli.bindingCount = n;
            sli.pBindings = b;
            const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
            VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            cli.setLayoutCount = 1;
            cli.pSetLayouts = &set_out;
            cli.pushConstantRangeCount = 1;
            cli.pPushConstantRanges = &r;
            if (vkCreateDescriptorSetLayout(device, &sli, nullptr, &set_out) != VK_SUCCESS || vkCreatePipelineLayout(device, &cli, nullptr, &layout_out) != VK_SUCCESS)
                return false;
            for (const auto &[code, bytes] : codes) {
                VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mi.codeSize = bytes;
                mi.pCode = code;
                VkShaderModule module{};
                if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
                ci.layout = layout_out;
                const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, pipelines_out) == VK_SUCCESS && *pipelines_out;
                ++pipelines_out;
                vkDestroyShaderModule(device, module, nullptr);
                if (!ok) return false;
            }
            return true;
        };
        constexpr VkDescriptorType SAMPLED = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, BUFFER = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        direct_resolves = !off("XBOX360_DIRECT_RESOLVES") &&
                          direct({SAMPLED, SAMPLED, BUFFER}, sizeof(resolve_push), resolve_direct_set_layout, resolve_direct_layout,
                                 {{xenos_resolve_1_spv, sizeof xenos_resolve_1_spv}, {xenos_resolve_2_spv, sizeof xenos_resolve_2_spv},
                                  {xenos_resolve_3_spv, sizeof xenos_resolve_3_spv}, {xenos_resolve_4_spv, sizeof xenos_resolve_4_spv}},
                                 resolve_direct_pipelines.data());
        const auto stored = [&](VkFormat f) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(vk->phys, f, &fp);
            return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
        };
        resolve_views = !off("XBOX360_RESOLVE_VIEWS");
        averaged_from_picture = test_env("XBOX360_AVERAGED_FROM_PICTURE") && test_env("XBOX360_AVERAGED_FROM_PICTURE")[0] == '1';
        view_pictures = resolve_views && !off("XBOX360_VIEW_PICTURES") && direct_resolves && vk->storage_write_any_format && stored(TARGET_FORMAT) && stored(PACKED10_FORMAT) &&
                        direct({SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), view_picture_set_layout, view_picture_layout,
                               {{xenos_resolve_8_spv, sizeof xenos_resolve_8_spv}, {xenos_resolve_9_spv, sizeof xenos_resolve_9_spv}}, view_picture_pipelines.data());
        direct_decodes = !off("XBOX360_DIRECT_DECODES") && vk->storage_write_any_format &&
                         direct({BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(untile_push), untile_direct_set_layout, untile_direct_layout,
                                {{xenos_untile_1_spv, sizeof xenos_untile_1_spv}}, &untile_direct_pipeline);
        decoded_resolves = direct_resolves && direct_decodes && !off("XBOX360_DECODED_RESOLVES") &&
                           direct({SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_texture_push), resolve_texture_set_layout, resolve_texture_layout,
                                  {{xenos_resolve_10_spv, sizeof xenos_resolve_10_spv}, {xenos_resolve_11_spv, sizeof xenos_resolve_11_spv},
                                   {xenos_resolve_14_spv, sizeof xenos_resolve_14_spv}, {xenos_resolve_15_spv, sizeof xenos_resolve_15_spv}},
                                  resolve_texture_pipelines.data()) &&
                           direct({SAMPLED, SAMPLED, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_texture_push), depth_texture_set_layout,
                                  depth_texture_layout, {{xenos_resolve_12_spv, sizeof xenos_resolve_12_spv}, {xenos_resolve_13_spv, sizeof xenos_resolve_13_spv}},
                                  depth_texture_pipelines.data());
        if (decoded_resolves) {
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = sizeof xenos_words_spv, mi.pCode = xenos_words_spv;
            VkShaderModule module{};
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.layout = resolve_direct_layout;
            if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &words_pipeline) == VK_SUCCESS && words_pipeline;
            vkDestroyShaderModule(device, module, nullptr);
            if (!ok) return false;
        }
        decoded_check = decoded_resolves && test_env("XBOX360_DECODED_RESOLVES") && test_env("XBOX360_DECODED_RESOLVES")[0] == '2';
        // A depth resolve's conversion that writes its picture too (the command processor asks for one whatever the
        // path here: all three are needed).
        if (!direct({SAMPLED, SAMPLED, BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), resolve_picture_set_layout, resolve_picture_layout,
                    {{xenos_resolve_6_spv, sizeof xenos_resolve_6_spv}, {xenos_resolve_7_spv, sizeof xenos_resolve_7_spv}}, resolve_picture_pipelines.data()) ||
            !direct({BUFFER, BUFFER, BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, sizeof(resolve_push), resolve_buffers_picture_set_layout,
                    resolve_buffers_picture_layout, {{xenos_resolve_5_spv, sizeof xenos_resolve_5_spv}}, &resolve_buffers_picture_pipeline)) {
            std::fprintf(stderr, "xenos renderer: a depth resolve's picture pipelines could not be made\n");
            return false;
        }
    }
    {
        // A multisampled colour target's one-sample resolve: the target (sampled), the buffer.
        VkDescriptorSetLayoutBinding b[2]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 2;
        sli.pBindings = b;
        const VkPushConstantRange r{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(colour_sample_push)};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &colour_sample_set_layout;
        cli.pushConstantRangeCount = 1;
        cli.pPushConstantRanges = &r;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof xenos_colour_sample_spv;
        mi.pCode = xenos_colour_sample_spv;
        VkShaderModule module{};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &colour_sample_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &colour_sample_layout) == VK_SUCCESS &&
                  vkCreateShaderModule(device, &mi, nullptr, &module) == VK_SUCCESS;
        if (ok) {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
            ci.layout = colour_sample_layout;
            ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &colour_sample_pipeline) == VK_SUCCESS && colour_sample_pipeline;
        }
        if (module) vkDestroyShaderModule(device, module, nullptr);
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the multisampled colour resolve's compute pipeline could not be made\n");
            return false;
        }
    }
    {
        // EDRAM copies by drawing: the source's image (its depth), its stencil, the regions.
        VkDescriptorSetLayoutBinding b[3]{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        b[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 3;
        sli.pBindings = b;
        const VkPushConstantRange r[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 2 * sizeof(float)}, {VK_SHADER_STAGE_FRAGMENT_BIT, 2 * sizeof(float), sizeof(i32)}};
        VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        cli.setLayoutCount = 1;
        cli.pSetLayouts = &copy_set_layout;
        cli.pushConstantRangeCount = 2;
        cli.pPushConstantRanges = r;
        // XBOX360_STENCIL_BY_BITS=1 (a test's): as on a device whose shaders cannot write the stencil.
        stencil_by_bits = !vk->stencil_export || (test_env("XBOX360_STENCIL_BY_BITS") && test_env("XBOX360_STENCIL_BY_BITS")[0] == '1');
        if (stencil_by_bits) std::fprintf(stderr, "[xenos renderer] copies into depth targets draw their stencil bit by bit (%s)\n", vk->stencil_export ? "XBOX360_STENCIL_BY_BITS" : "no shader stencil export here");
        // The vertex stage, then the fragment stage's variants by kind * 4 + MSAA * 2 + source MSAA; kinds 4 and 5 are 1 and 3 by bits.
        const std::array<std::span<const u32>, 25> code{std::span<const u32>(xenos_edram_copy_vs_spv), std::span<const u32>(xenos_edram_copy_d0m0s0_spv), std::span<const u32>(xenos_edram_copy_d0m0s1_spv), std::span<const u32>(xenos_edram_copy_d0m1s0_spv), std::span<const u32>(xenos_edram_copy_d0m1s1_spv), std::span<const u32>(xenos_edram_copy_d1m0s0_spv), std::span<const u32>(xenos_edram_copy_d1m0s1_spv), std::span<const u32>(xenos_edram_copy_d1m1s0_spv), std::span<const u32>(xenos_edram_copy_d1m1s1_spv), std::span<const u32>(xenos_edram_copy_d2m0s0_spv), std::span<const u32>(xenos_edram_copy_d2m0s1_spv), std::span<const u32>(xenos_edram_copy_d2m1s0_spv), std::span<const u32>(xenos_edram_copy_d2m1s1_spv), std::span<const u32>(xenos_edram_copy_d3m0s0_spv), std::span<const u32>(xenos_edram_copy_d3m0s1_spv), std::span<const u32>(xenos_edram_copy_d3m1s0_spv), std::span<const u32>(xenos_edram_copy_d3m1s1_spv), std::span<const u32>(xenos_edram_copy_d5m0s0_spv), std::span<const u32>(xenos_edram_copy_d5m0s1_spv), std::span<const u32>(xenos_edram_copy_d5m1s0_spv), std::span<const u32>(xenos_edram_copy_d5m1s1_spv), std::span<const u32>(xenos_edram_copy_d7m0s0_spv), std::span<const u32>(xenos_edram_copy_d7m0s1_spv), std::span<const u32>(xenos_edram_copy_d7m1s0_spv), std::span<const u32>(xenos_edram_copy_d7m1s1_spv)};
        bool ok = vkCreateDescriptorSetLayout(device, &sli, nullptr, &copy_set_layout) == VK_SUCCESS &&
                  vkCreatePipelineLayout(device, &cli, nullptr, &copy_layout) == VK_SUCCESS;
        for (size_t i = 0; i < code.size() && ok; ++i) {
            // (Kinds 1 and 3 write the stencil: not made where the device cannot, NVIDIA's say; 4 and 5 in their place.)
            if (const size_t kind = i ? (i - 1) / 4 : 0; !vk->stencil_export && (kind == 1 || kind == 3)) continue;
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = code[i].size_bytes();
            mi.pCode = code[i].data();
            ok = vkCreateShaderModule(device, &mi, nullptr, &copy_modules[i]) == VK_SUCCESS;
        }
        if (!ok) {
            std::fprintf(stderr, "xenos renderer: the EDRAM copies' shaders could not be made\n");
            return false;
        }
    }

    // Depth and stencil: 32-bit float depth where the device has it (Xenos's 24-bit depth fits), else
    // 24-bit.
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
    encoded_readback = !test_env("XBOX360_RESOLVE_ON_CPU");
    if (const char *mb = test_env("XBOX360_DECODE_CACHE_MB")) decode_cache_budget = std::strtoull(mb, nullptr, 10) << 20;
    if (const char *lazy = test_env("XBOX360_LAZY_ENCODE")) lazy_encodes = lazy[0] != '0';
    verify_encode = test_env("XBOX360_VERIFY_ENCODE") != nullptr;
    // (The debugging aids that read the decoded texels want them decoded.)
    block_textures = vk->texture_compression_bc && !(test_env("XBOX360_BC_TEXTURES") && test_env("XBOX360_BC_TEXTURES")[0] == '0') &&
                     !test_env("XBOX360_TEXTURE_DUMP") && !test_env("XBOX360_MIP_CHECK");
    for (u32 n = 1; n < 6 && block_textures; ++n) {
        VkFormatProperties fp_bc{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, BLOCK_FORMATS[n], &fp_bc);
        const VkFormatFeatureFlags all = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        block_textures = (fp_bc.optimalTilingFeatures & all) == all;
    }
    if (vk->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !(test_env("XBOX360_IMAGES_LARGE_HEAP") && test_env("XBOX360_IMAGES_LARGE_HEAP")[0] == '0')) {
        const VkPhysicalDeviceMemoryProperties *m = nullptr;
        vmaGetMemoryProperties(vk->allocator, &m);
        VkDeviceSize local = 0;
        u32 largest = 0;
        for (u32 h = 0; h < m->memoryHeapCount; ++h) {
            if (m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local = std::max(local, m->memoryHeaps[h].size);
            if (m->memoryHeaps[h].size > m->memoryHeaps[largest].size) largest = h;
        }
        if (local < (VkDeviceSize{1} << 30) && m->memoryHeaps[largest].size > local) {
            u32 types = 0;
            for (u32 t = 0; t < m->memoryTypeCount; ++t)
                if (m->memoryTypes[t].heapIndex == largest) types |= 1u << t;
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D, ii.format = VK_FORMAT_R8G8B8A8_UNORM, ii.extent = {64, 64, 1}, ii.mipLevels = ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT, ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO, aci.memoryTypeBits = types;
            VmaPoolCreateInfo pool{};
            pool.blockSize = VkDeviceSize{32} << 20;
            if (vmaFindMemoryTypeIndexForImageInfo(vk->allocator, &ii, &aci, &pool.memoryTypeIndex) != VK_SUCCESS ||
                vmaCreatePool(vk->allocator, &pool, &sampled_memory) != VK_SUCCESS)
                sampled_memory = VK_NULL_HANDLE;
            else
                std::fprintf(stderr, "[xenos renderer] the device's own heap is %llu MB: sampled images in blocks of 32 MB in heap %u (%llu MB), memory type %u\n",
                             static_cast<unsigned long long>(local >> 20), largest, static_cast<unsigned long long>(m->memoryHeaps[largest].size >> 20), pool.memoryTypeIndex);
        }
    }
    pool_log = test_env("XBOX360_POOL_LOG") != nullptr;
    depth_format = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D32_SFLOAT_S8_UINT
                                                                                               : VK_FORMAT_D24_UNORM_S8_UINT;
    for (u32 msaa = 0; msaa < 3; ++msaa)
        if (!pass_for(TARGET_FORMAT, msaa)) return false;

    // (A memory export's set holds four buffers, a draw's two.)
    VkDescriptorPoolSize sizes[4] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * MAX_COMMANDS + 3 * COMPUTE_SETS + COPY_SETS},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_bindings * MAX_COMMANDS + 2 * COPY_SETS + 2 * MAX_COMMANDS},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, COMPUTE_SETS},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, MAX_COMMANDS}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 2 * MAX_COMMANDS + COMPUTE_SETS + COPY_SETS;
    dpi.poolSizeCount = 4;
    dpi.pPoolSizes = sizes;
    {
        // The fixed-point targets' host format (color_format): 32-bit floats where they blend and take
        // 2x and 4x multisampling.
        VkImageFormatProperties ip{};
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        fixed_as_float32 = blendable(VK_FORMAT_R32G32B32A32_SFLOAT) &&
                           vkGetPhysicalDeviceImageFormatProperties(vk->phys, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                                    usage, 0, &ip) == VK_SUCCESS &&
                           (ip.sampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT);
        // 8:8:8:8 gamma targets' (gamma_as_linear): 16-bit normalised where those blend and take 2x and 4x.
        gamma_as_linear = !test_env("XBOX360_GAMMA_AS_BYTES") && blendable(VK_FORMAT_R16G16B16A16_UNORM) &&
                          vkGetPhysicalDeviceImageFormatProperties(vk->phys, VK_FORMAT_R16G16B16A16_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                                   usage, 0, &ip) == VK_SUCCESS &&
                          (ip.sampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT);
        if (!gamma_as_linear)
            report_unmodelled("xenos renderer", "8:8:8:8 gamma targets held as their encoded bytes: blended as encoded, not in linear space");
        if (!fixed_as_float32)
            report_unmodelled("xenos renderer", "16:16 and 16:16:16:16 fixed-point targets as half floats (steps of 1/32 near 32): the device "
                                                "cannot blend or multisample 32-bit float targets");
    }
    {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = vk->queue_family;
        if (vkCreateCommandPool(device, &ci, nullptr, &batch_pool) != VK_SUCCESS) return false;
    }
    for (auto &slot : slots) {
        if (vkCreateDescriptorPool(device, &dpi, nullptr, &slot.pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = batch_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ai, &slot.cb) != VK_SUCCESS) return false;
        ai.commandBufferCount = in_flight::MORE;
        if (vkAllocateCommandBuffers(device, &ai, slot.more.data()) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &slot.fence) != VK_SUCCESS) return false;
    }
    {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fi, nullptr, &idle_fence) != VK_SUCCESS) return false;
        for (VkFence &f : part_fences)
            if (vkCreateFence(device, &fi, nullptr, &f) != VK_SUCCESS) return false;
    }

    // The image every unused texture binding shows, and the buffer a draw with no vertex fetch binds.
    if (!make_image(1, 1, TARGET_FORMAT, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    dummy_texture))
        return false;
    if (!make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dummy_vertices)) return false;
    std::memset(dummy_vertices.mapped, 0, 16);
    VkCommandBuffer cb = vk->begin_oneshot();
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    image_barrier(cb, dummy_texture.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  SAMPLING_STAGES);
    end_oneshot(cb);
    translator_stamp = xenos_shader_generator::build_stamp();
    open_pack();
    submit_start();
    return true;
}
