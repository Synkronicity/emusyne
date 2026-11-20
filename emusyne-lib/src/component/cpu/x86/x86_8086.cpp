#include "emusyne_build_config.h"

#if EMUSYNE_HAS_X86(v8086)
#include "x86_core.inc"

namespace X86 {
template struct core<v8086>;
} // namespace X86
#endif
