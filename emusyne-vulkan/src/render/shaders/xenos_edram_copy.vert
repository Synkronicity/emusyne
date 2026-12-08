#version 450

// An EDRAM copy by drawing (xenos_renderer::edram_sync where a copy has many regions): instance n
// covers region n of the destination target, and hands the fragment shader where its pixels lie in
// the source target (xenos_edram_copy.frag).
struct region {
    ivec4 rect; // the destination's x, y, width and height
    ivec4 offset; // the source's pixel less the destination's (x, y)
};
layout(set = 0, binding = 2) readonly buffer Regions { region regions[]; };

layout(push_constant) uniform Push {
    vec2 target; // the destination's size in pixels
} p;

layout(location = 0) flat out ivec2 offset;

void main() {
    const region r = regions[gl_InstanceIndex];
    const ivec2 corner = ivec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    const vec2 at = vec2(r.rect.xy + corner * r.rect.zw);
    gl_Position = vec4(at / p.target * 2.0 - 1.0, 0.0, 1.0);
    offset = r.offset.xy;
}
