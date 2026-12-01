#pragma once
#include "el1_host.h"
#include "helpers/host_memory/services.h"
#include <cstdio>

namespace el1 {
inline constexpr bool default_execution_el1 =
#if defined(__APPLE__) || defined(EMUSYNE_HAS_WHP) || defined(EMUSYNE_HAS_KVM)
    true;
#else
    false;
#endif

inline constexpr const char *unavailable_reason =
#if defined(EMUSYNE_HAS_WHP)
    "The Windows Hypervisor Platform is not running.\n\n"
    "Turn on Windows Hypervisor Platform in Windows Features (Turn Windows features on or off), "
    "make sure virtualization (Intel VT-x or AMD-V/SVM) is enabled in the PC's firmware settings, "
    "then restart Windows.";
#elif defined(EMUSYNE_HAS_KVM)
    "KVM is not available (/dev/kvm).\n\n"
    "Enable virtualization (AMD-V/SVM or Intel VT-x) in the PC's firmware settings, make sure the kvm_amd "
    "or kvm_intel module is loaded, and give this user read and write access to /dev/kvm (usually through "
    "the kvm group). The resident host also needs Linux 5.9 or later (user-space FSGSBASE).";
#elif defined(_WIN32)
    "This build of emusyne was made without Windows Hypervisor Platform support, so it cannot run the PC or "
    "the Xbox.\n\n"
    "Build it again with llvm-mingw, as the Building on Windows page of the emusyne wiki describes. CMake's "
    "configure step says whether it found the Windows Hypervisor Platform.";
#else
    "EL1 execution is required but unavailable in this build. "
    "Legacy process execution requires an explicit --legacy override.";
#endif

inline constexpr bool x86_machines_unavailable =
#if defined(_WIN32) && !defined(EMUSYNE_HAS_WHP)
    true;
#else
    false;
#endif

inline constexpr bool dc_resident_ready =
#if defined(__APPLE__)
    true;
#else
    false;
#endif

inline bool default_resident() { return host_capabilities().resident; }
// The Dreamcast's and the Xbox 360's resident adapters are AArch64 ones.
inline bool dreamcast_resident() {
    const auto &host = host_capabilities();
    return host.resident && host.isa == host_memory::instruction_set::aarch64;
}
inline bool x86_machines_cannot_run() {
    const auto &host = host_capabilities();
    return !host.resident && !host.process_mapping;
}

inline bool allow_execution_mode(bool legacy) {
    if (!legacy && !available()) {
        std::fprintf(stderr, "%s\n", unavailable_reason);
        return false;
    }
    return true;
}
} // namespace el1
