bool shader_usable(const std::shared_ptr<const shader> &s, const char *which, char *why, size_t why_size) {
    if (!s) {
        std::snprintf(why, why_size, "Xenos draw: no %s shader loaded", which);
        return false;
    }
    if (!s->parsed) {
        std::snprintf(why, why_size, "%s", s->refused);
        return false;
    }
    return true;
}

// The render target's own state both draws and resolves need modelled.
bool target_known(const render_command &c, char *why, size_t why_size) {
    if (((c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3) == 3) return fail(why, why_size, "an MSAA mode of 3", c.reg(CTX::RB_SURFACE_INFO));
    // Colour formats (Xenia's ColorRenderTargetFormat): 0 k_8_8_8_8, 5 k_16_16_16_16 (fixed point,
    // -32 to 32), 7 k_16_16_16_16_FLOAT, 0xE k_32_FLOAT; each target the command uses. 5 and 7 take 64
    // bits a pixel in EDRAM.
    for (u32 i = 0; i < 4; ++i) {
        if (!((c.color_targets() >> i) & 1)) continue;
        const u32 info = c.reg(CTX::color_info(i));
        const u32 f = (info >> 16) & 0xf;
        // 0xC (k_2_10_10_10_FLOAT_AS_16_16_16_16): 2:10:10:10 float as its base format, 32 bits a
        // pixel in EDRAM (Xenia's notes: not among the 64-bit formats).
        // 0xF (k_32_32_FLOAT): two 32-bit floats, 64 bits a pixel in EDRAM (Red Dead Redemption's).
        if (f != 0 && f != 1 && f != 2 && f != 3 && f != 4 && f != 5 && f != 6 && f != 7 && f != 0xc && f != 0xe && f != 0xf)
            return fail(why, why_size, "a render target format other than 8:8:8:8 (or gamma), 2:10:10:10 (unorm or float), 16:16 and 16:16:16:16 (fixed or float), 32-bit float and 32:32 float", info);
        // 4 (k_16_16, fixed point -32 to 32) and 6 (k_16_16_FLOAT): 32 bits a pixel in EDRAM, held as
        // the 16:16:16:16 targets are (half floats, four of them), blue and alpha unused.
        if (f == 4 || f == 6)
            report_unmodelled("xenos draw", "a 16:16 target: held as four floats (fixed point as 32-bit floats where the device can, float as halves; its EDRAM bits not the guest's where another "
                                            "format reads them)", info);
        // 1 (k_8_8_8_8_GAMMA): 8:8:8:8 in EDRAM, the pixel shader's red, green and blue gamma-encoded
        // as they are written (Xenos's piecewise-linear curve, xenos.frag's xenos_linear_to_gamma).
        if (f == 1)
            report_unmodelled("xenos draw", "an 8:8:8:8 gamma target: its colour gamma-encoded on the way in and blended so, "
                                            "where the chip may blend in linear (no source)", info);
        // 2 (k_2_10_10_10): unsigned normalised, 10 bits red, green and blue and 2 alpha, 32 bits a
        // pixel in EDRAM.
        if (f == 2)
            report_unmodelled("xenos draw", "a 2:10:10:10 target: the host's 10:10:10:2, rounded and clamped by the host's own unsigned "
                                            "normalised rules", info);
        // Each clamped to its range as the pixel shader writes it (xenos.frag's xenos_held), its values
        // finer than the chip's steps (not rounded to them; nor blending's results).
        if (f == 3 || f == 0xc)
            report_unmodelled("xenos draw", "a 2:10:10:10 float target (7e3 colour in [0, 32), 2-bit alpha): kept as half floats, "
                                            "clamped to its range as written, not rounded to its steps", info);
        if (f == 4 || f == 5)
            report_unmodelled("xenos draw", "a 16:16 or 16:16:16:16 fixed-point target (-32 to 32): kept as 32-bit floats (half floats "
                                            "where the device cannot), clamped to its range as written, not rounded to its steps", info);
        // The exponent bias (bits 20-25, signed): the pixel shader's colour into the target times
        // 2^bias, all four components, after the alpha test and before blending (Xenia's notes give the
        // scale; the components and the order are inferred).
        if ((info >> 20) & 0x3f)
            report_unmodelled("xenos draw", "a render target's exponent bias: the pixel shader's colour times 2^bias, all four "
                                            "components, after the alpha test and before blending (inferred)", info);
    }
    if (!(c.reg(CTX::RB_SURFACE_INFO) & 0x3fff)) return fail(why, why_size, "a render target of no pitch", c.reg(CTX::RB_SURFACE_INFO));
    return true;
}
