// Stands in for libhardware.so, which apps cannot load: no HAL module (Mesa's u_gralloc then uses its own).
#include <errno.h>
int hw_get_module(const char *id, const void **module) {
    (void)id;
    if (module) *module = 0;
    return -ENOENT;
}
