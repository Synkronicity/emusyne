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
