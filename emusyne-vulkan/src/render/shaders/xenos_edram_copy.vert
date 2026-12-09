#version 450

// An EDRAM copy by drawing (xenos_renderer::edram_sync where a copy has many regions, or its
// targets' MSAA modes differ): instance n covers region n of the destination target, and hands the
// fragment shader where its samples lie in the source target (xenos_edram_copy.frag).
struct region {
    ivec4 rect; // the destination's x, y, width and height, in its pixels
    // xy: the source's sample-space place less the destination's (EDRAM is 80x16 samples a tile: a
    // pixel 1x1 samples, 1x2 with 2x MSAA, 2x2 with 4x); z: the sample grids, the source's x and y
    // scale in bits 0-3 and 4-7, the destination's in 8-11 and 12-15; w: a depth source's format
    // where its bits go into colour (RB_DEPTH_INFO bit 16: 1 the 20e4 float), or for a colour
    // source the 2:10:10:10 encodings its bits go between (xenos_renderer::colour_recode; 0 none).
    ivec4 offset;
};
layout(set = 0, binding = 2) readonly buffer Regions { region regions[]; };

layout(push_constant) uniform Push {
    vec2 target; // the destination's size in pixels
} p;

layout(location = 0) flat out ivec4 offset;

void main() {
    const region r = regions[gl_InstanceIndex];
    const ivec2 corner = ivec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    const vec2 at = vec2(r.rect.xy + corner * r.rect.zw);
    gl_Position = vec4(at / p.target * 2.0 - 1.0, 0.0, 1.0);
    offset = r.offset;
}
