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
