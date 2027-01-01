// XBOX360_RESOLVE_DUMP=folder: a traced resolve's rectangle as a PPM there, in resolve order: an
// 8:8:8:8 target's red, green and blue (its alpha beside it, a PGM); a 32-bit float target's value
// as grey (0 to 1).
void xenos_renderer::dump_resolve(const readback &c, const u32 *pixels) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    const bool is_float = c.is_float;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u%s.ppm", folder, dumped_resolves++, c.address,
                  c.rect_w, c.rect_h, c.rect_x, c.rect_y, is_float ? "_f32" : "");
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> row(size_t{c.rect_w} * 3);
    for (u32 y = 0; y < c.rect_h; ++y) {
        for (u32 x = 0; x < c.rect_w; ++x) {
            const u32 v = pixels[y * c.rect_w + x];
            if (is_float) {
                const u8 g = static_cast<u8>(std::clamp(std::bit_cast<float>(v), 0.0f, 1.0f) * 255.0f + 0.5f);
                row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = g;
            } else {
                row[3 * x] = v & 0xff;
                row[3 * x + 1] = (v >> 8) & 0xff;
                row[3 * x + 2] = (v >> 16) & 0xff;
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    if (is_float) return;
    // An 8:8:8:8 target's alpha beside it, as grey.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = static_cast<u8>(pixels[i] >> 24);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

// XBOX360_RESOLVE_DUMP: a 64-bit target's traced resolve as a PPM of its red, green and blue (each
// half times the resolve's 2^bias, 0 to 1), its alpha beside it as a PGM.
void xenos_renderer::dump_wide_resolve(const readback &c, const u16 *halves, float scale) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16.ppm", folder, dumped_resolves++, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    const auto unit = [&](u16 h) {
        const float v = half_to_float(h) * scale;
        return static_cast<u8>(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> rgb(size_t{c.rect_w} * c.rect_h * 3), alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) {
        for (int k = 0; k < 3; ++k) rgb[3 * i + k] = unit(halves[4 * i + k]);
        alpha[i] = unit(halves[4 * i + 3]);
    }
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    // The halves themselves (four a pixel, the host's order), for a look at NaNs and infinities.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u.f16", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h, c.rect_x,
                  c.rect_y);
    if ((f = std::fopen(path, "wb"))) {
        std::fwrite(halves, 2, alpha.size() * 4, f);
        std::fclose(f);
    }
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w,
                  c.rect_h, c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}
