// A texture's texel of 32 bits or more, from its words (in the texture's byte order: swapped already) into the words of the host's
// texel, and those as a storage image takes them. xenos_untile.comp decodes textures with it, xenos_resolve.comp the texels a
// resolve writes into its texture's image itself: one code, so either gives the same texel.
struct texel_form {
    // As xenos_untile.comp's push constants of these names say.
    uint kind, texel_log2, signs, image_format;
    float scale;
};

float from_20e4(uint v) {
    const uint e = (v >> 20) & 15u, m = v & 0xfffffu;
    return e != 0u ? ldexp(1.0 + float(m) / 1048576.0, int(e) - 15) : ldexp(float(m), -34);
}

// A component by its sign (the fetch constant's dword 0 bits 2-9): unsigned, signed or biased.
float by_sign(uint v, uint bits, uint k, uint signs) {
    const uint s = (signs >> (2u + 2u * k)) & 3u, max_value = (1u << bits) - 1u;
    // The integer number format (signs bit 0, the fetch constant's dword 3 bit 0): unscaled.
    if ((signs & 1u) != 0u) return s == 1u ? float(int(v << (32u - bits)) >> (32u - bits)) : float(v);
    if (s == 1u) {
        const int as_signed = int(v << (32u - bits)) >> (32u - bits);
        return max(-1.0, float(as_signed) / float(max_value >> 1));
    }
    if (s == 2u) return float(v) / float(max_value) * 2.0 - 1.0;
    return float(v) / float(max_value);
}

// How many words the host's texel has.
uint host_words(const texel_form t) {
    return t.kind <= 2u ? 1u : t.kind == 4u ? 1u << (t.texel_log2 - 2u) : t.kind >= 5u && t.kind <= 7u ? 4u : 2u << (t.texel_log2 - 2u);
}

// Kinds 0-7 of texels of 32 bits or more.
uvec4 texel_of(const uvec4 w, const texel_form t) {
    if (t.kind == 0u) return w;
    if (t.kind == 1u) return uvec4(floatBitsToUint(float(w.x >> 8) / 16777215.0), 0u, 0u, 0u);
    if (t.kind == 2u) return uvec4(floatBitsToUint(from_20e4(w.x >> 8)), 0u, 0u, 0u);
    if (t.kind == 4u) return w;
    uvec4 o = uvec4(0u);
    if (t.kind >= 5u && t.kind <= 7u) {
        // 2:10:10:10 (5), 10:11:11 (6: x 11, y 11, z 10) or 11:11:10 (7: x 10, y 11, z 11; w 1 for both).
        uint shift = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            const uint bits = t.kind == 5u ? (k == 3u ? 2u : 10u) : k == 3u ? 0u : t.kind == 6u ? (k == 2u ? 10u : 11u) : (k == 0u ? 10u : 11u);
            if (bits == 0u) {
                o[k] = floatBitsToUint(1.0);
                continue;
            }
            o[k] = floatBitsToUint(by_sign((w.x >> shift) & ((1u << bits) - 1u), bits, k, t.signs) * t.scale);
            shift += bits;
        }
        return o;
    }
    // 16-bit normalised: two components a word, x the low half of the first.
    const uint words = 1u << (t.texel_log2 - 2u);
    for (uint k = 0u; k < words; ++k)
        for (uint h = 0u; h < 2u; ++h) o[2u * k + h] = floatBitsToUint(by_sign((w[k] >> (16u * h)) & 0xffffu, 16u, 2u * k + h, t.signs) * t.scale);
    return o;
}

// The host texel's words as its format has them: 0 8:8:8:8 unsigned normalised, 1 one 32-bit float, 2 two, 3 four, 4 two halves,
// 5 four, 6 four 16-bit unsigned normalised, 7 10:10:10:2 unsigned normalised, 8 four 16-bit
// signed normalised, 9 8:8:8:8 signed normalised.
vec4 image_texel(const uvec4 w, uint image_format) {
    if (image_format == 0u) return unpackUnorm4x8(w.x);
    if (image_format == 1u) return vec4(uintBitsToFloat(w.x), 0.0, 0.0, 1.0);
    if (image_format == 2u) return vec4(uintBitsToFloat(w.xy), 0.0, 1.0);
    if (image_format == 3u) return uintBitsToFloat(w);
    if (image_format == 4u) return vec4(unpackHalf2x16(w.x), 0.0, 1.0);
    if (image_format == 5u) return vec4(unpackHalf2x16(w.x), unpackHalf2x16(w.y));
    if (image_format == 9u) return unpackSnorm4x8(w.x);
    if (image_format == 8u) return vec4(unpackSnorm2x16(w.x), unpackSnorm2x16(w.y));
    if (image_format == 7u) return vec4(vec3(uvec3(w.x, w.x >> 10, w.x >> 20) & 0x3ffu) / 1023.0, float(w.x >> 30) / 3.0);
    return vec4(unpackUnorm2x16(w.x), unpackUnorm2x16(w.y));
}
