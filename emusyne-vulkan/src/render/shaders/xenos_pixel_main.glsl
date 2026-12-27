// The pixel skeletons' shared main (xenos.frag, xenos_interp.frag): the exports from xenos_generated,
// the alpha test, the targets' formats.
void main() {
    x_c0 = vec4(0.0); x_c1 = x_c0; x_c2 = x_c0; x_c3 = x_c0;
#ifdef XENOS_DEPTH
    x_depth = vec4(gl_FragCoord.z);
#endif
    xenos_generated();
    // The alpha test, on colour 0's alpha before blending: the functions are Vulkan's order.
    const uint test = xenos_constants.alpha_test;
    if ((test & 8u) != 0u) {
        const float a = x_c0.a, ref = xenos_constants.alpha_ref;
        const uint f = test & 7u;
        const bool pass = f == 0u ? false : f == 1u ? a < ref : f == 2u ? a == ref : f == 3u ? a <= ref :
                          f == 4u ? a > ref : f == 5u ? a != ref : f == 6u ? a >= ref : true;
        if (!pass) discard;
    }
    // Each target's exponent bias scales what goes into it (after the alpha test, before blending).
    // A target held as half floats whose own format holds less takes its colour as that format
    // would: 2:10:10:10 unsigned normalised [0, 1], 7e3 [0, 31.875], 16:16:16:16 fixed [-32, 32].
    const uint clamped = xenos_constants.color_clamp;
    o_color0 = xenos_held(x_c0 * xenos_constants.color_scale[0], clamped);
    o_color1 = xenos_held(x_c1 * xenos_constants.color_scale[1], clamped >> 1);
    o_color2 = xenos_held(x_c2 * xenos_constants.color_scale[2], clamped >> 2);
    o_color3 = xenos_held(x_c3 * xenos_constants.color_scale[3], clamped >> 3);
#ifdef XENOS_DEPTH
#ifdef XENOS_ROUNDED
    gl_FragDepth = xenos_rounded(clamp(x_depth.x, 0.0, 1.0), (test & 16u) != 0u);
#else
    gl_FragDepth = clamp(x_depth.x, 0.0, 1.0);
#endif
#endif
}
