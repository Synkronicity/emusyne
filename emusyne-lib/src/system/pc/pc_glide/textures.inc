static u8 expand_bits(u32 value, u32 bits) {
    const u32 maximum = (1u << bits) - 1;
    return static_cast<u8>((value * 255 + maximum / 2) / maximum);
}

static f32 screen_coordinate(f32 value) {
    // Glide clients commonly add 3 << 18 before submitting window
    // coordinates. Real Glide consumes the low coordinate portion while the
    // large float exponent supplies stable subpixel snapping.
    constexpr f32 snap_bias = static_cast<f32>(3 << 18);
    constexpr f32 plausible_window = 65536.0f;
    return value > snap_bias - plausible_window &&
           value < snap_bias + plausible_window
        ? value - snap_bias : value;
}

static void decode_texture_pixels(
    u32 width, u32 height, u32 format, const std::vector<u8> &raw,
    std::vector<u32> &rgba, const std::array<u32, 256> &palette) {
    const size_t count = static_cast<size_t>(width) * height;
    const size_t bytes_per_pixel = format < 8 ? 1 : 2;
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.decode_pixel_calls++;
    glide_tex_profile.decode_pixels += count;
#endif
    if (raw.size() < count * bytes_per_pixel) {
        rgba.clear();
        return;
    }
    rgba.resize(count);
    const auto pack = [](u8 r, u8 g, u8 b, u8 a) {
        return static_cast<u32>(r) | (static_cast<u32>(g) << 8) |
               (static_cast<u32>(b) << 16) | (static_cast<u32>(a) << 24);
    };
    u32 *const out = rgba.data();
    const u8 *const in = raw.data();
    if (format < 8) {
        std::array<u32, 256> table{};
        for (u32 pixel = 0; pixel < 256; pixel++) {
            u8 r = 255, g = 255, b = 255, a = 255;
            switch (format) {
                case 0: // RGB 3:3:2
                    r = expand_bits(pixel >> 5, 3);
                    g = expand_bits((pixel >> 2) & 7, 3);
                    b = expand_bits(pixel & 3, 2);
                    break;
                case 2: a = static_cast<u8>(pixel); break;
                case 3: r = g = b = static_cast<u8>(pixel); break;
                case 4:
                    a = expand_bits(pixel >> 4, 4);
                    r = g = b = expand_bits(pixel & 15, 4);
                    break;
                case 5: {
                    const u32 color = palette[pixel];
                    r = static_cast<u8>(color >> 16);
                    g = static_cast<u8>(color >> 8);
                    b = static_cast<u8>(color);
                    break;
                }
                default: r = 255; g = 0; b = 255; break;
            }
            table[pixel] = pack(r, g, b, a);
        }
        for (size_t i = 0; i < count; i++) out[i] = table[in[i]];
        return;
    }
    struct expansion { u8 e2[4], e3[8], e4[16], e5[32], e6[64]; };
    static const expansion x = [] {
        expansion t{};
        for (u32 v = 0; v < 4; v++) t.e2[v] = expand_bits(v, 2);
        for (u32 v = 0; v < 8; v++) t.e3[v] = expand_bits(v, 3);
        for (u32 v = 0; v < 16; v++) t.e4[v] = expand_bits(v, 4);
        for (u32 v = 0; v < 32; v++) t.e5[v] = expand_bits(v, 5);
        for (u32 v = 0; v < 64; v++) t.e6[v] = expand_bits(v, 6);
        return t;
    }();
    const auto word = [in](size_t i) {
        return static_cast<u16>(in[i * 2] | (in[i * 2 + 1] << 8));
    };
    switch (format) {
        case 8: // ARGB 8332
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                const u8 color = static_cast<u8>(pixel);
                out[i] = pack(x.e3[color >> 5], x.e3[(color >> 2) & 7], x.e2[color & 3],
                              static_cast<u8>(pixel >> 8));
            }
            break;
        case 10: // RGB 565
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                out[i] = pack(x.e5[pixel >> 11], x.e6[(pixel >> 5) & 63], x.e5[pixel & 31], 255);
            }
            break;
        case 11: // ARGB 1555
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                out[i] = pack(x.e5[(pixel >> 10) & 31], x.e5[(pixel >> 5) & 31], x.e5[pixel & 31],
                              (pixel & 0x8000) ? 255 : 0);
            }
            break;
        case 12: // ARGB 4444
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                out[i] = pack(x.e4[(pixel >> 8) & 15], x.e4[(pixel >> 4) & 15], x.e4[pixel & 15],
                              x.e4[pixel >> 12]);
            }
            break;
        case 13: // AI 88
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                const u8 intensity = static_cast<u8>(pixel);
                out[i] = pack(intensity, intensity, intensity, static_cast<u8>(pixel >> 8));
            }
            break;
        case 14: // AP 88
            for (size_t i = 0; i < count; i++) {
                const u16 pixel = word(i);
                const u32 color = palette[static_cast<u8>(pixel)];
                out[i] = pack(static_cast<u8>(color >> 16), static_cast<u8>(color >> 8),
                              static_cast<u8>(color), static_cast<u8>(pixel >> 8));
            }
            break;
        default:
            for (size_t i = 0; i < count; i++) out[i] = pack(255, 0, 255, 255);
            break;
    }
}

static u64 fold_texels(u64 hash, const std::vector<u32> &texels) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.hash_pixels += texels.size();
#endif
    constexpr u64 prime = 1099511628211ull;
    std::array<u64, 4> lane{hash, hash ^ 1, hash ^ 2, hash ^ 3};
    const size_t count = texels.size();
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        for (u32 k = 0; k < 4; k++) {
            u64 pair;
            std::memcpy(&pair, &texels[i + 2 * k], sizeof pair);
            lane[k] = std::rotl((lane[k] ^ pair) * prime, 29);
        }
    }
    for (u64 value : lane) hash = (hash ^ value) * prime;
    for (; i < count; i++) hash = (hash ^ texels[i]) * prime;
    return hash;
}

static void decode_texture(glide_texture &texture, const std::array<u32, 256> &palette,
                           i32 only_level = -1) {
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.decode_texture_calls++;
#endif
    if (only_level <= 0)
        decode_texture_pixels(texture.width, texture.height, texture.format,
                              texture.raw, texture.rgba, palette);
    for (u32 index = 1; index < texture.levels.size(); index++) {
        if (only_level >= 0 && static_cast<u32>(only_level) != index) continue;
        auto &level = texture.levels[index];
        if (!level.raw.empty())
            decode_texture_pixels(level.width, level.height, texture.format,
                                  level.raw, level.rgba, palette);
    }

    u64 hash = 1469598103934665603ull;
    const auto fold = [&](u64 value) {
        hash = (hash ^ value) * 1099511628211ull;
    };
    fold(texture.width);
    fold(texture.height);
    fold(texture.format);
    bool has_levels = false;
    if (texture.levels[0].width && !texture.rgba.empty()) {
        const auto &top = texture.levels[0];
        has_levels = true;
        fold(top.lod);
        fold(top.width);
        fold(top.height);
        hash = fold_texels(hash, texture.rgba);
        for (u32 index = 1; index < texture.levels.size(); index++) {
            const auto &level = texture.levels[index];
            if (level.rgba.empty()) break;
            fold(level.lod);
            fold(level.width);
            fold(level.height);
            hash = fold_texels(hash, level.rgba);
        }
    }
    if (!has_levels) hash = fold_texels(hash, texture.rgba);
    texture.content_hash = hash;

}

static std::shared_ptr<const glide_texture> refresh_texture_palette(
    glide_frontend &glide, std::shared_ptr<const glide_texture> texture) {
    if (!texture || (texture->format != 5 && texture->format != 14) ||
        texture->decoded_palette_revision == glide.palette_revision)
        return texture;
#ifdef PC_GLIDE_TEXTURE_PROFILE
    glide_tex_profile.palette_refreshes++;
    note_texture_clone(*texture);
#endif
    auto updated = std::make_shared<glide_texture>(*texture);
    decode_texture(*updated, glide.palette);
    updated->decoded_palette_revision = glide.palette_revision;
    if (updated->id && updated->id <= glide.textures.size() &&
        glide.textures[updated->id - 1]->id == updated->id)
        glide.textures[updated->id - 1] = updated;
    else
        for (auto &resident : glide.textures)
            if (resident == texture) {
                resident = updated;
                break;
            }
    if (glide.texture == texture)
        glide.texture = updated;
    return updated;
}

static void texture_dimensions(u32 lod, u32 aspect, u32 &width, u32 &height) {
    const u32 size = lod <= 8 ? 256u >> lod : 1;
    width = height = std::max(1u, size);
    if (aspect < 3)
        height = std::max(1u, height >> (3 - aspect));
    else if (aspect > 3)
        width = std::max(1u, width >> (aspect - 3));
}

static u32 texture_level_bytes(u32 lod, u32 aspect, u32 format) {
    u32 width = 1, height = 1;
    texture_dimensions(lod, aspect, width, height);
    return width * height * (format < 8 ? 1u : 2u);
}

