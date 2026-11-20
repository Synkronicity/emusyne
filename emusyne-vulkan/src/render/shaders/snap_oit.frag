#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_fragment_shader_interlock : require
layout(pixel_interlock_ordered) in;

#include "dc_shading.glsl"
layout(location = 3) flat in uint v_seq;
layout(set = 1, binding = 0) buffer Slab   { uvec4 slab[]; };
layout(set = 1, binding = 1) buffer PCount { uint pcount[]; };
layout(set = 1, binding = 2) uniform Params { uint scr_w; uint K; } P;

// DC additive ONE/ONE (src factor 1, dst factor 1): contributions add.
uvec4 tail_merge(uvec4 far, uvec4 near) {
    uint si = (near.z >> 3) & 7u, di = near.z & 7u;
    if (near.z == far.z && si == 1u && di == 1u) {
        vec3 s = min(unpackUnorm4x8(far.x).rgb + unpackUnorm4x8(near.x).rgb, vec3(1.0));
        return uvec4(packUnorm4x8(vec4(s, 1.0)), near.y, near.z, near.w);
    }
    return near;
}

void main() {
    vec4 c = dc_shade();
    if (u.atest != 0 && c.a < u.aref) discard;
    uint px = uint(gl_FragCoord.y) * P.scr_w + uint(gl_FragCoord.x);
    uint K = P.K;
    uint base = px * K;
    uint d = floatBitsToUint(dc_depth(v_uvw.z));
    uvec4 nd = uvec4(packUnorm4x8(c), d, uint(u.blend_id), v_seq);

    beginInvocationInterlockARB();
    uint n = pcount[px];
    if (n < K) {
        uint i = n;
        while (i > 0u && slab[base + i - 1u].y > d) { slab[base + i] = slab[base + i - 1u]; i--; }
        slab[base + i] = nd;
        pcount[px] = n + 1u;
    } else {
        slab[base + 0u] = tail_merge(slab[base + 0u], slab[base + 1u]);
        for (uint j = 1u; j < K - 1u; j++) slab[base + j] = slab[base + j + 1u];
        uint i = K - 1u;
        while (i > 0u && slab[base + i - 1u].y > d) { slab[base + i] = slab[base + i - 1u]; i--; }
        slab[base + i] = nd;
    }
    endInvocationInterlockARB();
}
