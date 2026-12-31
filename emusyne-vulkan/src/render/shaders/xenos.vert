#version 450
// Xenos's vertex shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which writes the exports (x_pos, x_i0-x_i15). main() then does the
// window transform PA_CL_VTE_CNTL asks for, into Vulkan's clip space over the render target.
#define XENOS_VERTEX 1
#define XENOS_OPENS_LAYOUTS 1
#define XENOS_NUDGED 1 // (point-sampled reads moved a hair on, on every GPU: xenos_renderer_vk.cpp fetch_nudge)

layout(std430, set = 0, binding = 0) readonly buffer xenos_vertex_block { uint words[]; } xenos_vertex_memory;

#include "xenos_ops.glsl"

layout(push_constant) uniform xenos_draw_block {
    vec4 target;   // the render target's width and height; the window offset
    vec4 scale;    // PA_CL_VPORT_XSCALE, _YSCALE, _ZSCALE
    vec4 offset;   // PA_CL_VPORT_XOFFSET, _YOFFSET, _ZOFFSET
    uvec4 control; // PA_CL_VTE_CNTL; bit 0 pixel centres at whole coordinates, bit 1 the window
                   // offset, bit 2 clipping off, bits 8-12 the vertex grid (PA_SU_VTX_CNTL's); a rectangle
                   // list; the first index
} xenos_draw;

layout(location = 0) out vec4 o_interpolators[16];

vec4 x_pos, x_i0, x_i1, x_i2, x_i3, x_i4, x_i5, x_i6, x_i7, x_i8, x_i9, x_i10, x_i11, x_i12, x_i13, x_i14, x_i15;
// Export 63: the point size (x), the edge flag (y, not modelled) and the vertex's kill (z non-zero)
// (Xenia's notes). 0 where the shader does not write it.
vec4 x_psize;

#include "xenos_vertex_fetch.glsl"

// An interpolator of a module that leaves their numbers to the draw (UCODE::open_layout::outs): written where the bound program
// writes it, the number at the place of the program's first step for it; 255: nowhere (Direct3D took it out of the bound one).
void xenos_open_out(const uint place, const vec4 value) {
    switch ((xenos_constants.open_outs[place >> 4u][(place >> 2u) & 3u] >> (8u * (place & 3u))) & 0xffu) {
        case 0u: x_i0 = value; break;
        case 1u: x_i1 = value; break;
        case 2u: x_i2 = value; break;
        case 3u: x_i3 = value; break;
        case 4u: x_i4 = value; break;
        case 5u: x_i5 = value; break;
        case 6u: x_i6 = value; break;
        case 7u: x_i7 = value; break;
        case 8u: x_i8 = value; break;
        case 9u: x_i9 = value; break;
        case 10u: x_i10 = value; break;
        case 11u: x_i11 = value; break;
        case 12u: x_i12 = value; break;
        case 13u: x_i13 = value; break;
        case 14u: x_i14 = value; break;
        case 15u: x_i15 = value; break;
        default: break;
    }
}

void xenos_generated(const float vertex_index) {
    x_pos = xenos_every_op(xenos_vertex_fetch(vertex_index, 0u, 0u, 0u, 0u, 0u) + xenos_open_every(vertex_index));
    xenos_open_out(0u, x_pos);
}

#include "xenos_vertex_main.glsl"
