#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#pragma STDC FENV_ACCESS ON
float roundevenf(float);

static uint32_t bits(float v) {
    uint32_t b;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static float value(uint32_t b) {
    float v;
    memcpy(&v, &b, sizeof(v));
    return v;
}

int main(void) {
    const int original = fegetround();
    const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    const uint32_t directed[] = {
        0, 0x80000000, 1, 0x80000001, 0x007fffff, 0x00800000,
        0x3effffff, 0x3f000000, 0x3f000001, 0xbf000000, 0xbf000001,
        0x3fc00000, 0x40200000, 0x40600000, 0xbfc00000, 0xc0200000,
        0x4affffff, 0x4b000000, 0xcb000000, 0x7f7fffff,
        0x7f800000, 0xff800000, 0x7fc12345, 0x7f812345
    };
    uint32_t random = 0x12345678;
    unsigned checks = 0;
    for (unsigned n = 0; n < 100024; ++n) {
        random = random * 1664525u + 1013904223u;
        const float input = value(n < 24 ? directed[n] : random);
        fesetround(FE_TONEAREST);
        const float expected = nearbyintf(input);
        for (unsigned m = 0; m < 4; ++m) {
            fesetround(modes[m]);
            feclearexcept(FE_ALL_EXCEPT);
            feraiseexcept(FE_DIVBYZERO);
            const float actual = roundevenf(input);
            if ((!isnan(expected) && bits(actual) != bits(expected)) ||
                (isnan(expected) && !isnan(actual)) || fegetround() != modes[m] ||
                !(fetestexcept(FE_DIVBYZERO))) {
                printf("roundevenf failed: input=%08x expected=%08x actual=%08x mode=%u\n",
                       bits(input), bits(expected), bits(actual), m);
                fesetround(original);
                return 1;
            }
            ++checks;
        }
    }
    fesetround(original);
    printf("roundevenf: %u checks across four rounding modes PASS\n", checks);
    return 0;
}
