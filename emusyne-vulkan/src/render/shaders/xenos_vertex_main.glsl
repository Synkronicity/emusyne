// The vertex skeletons' shared end (xenos.vert, the translated programs'; xenos_interp.vert, the
// interpreter's): a vertex's exports from xenos_generated, the window transform, rectangle lists and
// main. The including file declares xenos_draw (its first four members these), o_interpolators, the
// exports x_pos, x_i0-x_i15 and x_psize, and xenos_generated.
#ifndef XENOS_OWN_MAIN
// One vertex's exports.
struct xenos_vertex {
    vec4 pos;
    vec4 i[16];
    vec4 psize;
};

xenos_vertex xenos_run(const float index) {
    x_pos = vec4(0.0, 0.0, 0.0, 1.0);
    x_i0 = vec4(0.0); x_i1 = x_i0; x_i2 = x_i0; x_i3 = x_i0; x_i4 = x_i0; x_i5 = x_i0; x_i6 = x_i0; x_i7 = x_i0;
    x_i8 = x_i0; x_i9 = x_i0; x_i10 = x_i0; x_i11 = x_i0; x_i12 = x_i0; x_i13 = x_i0; x_i14 = x_i0; x_i15 = x_i0;
    x_psize = vec4(0.0);
    xenos_generated(index);
    xenos_vertex v;
    v.pos = x_pos;
    v.i[0] = x_i0; v.i[1] = x_i1; v.i[2] = x_i2; v.i[3] = x_i3; v.i[4] = x_i4; v.i[5] = x_i5; v.i[6] = x_i6; v.i[7] = x_i7;
    v.i[8] = x_i8; v.i[9] = x_i9; v.i[10] = x_i10; v.i[11] = x_i11; v.i[12] = x_i12; v.i[13] = x_i13; v.i[14] = x_i14;
    v.i[15] = x_i15;
    v.psize = x_psize;
    return v;
}
#endif

// PA_CL_VTE_CNTL: bits 0-5 the viewport's x, y, z scale and offset; bit 8 x and y already divided
// by w, bit 9 z; bit 10 (VTX_W0_FMT) the shader's w is w itself, not its reciprocal (AMD's R6xx
// register reference: "the incoming W0 is not 1/W0"; clear, the shader wrote 1/w). The window
// position, and w.
vec4 xenos_window(const vec4 pos) {
    const uint vte = xenos_draw.control.x;
    // A w of exactly 0 is a direction, no point: divided by here and multiplied by again below it was not a number, and every
    // primitive with the vertex was dropped. A w next to 0 instead, given back as well: the offset times it is nothing, the
    // position the viewport's scale alone. Just Cause 2's sky is a dome of 32 triangles about one such vertex, straight up,
    // wherever the camera looks level: black for seconds, and there again as it tilts. (Not smaller: x / w times the scale
    // stays a float for any x to some 1e15. The snap below asks the program's own w.)
    const float w = (vte & 0x400u) != 0u ? (pos.w == 0.0 ? 1e-20 : pos.w) : 1.0 / pos.w;
    vec3 p = pos.xyz;
    if ((vte & 0x100u) == 0u) p.xy /= w;
    if ((vte & 0x200u) == 0u) p.z /= w;
    if ((vte & 1u) != 0u) p.x *= xenos_draw.scale.x;
    if ((vte & 2u) != 0u) p.x += xenos_draw.offset.x;
    if ((vte & 4u) != 0u) p.y *= xenos_draw.scale.y;
    if ((vte & 8u) != 0u) p.y += xenos_draw.offset.y;
    if ((vte & 16u) != 0u) p.z *= xenos_draw.scale.z;
    if ((vte & 32u) != 0u) p.z += xenos_draw.offset.z;
    if ((xenos_draw.control.y & 2u) != 0u) p.xy += xenos_draw.target.zw;
    // The chip's setup unit snaps each vertex to PA_SU_VTX_CNTL's grid (control.y bits 8-9 its ROUND_MODE: truncate,
    // round, to even, to odd; 10-12 its QUANT_MODE: 1/16, 1/8, 1/4, 1/2, 1 pixel; Xenia's notes), in its own pixel space
    // (Direct3D's centres, before Vulkan's half pixel), after clipping: here those in front of the eye. The host snaps to
    // its own finer grid (Metal's 1/256), where a rounding error ~1e-4 pixel apart moves a vertex a step: two passes that
    // draw the same vertices through different viewports came apart. Mirror's Edge draws Faith's depth pre-pass at 2x
    // MSAA through a viewport a quarter pixel over (639.75, 360.25, sample 0 on the 1x pixel's centre), its base pass at
    // 1x through 640, 360, GEQUAL against the pre-pass less 1e-6: on the host about one vertex in five landed a 1/256 step
    // off its twin, the triangles round it tilted by up to ~3e-6 in depth, failed, and her body had holes, others each
    // frame. On the chip's 1/16 grid both passes' vertices land on the same points, a quarter pixel (4/16) apart.
    if ((vte & 0x100u) != 0u || pos.w > 0.0) {
        const uint quant = (xenos_draw.control.y >> 10) & 7u, rounding = (xenos_draw.control.y >> 8) & 3u;
        const float steps = quant <= 4u ? float(16u >> quant) : 256.0; // 5-7: none on the 360 (R600's 1/256)
        const vec2 q = p.xy * steps, f = floor(q), d = q - f;
        const vec2 odd = mix(f + 1.0, f, equal(mod(f, 2.0), vec2(1.0))); // a tie to the odd neighbour
        const vec2 r = rounding == 0u ? f : rounding == 1u ? floor(q + 0.5) : rounding == 2u ? roundEven(q) :
                                         mix(mix(f, f + 1.0, greaterThan(d, vec2(0.5))), odd, equal(d, vec2(0.5)));
        p.xy = r / steps;
    }
    // Direct3D's pixel centres sit at whole coordinates, Vulkan's half a pixel in.
    if ((xenos_draw.control.y & 1u) != 0u) p.xy += 0.5;
    // Clipping off (PA_CL_CLIP_CNTL CLIP_DISABLE, control.y bit 2): nothing is clipped, a depth outside
    // 0-1 is clamped where the chip writes it; Vulkan would clip the primitive away. Direct3D's fast
    // clears draw so, their depth a hair below 0 (Deus Ex's light buffer cleared to black by a 4x-MSAA
    // depth and stencil rectangle at -3.7e-9: clipped here, the buffer kept older targets' bits, a
    // grey that lit every surface at full strength). Here only on a device without depth clamp (the
    // pipeline's clamp, per fragment, else: xenos_renderer_vk.cpp make_pipeline): per vertex, exact for
    // the flat rectangles such draws are, not for a sloped primitive crossing 0 or 1.
    if ((xenos_draw.control.y & 4u) != 0u) p.z = clamp(p.z, 0.0, 1.0);
    return vec4(p, w);
}

#ifndef XENOS_OWN_MAIN
xenos_vertex xenos_combine(const xenos_vertex a, const xenos_vertex b, const xenos_vertex c) {
    xenos_vertex v;
    v.pos = -a.pos + b.pos + c.pos;
    for (int n = 0; n < 16; ++n) v.i[n] = -a.i[n] + b.i[n] + c.i[n];
    v.psize = a.psize;
    return v;
}
#endif

// The position the same in every shader that computes it the same way (Metal's preserveInvariance,
// which MoltenVK turns on for an invariant position): a depth pre-pass and the pass that draws again
// with GEQUAL or EQUAL must agree to the bit, as the chip's do. With fast math each shader's position
// had been fused and ordered its own way: BioShock Infinite's menu board, drawn in its depth pre-pass,
// failed its G-buffer pass's GEQUAL everywhere and came out black.
invariant gl_Position;

#ifndef XENOS_OWN_MAIN
void main() {
    // control.z 1: a rectangle list, drawn as two triangles per rectangle; control.w: the first
    // index (VGT_INDX_OFFSET).
    const uint base = xenos_draw.control.w;
    xenos_vertex v;
    // Rectangle lists in a skeleton of their own (XENOS_NO_RECTANGLES: the others'): it runs the program for three
    // vertices, and a compiler takes it as code four times over.
#ifndef XENOS_NO_RECTANGLES
    if (xenos_draw.control.z == 1u) {
        // Xenia's rule: the fourth corner mirrors the vertex opposite the longest edge across it.
        // The strip starts at that vertex: a b c, and d = -a + b + c; its triangles a b c, c b d.
        const uint r = uint(gl_VertexIndex) / 6u, k = uint(gl_VertexIndex) % 6u;
        const xenos_vertex q0 = xenos_run(float(base + 3u * r)), q1 = xenos_run(float(base + 3u * r + 1u)),
                           q2 = xenos_run(float(base + 3u * r + 2u));
        const vec2 w0 = xenos_window(q0.pos).xy, w1 = xenos_window(q1.pos).xy, w2 = xenos_window(q2.pos).xy;
        const float e12 = dot(w2 - w1, w2 - w1), e20 = dot(w0 - w2, w0 - w2), e01 = dot(w1 - w0, w1 - w0);
        const uint first = (e12 > e20 && e12 > e01) ? 0u : (e20 > e01) ? 1u : 2u;
        const uint s = k == 0u ? 0u : k == 1u ? 1u : k == 2u ? 2u : k == 3u ? 2u : k == 4u ? 1u : 3u;
        const xenos_vertex a = first == 0u ? q0 : first == 1u ? q1 : q2;
        const xenos_vertex b = first == 0u ? q1 : first == 1u ? q2 : q0;
        const xenos_vertex c = first == 0u ? q2 : first == 1u ? q0 : q1;
        v = s == 0u ? a : s == 1u ? b : s == 2u ? c : xenos_combine(a, b, c);
    } else
#endif
    {
        v = xenos_run(float(base + uint(gl_VertexIndex)));
    }
    for (int n = 0; n < 16; ++n) o_interpolators[n] = v.i[n];
    const vec4 p = xenos_window(v.pos);
    const vec2 ndc = p.xy / xenos_draw.target.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc * p.w, p.z * p.w, p.w);
    // Export 63's point size where written (else 1), and its kill: a killed vertex's position NaN,
    // which drops each primitive using it (the host's; the chip kills them: Xenia's notes).
    gl_PointSize = v.psize.x > 0.0 ? clamp(v.psize.x, 1.0, 256.0) : 1.0;
    if (v.psize.z != 0.0) gl_Position = vec4(uintBitsToFloat(0x7fc00000u));
}
#endif
