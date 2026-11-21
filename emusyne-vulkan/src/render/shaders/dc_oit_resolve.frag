#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D opaque;
layout(set = 0, binding = 1) readonly buffer PCount { uint pcount[]; };
layout(set = 0, binding = 2) readonly buffer Slab   { uvec4 slab[]; };
layout(set = 0, binding = 3) uniform Params { uint scr_w; uint K; } P;
layout(set = 0, binding = 4) uniform sampler2D opaque_depth;

const int MAX_LAYERS = 32;

vec3 fsrc(uint f, vec3 dst, float sa) {
    switch (f) { case 0u: return vec3(0.0); case 1u: return vec3(1.0); case 2u: return dst; case 3u: return 1.0 - dst;
                 case 4u: return vec3(sa); case 5u: return vec3(1.0 - sa); case 6u: return vec3(1.0); default: return vec3(0.0); }
}
vec3 fdst(uint f, vec3 src, float sa) {
    switch (f) { case 0u: return vec3(0.0); case 1u: return vec3(1.0); case 2u: return src; case 3u: return 1.0 - src;
                 case 4u: return vec3(sa); case 5u: return vec3(1.0 - sa); case 6u: return vec3(1.0); default: return vec3(0.0); }
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    uint px = uint(p.y) * P.scr_w + uint(p.x);
    vec3 dst = texelFetch(opaque, p, 0).rgb;
    float opq = texelFetch(opaque_depth, p, 0).r;   // GEQUAL: depth >= opaque in front / coplanar

    uint cnt = min(pcount[px], min(P.K, uint(MAX_LAYERS)));
    uint base = px * P.K;

    uvec4 list[MAX_LAYERS];
    int n = 0;
    for (uint i = 0u; i < cnt; i++)
        if (uintBitsToFloat(slab[base + i].y) >= opq) list[n++] = slab[base + i];
    if (n == 0) { o_color = vec4(dst, 1.0); return; }

    // Equal depths composite in submission order, as the hardware draws coplanar layers.
    for (int a = 1; a < n; a++) {
        uvec4 key = list[a]; int b = a - 1;
        float kd = uintBitsToFloat(key.y);
        while (b >= 0 && (uintBitsToFloat(list[b].y) > kd || (uintBitsToFloat(list[b].y) == kd && list[b].w > key.w))) {
            list[b + 1] = list[b]; b--;
        }
        list[b + 1] = key;
    }
    for (int k = 0; k < n; k++) {
        vec4 s = unpackUnorm4x8(list[k].x);
        uint id = list[k].z, si = (id >> 3) & 7u, di = id & 7u;
        dst = s.rgb * fsrc(si, dst, s.a) + dst * fdst(di, s.rgb, s.a);
    }
    o_color = vec4(dst, 1.0);
}
