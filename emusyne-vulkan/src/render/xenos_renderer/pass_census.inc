void xenos_renderer::census_pass(u32 kind, VkExtent2D extent, const target *const *attachments, u32 count) {
    static const bool on = test_env("XBOX360_PASS_CENSUS") != nullptr;
    if (!on) return;
    static std::array<u64, 3> passes{}, bytes{};
    static std::map<std::pair<u32, u32>, u64> sizes; // draws' framebuffers by extent
    static u64 last_batch = 0;
    u64 b = 0;
    for (u32 i = 0; i < count; ++i) {
        const target *t = attachments[i];
        if (!t) continue;
        const u64 bpp = t->depth ? (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 5 : 4)
                        : t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : t->img.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        b += u64{extent.width} * extent.height * bpp * static_cast<u64>(t->samples);
    }
    ++passes[kind];
    bytes[kind] += b;
    if (kind == 2) ++sizes[{extent.width, extent.height}];
    if (batch_number >= last_batch + 600) {
        last_batch = batch_number;
        std::fprintf(stderr, "[xenos passes] the last 600 batches: EDRAM copies %llu (%.0f MB), clears %llu (%.0f MB), draws %llu (%.0f MB); draws' extents:",
                     static_cast<unsigned long long>(passes[0]), bytes[0] / 1e6, static_cast<unsigned long long>(passes[1]), bytes[1] / 1e6,
                     static_cast<unsigned long long>(passes[2]), bytes[2] / 1e6);
        for (const auto &[e, n] : sizes) std::fprintf(stderr, " %ux%u:%llu", e.first, e.second, static_cast<unsigned long long>(n));
        std::fprintf(stderr, "\n");
        passes.fill(0);
        bytes.fill(0);
        sizes.clear();
    }
}
