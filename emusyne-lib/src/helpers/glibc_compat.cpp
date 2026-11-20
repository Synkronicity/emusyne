// The math functions glibc versioned anew in 2.43 and 2.44 bind to their first versions, which
// every x86-64 glibc has.
#include <math.h> // defines __GLIBC__ (features.h)
#if defined(__x86_64__) && defined(__GLIBC__)
#define EMUSYNE_FIRST_VERSION(type, name, params, args)                       \
    type emusyne_first_##name params;                                        \
    __asm__(".symver emusyne_first_" #name ", " #name "@GLIBC_2.2.5");       \
    type __wrap_##name params { return emusyne_first_##name args; }
extern "C" {
EMUSYNE_FIRST_VERSION(double, cosh, (double x), (x))
EMUSYNE_FIRST_VERSION(double, sinh, (double x), (x))
EMUSYNE_FIRST_VERSION(float, acosf, (float x), (x))
EMUSYNE_FIRST_VERSION(float, atan2f, (float y, float x), (y, x))
EMUSYNE_FIRST_VERSION(float, sqrtf, (float x), (x))
EMUSYNE_FIRST_VERSION(float, log10f, (float x), (x))
}
#endif
