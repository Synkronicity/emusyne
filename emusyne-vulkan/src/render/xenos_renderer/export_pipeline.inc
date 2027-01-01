u64 xenos_renderer::export_key(u64 hash) { return mix(mix(0xcbf29ce484222325ull ^ EXPORT, hash), hash >> 32); }

VkPipeline xenos_renderer::export_pipeline(const X::shader &vs, std::string &error) {
    if (const auto found = export_pipelines.find(vs.hash); found != export_pipelines.end()) return found->second;
    // Nothing stands in for a memory export, so the batch waits for it. Built here, with no cache but the driver's own, two such
    // batches of Rise of the Tomb Raider's first start had stood 0.8 and 0.3 s on a Steam Deck.
    bool not_ready = false;
    VkPipeline pipeline = pack_take(export_key(vs.hash), false, not_ready);
    if (!pipeline) {
        const auto start = std::chrono::steady_clock::now();
        pipeline = make_export(vs, pipeline_cache, error);
        ++job_now.built, job_now.built_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }
    if (!pipeline) return VK_NULL_HANDLE;
    pack_note_export(vs);
    return export_pipelines[vs.hash] = pipeline;
}

VkPipeline xenos_renderer::make_export(const X::shader &vs, VkPipelineCache cache, std::string &error) const {
    const std::vector<u32> code = export_generator->module(vs.program, 0);
    if (code.empty()) {
        error = "xenos renderer: a memory export's vertex shader the GPU's path cannot translate";
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule module{};
    if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) {
        error = "xenos renderer: a memory export's shader module could not be made";
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    ci.layout = export_layout;
    VkPipeline pipeline{};
    const bool ok = vkCreateComputePipelines(device, cache, 1, &ci, nullptr, &pipeline) == VK_SUCCESS && pipeline;
    vkDestroyShaderModule(device, module, nullptr);
    if (!ok) error = "xenos renderer: a memory export's compute pipeline could not be made";
    return ok ? pipeline : VK_NULL_HANDLE;
}
