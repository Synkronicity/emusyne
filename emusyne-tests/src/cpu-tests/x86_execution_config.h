#pragma once
#include "component/cpu/x86/execution_config.h"

namespace x86_test {
// Fixture construction options. Each CPU receives a copy explicitly; production
// never reads this test-owned state or process environment.
inline X86::execution_config execution{};
// run_virtual_block reports retired instructions only in instrumented builds.
inline constexpr u32 expected_retirement(u32 value) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    return value;
#else
    return 0;
#endif
}
}
