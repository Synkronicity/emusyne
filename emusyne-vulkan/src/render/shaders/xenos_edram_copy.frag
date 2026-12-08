#version 450
// Variants by define: DEPTH (1 depth and stencil; 2 a depth source's bits into an 8:8:8:8 colour
// target; 0 colour), MS (the destination multisampled: each sample its own invocation) and SOURCE_MS
// (the source multisampled).
#if DEPTH == 1
#extension GL_ARB_shader_stencil_export : require
#endif

// An EDRAM copy by drawing (xenos_edram_copy.vert): each pixel (each sample) of a region of the
// destination target from the source target's sample at the same place in EDRAM, exactly: depth as
// its float, stencil exported, colour as its value. A target's samples in EDRAM (Xenia's notes on
// the layout): an MSAA surface is a single-sampled one twice as tall (2x) and also twice as wide (4x),
// a pixel's samples 1x2 or 2x2. Host samples by their standard places: 2x's sample 1 the upper
// (0.25, 0.25), 0 the lower; 4x's 0 1 / 2 3, rows from the top.
#if SOURCE_MS
#define SOURCE sampler2DMS
#define USOURCE usampler2DMS
#else
#define SOURCE sampler2D
#define USOURCE usampler2D
#endif

layout(set = 0, binding = 0) uniform SOURCE source;
#if DEPTH
layout(set = 0, binding = 1) uniform USOURCE source_stencil;
#endif
#if DEPTH != 1
layout(location = 0) out vec4 colour;
#endif
layout(location = 0) flat in ivec4 offset;

// A sample's place in its pixel's grid (scale: the grid's size, 1x1, 1x2 or 2x2).
ivec2 place(int s, ivec2 scale) {
    if (scale.x == 2) return ivec2(s & 1, s >> 1);
    if (scale.y == 2) return ivec2(0, 1 - s);
    return ivec2(0);
}
int index_of(ivec2 at, ivec2 scale) {
    if (scale.x == 2) return at.y * 2 + at.x;
    if (scale.y == 2) return 1 - at.y;
    return 0;
}

#if DEPTH == 2
// A float as the 20e4 depth format's 24 bits (RB_DEPTH_INFO bit 16): a 4-bit exponent biased by
// 15 over a 20-bit mantissa, no sign, below 2; the mantissa rounded to nearest, ties to even.
uint float24(float f) {
    const uint bits = floatBitsToUint(clamp(f, 0.0, 1.9999999));
    int e = int(bits >> 23) - 127 + 15;
    uint m = bits & 0x7fffffu;
    if (e <= 0) {
        m = e < -23 ? 0u : (m | 0x800000u) >> uint(1 - e);
        e = 0;
    }
    return min((uint(e) << 20) + ((m + 3u + ((m >> 3) & 1u)) >> 3), 0xffffffu);
}
#endif

void main() {
    const ivec2 source_scale = ivec2(offset.z & 15, (offset.z >> 4) & 15);
    const ivec2 dest_scale = ivec2((offset.z >> 8) & 15, (offset.z >> 12) & 15);
#if MS
    const int s = gl_SampleID;
#else
    const int s = 0;
#endif
    const ivec2 here = ivec2(floor(gl_FragCoord.xy)) * dest_scale + place(s, dest_scale) + offset.xy;
    const ivec2 pixel = here / source_scale;
    const int sample_index = index_of(here - pixel * source_scale, source_scale);
#if SOURCE_MS
#define FETCH(t) texelFetch(t, pixel, sample_index)
#else
#define FETCH(t) texelFetch(t, pixel, 0)
#endif
#if DEPTH == 1
    gl_FragDepth = FETCH(source).r;
    gl_FragStencilRefARB = int(FETCH(source_stencil).r);
#elif DEPTH == 2
    // EDRAM's word for a depth sample: the depth's 24 bits over the stencil's 8; an 8:8:8:8
    // colour's: red in the high byte, alpha in the low. Direct3D clears a colour target by writing
    // depth and stencil over its EDRAM, and BioShock Infinite's light masks show the stencil's byte
    // is alpha: a mask cleared to (0, 0, 0, 1) has its 4x part written as stencil 0xFF and Z 0,
    // its last rows as that colour. (Which way round the depth's bytes fall is inferred.)
    const uint d24 = offset.w == 1 ? float24(FETCH(source).r) : uint(clamp(FETCH(source).r, 0.0, 1.0) * 16777215.0 + 0.5);
    const uint word = d24 << 8 | (FETCH(source_stencil).r & 0xffu);
    colour = vec4(uvec4(word >> 24, word >> 16, word >> 8, word) & 0xffu) / 255.0;
#else
    colour = FETCH(source);
#endif
}
