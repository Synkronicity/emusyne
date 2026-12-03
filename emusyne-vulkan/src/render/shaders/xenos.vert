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
    uvec4 control; // PA_CL_VTE_CNTL; bit 0 pixel centres at whole coordinates, bit 1 the window offset
} xenos_draw;

layout(location = 0) out vec4 o_interpolators[16];

vec4 x_pos, x_i0, x_i1, x_i2, x_i3, x_i4, x_i5, x_i6, x_i7, x_i8, x_i9, x_i10, x_i11, x_i12, x_i13, x_i14, x_i15;

uint xenos_swap(const uint v, const uint mode) {
    if (mode == 1u) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    if (mode == 2u) return (v << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | (v >> 24);
    if (mode == 3u) return (v << 16) | (v >> 16);
    return v;
}

uint xenos_vertex_word(const uint at, const uint endian) {
    return at < uint(xenos_vertex_memory.words.length()) ? xenos_swap(xenos_vertex_memory.words[at], endian) : 0u;
}

// A vertex fetch: slot's buffer, the vertex `index` (bit 0 of flags: rounded, else floored), its
// words at offset + index * stride. Flags bit 1: signed, bit 2: integer (not normalised). Formats:
// Xenia's VertexFormat numbering; missing components read (0, 0, 0, 1).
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

void main() {
    x_pos = vec4(0.0, 0.0, 0.0, 1.0);
    x_i0 = vec4(0.0); x_i1 = x_i0; x_i2 = x_i0; x_i3 = x_i0; x_i4 = x_i0; x_i5 = x_i0; x_i6 = x_i0; x_i7 = x_i0;
    x_i8 = x_i0; x_i9 = x_i0; x_i10 = x_i0; x_i11 = x_i0; x_i12 = x_i0; x_i13 = x_i0; x_i14 = x_i0; x_i15 = x_i0;
    xenos_generated(float(gl_VertexIndex));
    o_interpolators[0] = x_i0; o_interpolators[1] = x_i1; o_interpolators[2] = x_i2; o_interpolators[3] = x_i3;
    o_interpolators[4] = x_i4; o_interpolators[5] = x_i5; o_interpolators[6] = x_i6; o_interpolators[7] = x_i7;
    o_interpolators[8] = x_i8; o_interpolators[9] = x_i9; o_interpolators[10] = x_i10; o_interpolators[11] = x_i11;
    o_interpolators[12] = x_i12; o_interpolators[13] = x_i13; o_interpolators[14] = x_i14; o_interpolators[15] = x_i15;

    // PA_CL_VTE_CNTL: bits 0-5 the viewport's x, y, z scale and offset; bit 8 x and y already
    // divided by w, bit 9 z; bit 10 w already its reciprocal.
    const uint vte = xenos_draw.control.x;
    const float w = (vte & 0x400u) != 0u ? 1.0 / x_pos.w : x_pos.w;
    vec3 p = x_pos.xyz;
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
    const vec2 ndc = p.xy / xenos_draw.target.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc * w, p.z * w, w);
    gl_PointSize = 1.0;
}
