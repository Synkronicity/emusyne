// Offline mapping validation with no journal implementation or Hypervisor calls.
#include "el1_mapping_audit.h"
#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>

static unsigned checks{}, failures{}, map_calls{};
static void check(bool ok, const char *what) {
    ++checks;
    if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", what); }
}

extern "C" hv_return_t hv_vm_map(void *, hv_ipa_t, size_t, hv_memory_flags_t) {
    ++map_calls;
    return HV_SUCCESS;
}

namespace el1::code_memory {
bool contains(uintptr_t, size_t) { return false; }
}

namespace el1::identity_memory {
std::vector<span> intersections(uint64_t, size_t) { return {}; }
}

int main() {
    using namespace el1::mapping_audit;
    // Even an inherited environment variable cannot enable compiled-out I/O.
    setenv("EL1_MAPPING_JOURNAL", "journal-diagnostics-not-compiled", 1);
    check(!before_run() && map(nullptr, 0, 0, 0, "uninitialized") != HV_SUCCESS,
          "initialization required even without diagnostics");
    check(begin() && begin(), "journal-free initialization is repeatable");
    check(before_run(), "initialized runtime is ready");
    const auto granule = size_t(getpagesize());
    void *host = mmap(nullptr, granule, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
    check(host != MAP_FAILED, "ordinary host backing");
    bool rejected = true;
    check(map(host, 0x100000, granule, HV_MEMORY_READ, "test-map", &rejected) == HV_SUCCESS &&
          !rejected && map_calls == 1, "validated mapping works without journal");
    check(map(host, 0x100000, granule, HV_MEMORY_READ, "duplicate") == HV_SUCCESS &&
          map_calls == 1, "duplicate mapping remains cached");
    check(map(host, 0x200001, granule, HV_MEMORY_READ, "misaligned", &rejected) != HV_SUCCESS &&
          rejected, "alignment policy remains enforced");
    check(map(host, 0x200000, granule, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC,
              "unowned-code") != HV_SUCCESS, "code ownership policy remains enforced");
    check(map(host, 0x300000, granule, HV_MEMORY_WRITE, "unreadable") != HV_SUCCESS,
          "permission policy remains enforced");
    mprotect(host, granule, PROT_NONE);
    check(map(host, 0x400000, granule, HV_MEMORY_READ, "missing-backing") != HV_SUCCESS,
          "live backing policy remains enforced");
    check(before_run() && map_calls == 1,
          "no journal creation, writes or syncs on normal paths");
    munmap(host, granule);
    std::printf("EL1 mapping validation: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
