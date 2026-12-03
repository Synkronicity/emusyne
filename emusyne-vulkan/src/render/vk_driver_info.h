#pragma once
#include <cstdio>
#include <cstring>

// Qualcomm's Vulkan driver names its shader compiler in driverInfo ("... Compiler Version: E031.41.03.64"):
// E031.41 is 3141. 0 when the text names none.
inline unsigned qualcomm_compiler_version(const char *driver_info) {
    unsigned major = 0, minor = 0;
    const char *compiler = driver_info ? std::strstr(driver_info, "Compiler Version: E") : nullptr;
    if (!compiler || std::sscanf(compiler, "Compiler Version: E%u.%u", &major, &minor) != 2) return 0;
    return major * 100 + minor;
}

// E031.41 (an Adreno 740 phone's, 11/28/25) crashes building some specialized pipelines; E031.50 builds them.
constexpr unsigned qualcomm_compiler_specializes = 3150;
