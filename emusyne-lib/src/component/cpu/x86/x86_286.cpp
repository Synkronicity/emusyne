#include "emusyne_build_config.h"

#if EMUSYNE_HAS_X86(v80286)
#include "x86_core.inc"

namespace X86 {
template struct core<v80286>;
} // namespace X86
#endif
