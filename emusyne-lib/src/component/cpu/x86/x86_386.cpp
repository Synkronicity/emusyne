#include "emusyne_build_config.h"

#if EMUSYNE_HAS_X86(v80386)
#include "x86_core.inc"

namespace X86 {
template struct core<v80386>;
} // namespace X86
#endif
