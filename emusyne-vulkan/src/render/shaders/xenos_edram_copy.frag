#version 450
// Variants by define: DEPTH (1 depth and stencil; 2 a depth source's bits into a colour target; 3 a
// colour source's bits into a depth target, depth and stencil; 0 colour, a colour of another kind's
// bits where offset.w says), MS (the destination multisampled: each sample its own invocation) and SOURCE_MS
// (the source multisampled).
// 5 and 7 are 1 and 3 for a device whose shaders cannot write the stencil (NVIDIA's on Windows): drawn nine times. The first draw
// (bit -1) writes the depth, the pipeline the stencil as 0; then one for each of its bits writes that bit (the write mask) where the
// source has it, the other samples discarded.
#if DEPTH == 5
#undef DEPTH
#define DEPTH 1
#define BY_BITS
#elif DEPTH == 7
#undef DEPTH
#define DEPTH 3
#define BY_BITS
#endif
#ifdef BY_BITS
layout(push_constant) uniform Bits { layout(offset = 8) int bit; } bits;
#elif DEPTH == 1 || DEPTH == 3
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
#if DEPTH == 1 || DEPTH == 2
layout(set = 0, binding = 1) uniform USOURCE source_stencil;
#endif
#if DEPTH == 0 || DEPTH == 2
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

#if DEPTH == 3
// The 20e4 depth format's 24 bits as a float (xenos_untile.comp's from_20e4): a 4-bit exponent biased
// by 15 over a 20-bit mantissa, 0 the denormals (the mantissa times 2^-34).
float from_20e4(uint v) {
    const uint e = (v >> 20) & 15u, m = v & 0xfffffu;
    return e != 0u ? ldexp(1.0 + float(m) / 1048576.0, int(e) - 15) : ldexp(float(m), -34);
}
#endif

#if DEPTH != 1
// A 32-bit colour's word as EDRAM holds it, by its kind (red in the low bits): 1 2:10:10:10 unsigned
// normalised, 2 the 7e3 2:10:10:10 (a 3-bit exponent biased by 3 over a 7-bit mantissa, [0, 32), 0
// the denormals, the mantissa times 2^-9), both with alpha's 2 bits on top; 3 8:8:8:8; 4 16:16 float;
// 5 32-bit float; 6 8:8:8:8 gamma, its target holding linear values (xenos_renderer gamma_as_linear), the
// word its bytes: red, green and blue in the piecewise-linear encoding (xenos_pixel_head.glsl's
// xenos_linear_to_gamma, xenos_ops.glsl's xenos_gamma_to_linear), alpha linear. A tile one target of a kind wrote and another of another kind (or a depth target)
// reads is carried as its bits: each host format here holds its kind's values exactly, so the word
// comes back as it was. (Far Cry 3 clears its 7e3 light buffer by writing depth over its EDRAM, as
// a 4x surface of half the width; carried as values, or not at all, the buffer kept earlier frames'
// light, tile by tile, and lit everything.)
uint to_7e3(float f) {
    f = clamp(f, 0.0, 31.875);
    const uint bits = floatBitsToUint(f);
    const int e = int(bits >> 23) - 127;
    if (e < -2) return uint(roundEven(f * 512.0));
    const uint m = bits & 0x7fffffu;
    // The mantissa to 7 bits, to nearest (ties to even); a carry goes into the exponent.
    return min((uint(e + 3) << 7) + ((m + 0x7fffu + ((m >> 16) & 1u)) >> 16), 0x3ffu);
}
float from_7e3(uint v) {
    const uint e = (v >> 7) & 7u, m = v & 0x7fu;
    return e != 0u ? ldexp(1.0 + float(m) / 128.0, int(e) - 3) : float(m) / 512.0;
}
uint unorm10(float c) { return uint(roundEven(clamp(c, 0.0, 1.0) * 1023.0)); }
uint gamma_code(float l) {
    const float x = clamp(l, 0.0, 1.0);
    const float g = x < 0.0625 ? x * 1024.0 : x < 0.125 ? x * 512.0 + 32.0 : x < 0.5 ? x * 256.0 + 64.0 : x * 128.0 + 128.0;
    return uint(roundEven(min(g, 255.0)));
}
float gamma_linear(uint code) {
    const float g = float(code & 0xffu);
    return g < 64.0 ? g / 1024.0 : g < 96.0 ? (g - 32.0) / 512.0 : g < 192.0 ? (g - 64.0) / 256.0 : (g - 128.0) / 128.0;
}
uint word_of(vec4 c, int kind) {
    const uint alpha = uint(roundEven(clamp(c.a, 0.0, 1.0) * 3.0)) << 30;
    if (kind == 1) return unorm10(c.r) | unorm10(c.g) << 10 | unorm10(c.b) << 20 | alpha;
    if (kind == 2) return to_7e3(c.r) | to_7e3(c.g) << 10 | to_7e3(c.b) << 20 | alpha;
    if (kind == 4) return packHalf2x16(c.rg);
    if (kind == 5) return floatBitsToUint(c.r);
    if (kind == 6) return gamma_code(c.r) | gamma_code(c.g) << 8 | gamma_code(c.b) << 16 | uint(roundEven(clamp(c.a, 0.0, 1.0) * 255.0)) << 24;
    return packUnorm4x8(c);
}
vec4 colour_of(uint w, int kind) {
    if (kind == 1) return vec4(vec3(uvec3(w, w >> 10, w >> 20) & 0x3ffu) / 1023.0, float(w >> 30) / 3.0);
    if (kind == 2) return vec4(from_7e3(w & 0x3ffu), from_7e3((w >> 10) & 0x3ffu), from_7e3((w >> 20) & 0x3ffu), float(w >> 30) / 3.0);
    if (kind == 4) return vec4(unpackHalf2x16(w), 0.0, 1.0);
    if (kind == 5) return vec4(uintBitsToFloat(w), 0.0, 0.0, 1.0);
    if (kind == 6) return vec4(gamma_linear(w), gamma_linear(w >> 8), gamma_linear(w >> 16), float(w >> 24) / 255.0);
    return unpackUnorm4x8(w);
}
#endif

#if DEPTH == 1 || DEPTH == 3
void put_stencil(uint stencil) {
#ifdef BY_BITS
    if (bits.bit >= 0 && ((stencil >> bits.bit) & 1u) == 0u) discard;
#else
    gl_FragStencilRefARB = int(stencil);
#endif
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
    ivec2 here = ivec2(floor(gl_FragCoord.xy)) * dest_scale + place(s, dest_scale) + offset.xy;
#if DEPTH == 2 || DEPTH == 3
    // Between a depth target and a colour one, the halves of each tile exchanged: a depth target's samples sit in
    // an EDRAM tile (80 samples across) with its left and right 40 samples the other way round from a 32-bit
    // colour target's (Xenia's notes on the EDRAM layout). Far Cry 3 shows it: it puts its depth and stencil back
    // by drawing them as colour over the depth target's tiles in 32 rectangles 40 pixels wide, each pair's texture
    // columns exchanged, so that the depth target reads them the right way round. Carried over straight (to
    // 2026-12-14) every other 40 columns of its depth and stencil were their neighbours': its lights tested the
    // wrong stencil in stripes, its forward passes over the deferred ones (hair, leaves) failed their depth tests
    // and the deferred pass's emissive reading of their material code showed, white, from the cage scene on.
    // (The regions are whole tiles, the source's tile width 80 samples: its place in the tile is here.x mod 80.)
    here.x += (here.x % 80) < 40 ? 40 : -40;
#endif
    // Within the source's image: a source whose width ends inside a tile has the other half of its last tile
    // beyond its host image (EDRAM holds those samples; the image does not: edram_sync reports it), and an
    // unchecked read past an image's end faults the GPU on Metal (the device lost, the game left waiting on its
    // GPU till Direct3D's watchdog: Far Cry 3 in its menus, 2026-12-14).
#if SOURCE_MS
    const ivec2 size = textureSize(source);
#else
    const ivec2 size = textureSize(source, 0);
#endif
    const ivec2 pixel = clamp(here / source_scale, ivec2(0), size - 1);
    const int sample_index = index_of(here - pixel * source_scale, source_scale);
#if SOURCE_MS
#define FETCH(t) texelFetch(t, pixel, sample_index)
#else
#define FETCH(t) texelFetch(t, pixel, 0)
#endif
#if DEPTH == 1
    gl_FragDepth = FETCH(source).r;
    put_stencil(FETCH(source_stencil).r);
#elif DEPTH == 2
    // EDRAM's word for a depth sample: the depth's 24 bits over the stencil's 8; an 8:8:8:8
    // colour's: red in the low byte, alpha in the high (Xenia's layout notes), so the stencil's
    // byte is red. Direct3D clears a colour target by writing depth and stencil over its EDRAM in
    // a depth-only pass, their bits the colour's: white as depth 1 and stencil 0xFF (Mass Effect's
    // and Dishonored's light attenuation buffers, which multiply each light's shadow into them and
    // read them back as its light). With the stencil as alpha (taken here before, from BioShock
    // Infinite's light masks, to 2026-12-09) the buffer read 0, no sunlight reached the static world
    // and no shadow showed; BioShock Infinite's menu scene gains the sunlight its masks had blocked
    // on the street. (Which way round the depth's bytes fall is inferred.)
    // Rounded as xenos_resolve.comp rounds: depth 1 times 16777215 plus a half is 16777215.5, which
    // a 32-bit float rounds to 16777216, 2^24, and shifted over the stencil it was gone: every
    // white clear came out as red alone (to 2026-12-11; Dishonored's had read as "depth 0", Mass
    // Effect's character creator lit Shepard red).
    // offset.w: the depth's format (bit 0: 20e4), the destination's kind of word above it (0: 8:8:8:8).
    const uint d24 = (offset.w & 15) == 1 ? float24(FETCH(source).r) : uint(roundEven(clamp(FETCH(source).r, 0.0, 1.0) * 16777215.0));
    const uint word = d24 << 8 | (FETCH(source_stencil).r & 0xffu);
    const int kind = (offset.w >> 4) & 15;
    colour = colour_of(word, kind == 0 ? 3 : kind);
#elif DEPTH == 3
    // The other way (DEPTH 2's inverse): an 8:8:8:8 colour's word read as a depth sample's, the stencil
    // its red byte, the depth's 24 bits green, blue and alpha (24-bit normalised, or 20e4 where
    // offset.w is 1, the destination's format). Far Cry 3 puts its depth and stencil back into EDRAM so,
    // by drawing them as colour over the depth target's tiles; its lighting then tests that stencil.
    // offset.w: the destination's depth format (bit 0: 20e4), the source's kind of word above it (0: 8:8:8:8).
    const int kind = (offset.w >> 4) & 15;
    const uint word = word_of(FETCH(source), kind == 0 ? 3 : kind);
    const uint d24 = word >> 8;
    gl_FragDepth = (offset.w & 15) == 1 ? min(from_20e4(d24), 1.0) : float(d24) / 16777215.0;
    put_stencil(word & 0xffu);
#else
    colour = FETCH(source);
    // offset.w: the source's kind of word, the destination's above it (0: the same format, as it is).
    if (offset.w != 0) colour = colour_of(word_of(colour, offset.w & 15), (offset.w >> 4) & 15);
#endif
}
