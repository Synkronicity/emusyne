#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(push_constant) uniform RU {
    float tx;
    float ty;
    int n;
    int fb_depth;   // 0=0555, 1=565, 2=888, 3=0888
    int fb_dither;
    int fb_concat;
} u;

// The PVR uses the 4x4 ordered matrix.
const int dither4[16] = int[16](
     0,  8,  2, 10,
    12,  4, 14,  6,
     3, 11,  1,  9,
    15,  7, 13,  5
);

float pack_expand(float channel, int bits, int concat_bits, int dither) {
    int shift = 8 - bits;
    // Dither is applied before truncating the low bits.
    float bias = u.fb_dither != 0
        ? float(dither) / float(1 << (4 - shift))
        : 0.5;
    int eight_bit = clamp(int(clamp(channel, 0.0, 1.0) * 255.0 + bias), 0, 255);
    int packed = eight_bit >> shift;
    return float((packed << shift) | concat_bits) / 255.0;
}

void main() {
    float base = -float(u.n - 1) * 0.5;
    vec4 acc = vec4(0.0);
    for (int j = 0; j < u.n; j++)
        for (int i = 0; i < u.n; i++)
            acc += texture(tex, v_uv + vec2((base + float(i)) * u.tx, (base + float(j)) * u.ty));
    vec4 color = acc / float(u.n * u.n);

    // Quantizing individual fragments changes the blend equation and is not what the PVR writes.
    if (u.fb_depth < 2) {
        ivec2 p = ivec2(gl_FragCoord.xy);
        int d = dither4[(p.y & 3) * 4 + (p.x & 3)];
        int rb_concat = u.fb_concat & 7;
        int green_bits = u.fb_depth == 1 ? 6 : 5;
        int green_concat = green_bits == 6 ? (rb_concat >> 1) : rb_concat;
        color.r = pack_expand(color.r, 5, rb_concat, d);
        color.g = pack_expand(color.g, green_bits, green_concat, d);
        color.b = pack_expand(color.b, 5, rb_concat, d);
    }
    o_color = color;
}
