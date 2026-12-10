#version 450
// Xenos's vertex shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which writes the exports (x_pos, x_i0-x_i15). main() then does the
// window transform PA_CL_VTE_CNTL asks for, into Vulkan's clip space over the render target.
#define XENOS_VERTEX 1

layout(std430, set = 0, binding = 0) readonly buffer xenos_vertex_block { uint words[]; } xenos_vertex_memory;

#include "xenos_ops.glsl"

layout(push_constant) uniform xenos_draw_block {
    vec4 target;   // the render target's width and height; the window offset
    vec4 scale;    // PA_CL_VPORT_XSCALE, _YSCALE, _ZSCALE
    vec4 offset;   // PA_CL_VPORT_XOFFSET, _YOFFSET, _ZOFFSET
    uvec4 control; // PA_CL_VTE_CNTL; bit 0 pixel centres at whole coordinates, bit 1 the window
                   // offset; a rectangle list; the first index
} xenos_draw;

layout(location = 0) out vec4 o_interpolators[16];

vec4 x_pos, x_i0, x_i1, x_i2, x_i3, x_i4, x_i5, x_i6, x_i7, x_i8, x_i9, x_i10, x_i11, x_i12, x_i13, x_i14, x_i15;
// Export 63: the point size (x), the edge flag (y, not modelled) and the vertex's kill (z non-zero)
// (Xenia's notes). 0 where the shader does not write it.
vec4 x_psize;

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

void xenos_generated(const float vertex_index) {
    x_pos = xenos_every_op(xenos_vertex_fetch(vertex_index, 0u, 0u, 0u, 0u, 0u));
}

// One vertex's exports.
struct xenos_vertex {
    vec4 pos;
    vec4 i[16];
    vec4 psize;
};

xenos_vertex xenos_run(const float index) {
    x_pos = vec4(0.0, 0.0, 0.0, 1.0);
    x_i0 = vec4(0.0); x_i1 = x_i0; x_i2 = x_i0; x_i3 = x_i0; x_i4 = x_i0; x_i5 = x_i0; x_i6 = x_i0; x_i7 = x_i0;
    x_i8 = x_i0; x_i9 = x_i0; x_i10 = x_i0; x_i11 = x_i0; x_i12 = x_i0; x_i13 = x_i0; x_i14 = x_i0; x_i15 = x_i0;
    x_psize = vec4(0.0);
    xenos_generated(index);
    xenos_vertex v;
    v.pos = x_pos;
    v.i[0] = x_i0; v.i[1] = x_i1; v.i[2] = x_i2; v.i[3] = x_i3; v.i[4] = x_i4; v.i[5] = x_i5; v.i[6] = x_i6; v.i[7] = x_i7;
    v.i[8] = x_i8; v.i[9] = x_i9; v.i[10] = x_i10; v.i[11] = x_i11; v.i[12] = x_i12; v.i[13] = x_i13; v.i[14] = x_i14;
    v.i[15] = x_i15;
    v.psize = x_psize;
    return v;
}

// PA_CL_VTE_CNTL: bits 0-5 the viewport's x, y, z scale and offset; bit 8 x and y already divided
// by w, bit 9 z; bit 10 (VTX_W0_FMT) the shader's w is w itself, not its reciprocal (AMD's R6xx
// register reference: "the incoming W0 is not 1/W0"; clear, the shader wrote 1/w). The window
// position, and w.
vec4 xenos_window(const vec4 pos) {
    const uint vte = xenos_draw.control.x;
    const float w = (vte & 0x400u) != 0u ? pos.w : 1.0 / pos.w;
    vec3 p = pos.xyz;
    if ((vte & 0x100u) == 0u) p.xy /= w;
    if ((vte & 0x200u) == 0u) p.z /= w;
    if ((vte & 1u) != 0u) p.x *= xenos_draw.scale.x;
    if ((vte & 2u) != 0u) p.x += xenos_draw.offset.x;
    if ((vte & 4u) != 0u) p.y *= xenos_draw.scale.y;
    if ((vte & 8u) != 0u) p.y += xenos_draw.offset.y;
    if ((vte & 16u) != 0u) p.z *= xenos_draw.scale.z;
    if ((vte & 32u) != 0u) p.z += xenos_draw.offset.z;
    if ((xenos_draw.control.y & 2u) != 0u) p.xy += xenos_draw.target.zw;
    // Direct3D's pixel centres sit at whole coordinates, Vulkan's half a pixel in.
    if ((xenos_draw.control.y & 1u) != 0u) p.xy += 0.5;
    return vec4(p, w);
}

xenos_vertex xenos_combine(const xenos_vertex a, const xenos_vertex b, const xenos_vertex c) {
    xenos_vertex v;
    v.pos = -a.pos + b.pos + c.pos;
    for (int n = 0; n < 16; ++n) v.i[n] = -a.i[n] + b.i[n] + c.i[n];
    v.psize = a.psize;
    return v;
}

// The position the same in every shader that computes it the same way (Metal's preserveInvariance,
// which MoltenVK turns on for an invariant position): a depth pre-pass and the pass that draws again
// with GEQUAL or EQUAL must agree to the bit, as the chip's do. With fast math each shader's position
// had been fused and ordered its own way: BioShock Infinite's menu board, drawn in its depth pre-pass,
// failed its G-buffer pass's GEQUAL everywhere and came out black.
invariant gl_Position;

void main() {
    // control.z 1: a rectangle list, drawn as two triangles per rectangle; control.w: the first
    // index (VGT_INDX_OFFSET).
    const uint base = xenos_draw.control.w;
    xenos_vertex v;
    if (xenos_draw.control.z == 1u) {
        // Xenia's rule: the fourth corner mirrors the vertex opposite the longest edge across it.
        // The strip starts at that vertex: a b c, and d = -a + b + c; its triangles a b c, c b d.
        const uint r = uint(gl_VertexIndex) / 6u, k = uint(gl_VertexIndex) % 6u;
        const xenos_vertex q0 = xenos_run(float(base + 3u * r)), q1 = xenos_run(float(base + 3u * r + 1u)),
                           q2 = xenos_run(float(base + 3u * r + 2u));
        const vec2 w0 = xenos_window(q0.pos).xy, w1 = xenos_window(q1.pos).xy, w2 = xenos_window(q2.pos).xy;
        const float e12 = dot(w2 - w1, w2 - w1), e20 = dot(w0 - w2, w0 - w2), e01 = dot(w1 - w0, w1 - w0);
        const uint first = (e12 > e20 && e12 > e01) ? 0u : (e20 > e01) ? 1u : 2u;
        const uint s = k == 0u ? 0u : k == 1u ? 1u : k == 2u ? 2u : k == 3u ? 2u : k == 4u ? 1u : 3u;
        const xenos_vertex a = first == 0u ? q0 : first == 1u ? q1 : q2;
        const xenos_vertex b = first == 0u ? q1 : first == 1u ? q2 : q0;
        const xenos_vertex c = first == 0u ? q2 : first == 1u ? q0 : q1;
        v = s == 0u ? a : s == 1u ? b : s == 2u ? c : xenos_combine(a, b, c);
    } else {
        v = xenos_run(float(base + uint(gl_VertexIndex)));
    }
    for (int n = 0; n < 16; ++n) o_interpolators[n] = v.i[n];
    const vec4 p = xenos_window(v.pos);
    const vec2 ndc = p.xy / xenos_draw.target.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc * p.w, p.z * p.w, p.w);
    // Export 63's point size where written (else 1), and its kill: a killed vertex's position NaN,
    // which drops each primitive using it (the host's; the chip kills them: Xenia's notes).
    gl_PointSize = v.psize.x > 0.0 ? clamp(v.psize.x, 1.0, 256.0) : 1.0;
    if (v.psize.z != 0.0) gl_Position = vec4(uintBitsToFloat(0x7fc00000u));
}
