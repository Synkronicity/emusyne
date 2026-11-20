#include "x86.h"
#include "emusyne_build_config.h"
#include "x86_internal.h"
#include "native/mir/cold_exit_sharing.h"
#include "native/native_jit.h"
#include "native/common/recovery_exception.h"

namespace X86 {

#if EMUSYNE_HAS_X86(v80686_p2)
template struct core<v80686_p2>;
#endif

} // namespace X86
