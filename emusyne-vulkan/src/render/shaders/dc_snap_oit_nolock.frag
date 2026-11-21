#version 450
#extension GL_GOOGLE_include_directive : require
// Slots fill in whatever order the GPU runs the fragments, not in submission order.

#include "dc_shading.glsl"
layout(location = 3) flat in uint v_seq;
layout(set = 1, binding = 0) buffer Slab   { uvec4 slab[]; };
layout(set = 1, binding = 1) buffer PCount { uint pcount[]; };
layout(set = 1, binding = 2) uniform Params { uint scr_w; uint K; } P;

void main() {
    vec4 c = dc_shade();
    if (u.atest != 0 && c.a < u.aref) discard;
    uint px = uint(gl_FragCoord.y) * P.scr_w + uint(gl_FragCoord.x);
    uint slot = atomicAdd(pcount[px], 1u);
    if (slot >= P.K) return;
    slab[px * P.K + slot] = uvec4(packUnorm4x8(c), floatBitsToUint(dc_depth(v_uvw.z)), uint(u.blend_id), v_seq);
}
