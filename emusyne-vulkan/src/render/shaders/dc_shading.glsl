layout(location = 0) in vec4 v_col;
layout(location = 1) in vec3 v_uvw;
layout(location = 2) in vec4 v_off;   // off.rgb = offset colour, off.a = fog coeff (or bump K1)

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(std430, set = 0, binding = 1) readonly buffer FogTable { uint entry[128]; } fog_table;
layout(push_constant) uniform FSU {
#define DC_INT(name) int name;
#define DC_FLOAT(name) float name;
#include "dc_fragment_state.inc"
#undef DC_INT
#undef DC_FLOAT
} u;
float dc_depth(float invw) { return log2(1.0 + max(100000.0 * invw, -0.999999)) / 34.0; }
float table_fog(float invw) {
    if (u.fog_density <= 0.0 || invw <= 0.0) return 0.0;
    float fw = clamp(invw * u.fog_density, 1.0, 255.9999);
    int e = clamp(int(floor(log2(fw))), 0, 7);
    float mi = (fw * exp2(-float(e)) - 1.0) * 16.0;
    int top4 = clamp(int(floor(mi)), 0, 15);
    uint pair = fog_table.entry[(e << 4) | top4];
    return mix(float((pair >> 8) & 255u), float(pair & 255u), mi - float(top4)) / 255.0;
}

vec4 dc_shade() {
    vec4 c = v_col / v_uvw.z;
    if (u.tex_en != 0) {
        vec2 uv = v_uvw.xy / v_uvw.z;
        vec4 t = texture(tex, uv);
        if (u.bump != 0) {   // bump map, DC bible 3.4.7.3.1: texel = S/R angles 4444, off = K1K2K3Q
            const float HALF_PI = 1.57079632679, TWO_PI = 6.28318530718;
            float s = HALF_PI * (t.a * 15.0 * 16.0 + t.r * 15.0) / 255.0;
            float r = TWO_PI  * (t.g * 15.0 * 16.0 + t.b * 15.0) / 255.0;
            t = vec4(1.0, 1.0, 1.0, clamp(v_off.a + v_off.r * sin(s) + v_off.g * cos(s) * cos(r - TWO_PI * v_off.b), 0.0, 1.0));
        }
        if      (u.shading == 0) c = t;                                              // decal
        else if (u.shading == 1) c = vec4(t.rgb * c.rgb, t.a);                       // modulate
        else if (u.shading == 2) c = vec4(t.rgb * t.a + c.rgb * (1.0 - t.a), c.a);   // decal alpha
        else                     c = vec4(t.rgb * c.rgb, t.a * c.a);                 // modulate alpha
    }
    if (u.off_en != 0 && u.bump == 0) c = vec4(clamp(c.rgb + v_off.rgb, 0.0, 1.0), c.a);
    float fog = (u.fog_ctrl == 0 || u.fog_ctrl == 3) ? table_fog(v_uvw.z)
              : (u.fog_ctrl == 1 && u.bump == 0) ? clamp(v_off.a, 0.0, 1.0) : 0.0;
    if (u.fog_ctrl == 3) c.a = fog;
    else if (u.fog_ctrl != 2) c.rgb = mix(c.rgb, vec3(u.fog_r, u.fog_g, u.fog_b), fog);
    return c;
}

