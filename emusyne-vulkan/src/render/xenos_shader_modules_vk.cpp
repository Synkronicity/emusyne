// A shader's module for the draw that uses it; a memory export's compute pipeline.
#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/test_env.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_renderer_internal.h"

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

std::array<u16, 32> xenos_renderer::slot_codes(const X::shader &s, const fetch_codes &fetches, u32 depth_export) {
    std::array<u16, 32> slots{};
    if (s.pixel && !(depth_export & ((NAMED & ~general_keeps) | SLOTS_ANY)) && !fetches[0]) { // a general variant's
        slots.fill(xenos_shader_generator::FETCH_COMMON);
        return slots;
    }
    u32 n = 0;
    for (u32 m = s.pixel ? s.fetch_slots : 0; m && n < fetches.size(); m &= m - 1, ++n) slots[static_cast<u32>(std::countr_zero(m))] = fetches[n];
    return slots;
}

std::span<const u32> xenos_renderer::with_textures(std::span<const u32> code) {
    // The array's length as a plain constant. AMD's Windows driver (31.0.21925.1001, a Vega 6) takes 25 to 35 ms more for every
    // pipeline of a module that holds an OpSpecConstant, also one whose shaders it has compiled before: 40 ms for 4, and
    // Rise of the Tomb Raider's first start 28 s of pauses for 20. The array of 32 itself costs it nothing. No shader of
    // this renderer's should keep a specialization constant.
    std::vector<u32> &fit = fitted.emplace_back(code.begin(), code.begin() + 5);
    fit.reserve(code.size());
    u32 length = 0;
    for (size_t at = 5; at < code.size() && code[at] >> 16; at += code[at] >> 16) {
        const u32 *w = &code[at];
        if (w[0] == (4u << 16 | 71) && w[2] == 1 && w[3] == 0) { // OpDecorate SpecId 0: XENOS_TEXTURES
            length = w[1];
            continue;
        }
        fit.insert(fit.end(), w, w + (w[0] >> 16));
        if (length && w[0] == (4u << 16 | 50) && w[2] == length) { // OpSpecConstant: an OpConstant
            fit[fit.size() - 4] = 4u << 16 | 43;
            fit.back() = texture_bindings;
        }
    }
    return fit;
}

void xenos_renderer::early_tests(std::vector<u32> &code) {
    // OpExecutionMode <the fragment entry point> EarlyFragmentTests, after the entry point's own modes.
    u32 entry = 0;
    size_t at = 0;
    for (size_t i = 5; i < code.size() && (code[i] >> 16);) {
        const u32 op = code[i] & 0xffff, words = code[i] >> 16;
        if (op == 15 && words >= 3 && code[i + 1] == 4) entry = code[i + 2], at = i + words; // OpEntryPoint Fragment
        else if (op == 16 && entry && words >= 3 && code[i + 1] == entry) at = i + words;  // OpExecutionMode
        else if (op != 15 && op != 16 && entry) break;
        i += words;
    }
    if (entry) code.insert(code.begin() + static_cast<std::ptrdiff_t>(at), {(3u << 16) | 16u, entry, 9u});
}

VkShaderModule xenos_renderer::shader_module(const X::shader &s, u32 interpolators, u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards,
                                             std::string &error) {
    const u64 key = module_key(s.hash, interpolators, param_gen, depth_export, fetches, guards);
    if (const auto found = modules.find(key); found != modules.end()) return found->second;
    const auto &generator = !s.pixel ? (depth_export & VERTEX_RECTANGLES ? *rectangle_generator : *vertex_generator) : depth_export & ROUNDS_DEPTH ? *rounded_pixel_generator : s.program.exports_depth && (depth_export & 1) ? *depth_pixel_generator : *pixel_generator;
    std::vector<u32> code = generator.module(s.program, interpolators, param_gen, !(depth_export & 2), s.hash, slot_codes(s, fetches, depth_export).data(), constant_sizes(depth_export),
                                             depth_export & GUARDS_KNOWN ? &guards : nullptr, nullptr, s.pixel && (depth_export & INPUTS_KEPT));
    if (s.pixel && (depth_export & EARLY_TESTS) && !code.empty()) early_tests(code);
    // XBOX360_SPIRV_DUMP=folder[,hash] (a debugging aid): each translated shader (or the one of that hash) written as
    // folder/<hash>.spv, to read with spirv-dis or spirv-cross.
    if (static const char *dump = test_env("XBOX360_SPIRV_DUMP"); dump && !code.empty()) {
        const char *comma = std::strchr(dump, ',');
        const std::string folder(dump, comma ? static_cast<size_t>(comma - dump) : std::strlen(dump));
        if (!comma || std::strtoull(comma + 1, nullptr, 16) == s.hash) {
            char path[512];
            std::snprintf(path, sizeof path, "%s/%016llx.spv", folder.c_str(), static_cast<unsigned long long>(s.hash));
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(code.data(), 4, code.size(), f);
                std::fclose(f);
            }
        }
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule m{};
    if (vkCreateShaderModule(device, &mi, nullptr, &m) != VK_SUCCESS) {
        error = "xenos renderer: a translated shader's module could not be made";
        return VK_NULL_HANDLE;
    }
    return modules[key] = m;
}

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
#endif
