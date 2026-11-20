// C23 roundevenf compatibility for MinGW's CRT. Clang lowers __builtin_roundevenf to this
// symbol on baseline x86-64 without SSE4.1.
#include <float.h>
#include <stdint.h>
#include <string.h>

_Static_assert(sizeof(float) == sizeof(uint32_t) && FLT_RADIX == 2 &&
               FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "roundevenf requires IEEE binary32");

float roundevenf(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & UINT32_C(0x80000000);
    uint32_t magnitude = bits & UINT32_C(0x7fffffff);
    const uint32_t exponent = magnitude >> 23;
    if (exponent >= 150) {
        // Large finite binary32 values are integral. Addition quiets signaling
        // NaNs using the host FP behavior; infinities pass through unchanged.
        return magnitude > UINT32_C(0x7f800000) ? value + value : value;
    }
    if (exponent < 127) {
        // Exactly +/-0.5 ties to signed zero; larger magnitudes round to +/-1.
        magnitude = magnitude > UINT32_C(0x3f000000) ? UINT32_C(0x3f800000) : 0;
    } else {
        const uint32_t unit = UINT32_C(1) << (150 - exponent);
        const uint32_t fraction = magnitude & (unit - 1);
        magnitude &= ~(unit - 1);
        if (fraction > unit / 2 || (fraction == unit / 2 && (magnitude & unit)))
            magnitude += unit;
    }
    bits = sign | magnitude;
    memcpy(&value, &bits, sizeof(value));
    return value;
}
