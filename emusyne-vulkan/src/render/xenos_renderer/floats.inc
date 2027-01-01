// Xenos's 20e4 depth (D24FS8; Xenia's notes give [0, 2)): a 4-bit exponent biased by 15 and a 20-bit
// mantissa, 0 the denormals (the mantissa times 2^-34). Rounded to nearest even.
u32 float_to_20e4(float f) {
    if (!(f > 0.0f)) return 0;
    if (f >= 2.0f) return 0xffffff;
    int e = 0;
    const double m = std::frexp(static_cast<double>(f), &e); // f = m 2^e, m in [0.5, 1)
    int exponent = e - 1 + 15;
    if (exponent <= 0) return static_cast<u32>(std::nearbyint(std::ldexp(static_cast<double>(f), 34)));
    u32 mantissa = static_cast<u32>(std::nearbyint((2.0 * m - 1.0) * 1048576.0));
    if (mantissa == 1u << 20) mantissa = 0, ++exponent;
    if (exponent > 15) return 0xffffff;
    return static_cast<u32>(exponent) << 20 | mantissa;
}
float half_to_float(u16 h) {
    const u32 e = (h >> 10) & 0x1f, m = h & 0x3ff;
    const float v = e == 31 ? (m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                    : e     ? std::ldexp(1.0f + static_cast<float>(m) / 1024.0f, static_cast<int>(e) - 15)
                            : std::ldexp(static_cast<float>(m), -24);
    return (h & 0x8000) ? -v : v;
}
// To a half float, rounded to nearest even; past the largest half, infinity.
u32 float_to_half(float f) {
    const u32 b = std::bit_cast<u32>(f), sign = (b >> 16) & 0x8000;
    const i32 e = static_cast<i32>((b >> 23) & 0xff) - 127 + 15;
    u32 m = b & 0x7fffff;
    if (((b >> 23) & 0xff) == 0xff) return sign | 0x7c00 | (m ? 0x200 : 0);
    if (e >= 31) return sign | 0x7c00;
    if (e <= 0) {
        if (e < -10) return sign;
        m |= 0x800000;
        const u32 shift = static_cast<u32>(14 - e), half = 1u << (shift - 1);
        u32 h = m >> shift;
        const u32 rest = m & ((1u << shift) - 1);
        if (rest > half || (rest == half && (h & 1))) ++h;
        return sign | h;
    }
    u32 h = static_cast<u32>(e) << 10 | m >> 13;
    const u32 rest = m & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) ++h;
    return sign | h;
}
// Xenos's 7e3 (2:10:10:10 float targets; Xenia's notes give [0, 32)): a 3-bit exponent biased by 3
// and a 7-bit mantissa, 0 the denormals (the mantissa times 2^-9).
float from_7e3(u32 v) {
    const u32 e = (v >> 7) & 7, m = v & 0x7f;
    return e ? std::ldexp(1.0f + static_cast<float>(m) / 128.0f, static_cast<int>(e) - 3) : std::ldexp(static_cast<float>(m), -9);
}
float from_20e4(u32 v) {
    const u32 e = (v >> 20) & 15, m = v & 0xfffff;
    return e ? std::ldexp(1.0f + static_cast<float>(m) / 1048576.0f, static_cast<int>(e) - 15) : std::ldexp(static_cast<float>(m), -34);
}
