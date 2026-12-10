// The vertex fetch and its helpers, shared by the vertex skeleton (xenos.vert) and the memory export
// skeleton (xenos_export.comp): the including file declares xenos_vertex_memory (set 0, binding 0)
// and includes xenos_ops.glsl first.

uint xenos_swap(const uint v, const uint mode) {
    if (mode == 1u) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    if (mode == 2u) return (v << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | (v >> 24);
    if (mode == 3u) return (v << 16) | (v >> 16);
    return v;
}

uint xenos_vertex_word(const uint at, const uint endian) {
    return at < uint(xenos_vertex_memory.words.length()) ? xenos_swap(xenos_vertex_memory.words[at], endian) : 0u;
}

// Packed integer components, each `bits` wide (under 32), x from the word's low bits up as the
// format names them from the high end (2:10:10:10 is w:z:y:x): unsigned, or signed (flags bit 1,
// sign-extended); normalised over 2^b - 1 (signed: 2^(b-1) - 1, clamped at -1) unless flags bit 2
// (integer).
vec4 xenos_packed(const uvec4 u, const uvec4 bits, const uint flags) {
    if ((flags & 2u) != 0u) {
        const ivec4 s = ivec4(u << (uvec4(32u) - bits)) >> ivec4(uvec4(32u) - bits);
        return (flags & 4u) != 0u ? vec4(s) : max(vec4(s) / vec4((uvec4(1u) << (bits - uvec4(1u))) - uvec4(1u)), vec4(-1.0));
    }
    return (flags & 4u) != 0u ? vec4(u) : vec4(u) / vec4((uvec4(1u) << bits) - uvec4(1u));
}

// A whole 32-bit component: unsigned or signed, normalised unless integer.
float xenos_int32(const uint w, const uint flags) {
    if ((flags & 2u) != 0u) {
        const float s = float(int(w));
        return (flags & 4u) != 0u ? s : max(s / 2147483647.0, -1.0);
    }
    return (flags & 4u) != 0u ? float(w) : float(w) / 4294967295.0;
}

// A vertex fetch: slot's buffer, the vertex `index` (bit 0 of flags: rounded, else floored), its
// words at offset + index * stride. Flags bit 1: signed, bit 2: integer (not normalised). Formats:
// Xenia's VertexFormat numbering (documentation only); missing components read (0, 0, 0, 1).
vec4 xenos_vertex_fetch(const float index, const uint slot, const uint offset, const uint stride, const uint format,
                        const uint flags) {
    const float i = (flags & 1u) != 0u ? floor(index + 0.5) : floor(index);
    const uint endian = xenos_constants.fetch[2u * slot + 1u] & 3u;
    const uint at = xenos_constants.vertex_base[slot] + uint(int(i)) * stride + offset;
    const uint w0 = xenos_vertex_word(at, endian);
    if (format == 36u) return vec4(uintBitsToFloat(w0), 0.0, 0.0, 1.0);
    if (format == 37u) return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_vertex_word(at + 1u, endian)), 0.0, 1.0);
    if (format == 57u)
        return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_vertex_word(at + 1u, endian)),
                    uintBitsToFloat(xenos_vertex_word(at + 2u, endian)), 1.0);
    if (format == 38u)
        return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_vertex_word(at + 1u, endian)),
                    uintBitsToFloat(xenos_vertex_word(at + 2u, endian)), uintBitsToFloat(xenos_vertex_word(at + 3u, endian)));
    // 2:10:10:10 (7), 10:11:11 (16, z the high 10 bits), 11:11:10 (17, x the low 10 bits).
    if (format == 7u)
        return xenos_packed(uvec4(w0 & 0x3ffu, (w0 >> 10) & 0x3ffu, (w0 >> 20) & 0x3ffu, w0 >> 30), uvec4(10u, 10u, 10u, 2u), flags);
    if (format == 16u)
        return vec4(xenos_packed(uvec4(w0 & 0x7ffu, (w0 >> 11) & 0x7ffu, w0 >> 22, 0u), uvec4(11u, 11u, 10u, 1u), flags).xyz, 1.0);
    if (format == 17u)
        return vec4(xenos_packed(uvec4(w0 & 0x3ffu, (w0 >> 10) & 0x7ffu, w0 >> 21, 0u), uvec4(10u, 11u, 11u, 1u), flags).xyz, 1.0);
    // 16:16 (25) and 16:16:16:16 (26), x the low half of the first word.
    if (format == 25u)
        return vec4(xenos_packed(uvec4(w0 & 0xffffu, w0 >> 16, 0u, 0u), uvec4(16u), flags).xy, 0.0, 1.0);
    if (format == 26u) {
        const uint w1 = xenos_vertex_word(at + 1u, endian);
        return xenos_packed(uvec4(w0 & 0xffffu, w0 >> 16, w1 & 0xffffu, w1 >> 16), uvec4(16u), flags);
    }
    // Half floats: 16:16 (31), 16:16:16:16 (32).
    if (format == 31u) return vec4(unpackHalf2x16(w0), 0.0, 1.0);
    if (format == 32u) return vec4(unpackHalf2x16(w0), unpackHalf2x16(xenos_vertex_word(at + 1u, endian)));
    // Whole 32-bit integers: 32 (33), 32:32 (34), 32:32:32:32 (35).
    if (format == 33u) return vec4(xenos_int32(w0, flags), 0.0, 0.0, 1.0);
    if (format == 34u) return vec4(xenos_int32(w0, flags), xenos_int32(xenos_vertex_word(at + 1u, endian), flags), 0.0, 1.0);
    if (format == 35u)
        return vec4(xenos_int32(w0, flags), xenos_int32(xenos_vertex_word(at + 1u, endian), flags),
                    xenos_int32(xenos_vertex_word(at + 2u, endian), flags), xenos_int32(xenos_vertex_word(at + 3u, endian), flags));
    // 8:8:8:8, x in the low byte.
    const uvec4 u = uvec4(w0 & 0xffu, (w0 >> 8) & 0xffu, (w0 >> 16) & 0xffu, w0 >> 24);
    if ((flags & 2u) != 0u) {
        const vec4 s = vec4(ivec4(u << 24) >> 24);
        return (flags & 4u) != 0u ? s : max(s / 127.0, vec4(-1.0));
    }
    return (flags & 4u) != 0u ? vec4(u) : vec4(u) / 255.0;
}
