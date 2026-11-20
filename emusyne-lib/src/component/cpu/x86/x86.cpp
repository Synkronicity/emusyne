#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>
#if defined(__APPLE__) || defined(__linux__)
#include <execinfo.h>
#include <unistd.h>
#endif
#include "helpers/int.h"

#include "x86.h"
#include "emusyne_build_config.h"
#include "native/common/report.h"
#include "x86_internal.h"
#include "ci/fault_map.inc"

namespace X86 {

const char *core_build_compiler() {
#if defined(__clang__)
    return "Clang " __clang_version__;
#elif defined(__GNUC__)
    return "GCC " __VERSION__;
#else
    return "unknown compiler";
#endif
}

const char *core_build_configuration() {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#define X86_BUILD_DIAGNOSTIC_SUFFIX ", PC lockstep diagnostics"
#else
#define X86_BUILD_DIAGNOSTIC_SUFFIX ""
#endif
#if defined(NDEBUG) && defined(__OPTIMIZE__)
    return "NDEBUG optimized" X86_BUILD_DIAGNOSTIC_SUFFIX;
#elif defined(NDEBUG)
    return "NDEBUG without __OPTIMIZE__" X86_BUILD_DIAGNOSTIC_SUFFIX;
#elif defined(__OPTIMIZE__)
    return "assertions enabled, optimized" X86_BUILD_DIAGNOSTIC_SUFFIX;
#else
    return "assertions enabled, unoptimized" X86_BUILD_DIAGNOSTIC_SUFFIX;
#endif
#undef X86_BUILD_DIAGNOSTIC_SUFFIX
}

#include "diagnostics/ci_profile_counters.inc"

} // namespace X86
