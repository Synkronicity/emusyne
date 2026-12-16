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

static hv_ipa_t unmapped_at{};
static size_t unmapped_bytes{};
extern "C" hv_return_t hv_vm_unmap(hv_ipa_t ipa, size_t bytes) {
    unmapped_at = ipa;
    unmapped_bytes = bytes;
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
    check(!before_run() && map(nullptr, 0, 0, 0, 0, "uninitialized") != HV_SUCCESS,
          "initialization required even without diagnostics");
    check(begin() && begin(), "journal-free initialization is repeatable");
    check(before_run(), "initialized runtime is ready");
    const auto granule = size_t(getpagesize());
    void *host = mmap(nullptr, granule, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
    check(host != MAP_FAILED, "ordinary host backing");
    bool rejected = true;
    check(map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "test-map", &rejected) == HV_SUCCESS &&
          !rejected && map_calls == 1, "validated mapping works without journal");
    check(map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "duplicate") == HV_SUCCESS &&
          map_calls == 1, "duplicate mapping remains cached");
    check(map(host, no_address, 0x2000001, granule, HV_MEMORY_READ, "misaligned", &rejected) != HV_SUCCESS &&
          rejected, "alignment policy remains enforced");
    check(map(host, no_address, 0x2000000, granule, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC,
              "unowned-code") != HV_SUCCESS, "code ownership policy remains enforced");
    check(map(host, no_address, 0x3000000, granule, HV_MEMORY_WRITE, "unreadable") != HV_SUCCESS,
          "permission policy remains enforced");
    // Process memory is known by its own address, wherever it is in the VM.
    auto *memory = static_cast<unsigned char *>(mmap(nullptr, 4 * granule, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    const auto address = reinterpret_cast<uint64_t>(memory);
    constexpr uint64_t place = 0x5000000;
    check(map(memory, address, place, 4 * granule, HV_MEMORY_READ | HV_MEMORY_WRITE, "process") == HV_SUCCESS && map_calls == 2,
          "process memory at a place of its own");
    check(bound(address + granule, granule, HV_MEMORY_WRITE) && !bound(place, granule, HV_MEMORY_READ) &&
          shared_process_range(address, 4 * granule, true), "found by its process address only");
    check(unmap_process_memory(address + granule, granule) == granule && unmapped_at == place + granule &&
          unmapped_bytes == granule, "a page that leaves the process leaves its place");
    check(!bound(address + granule, granule, HV_MEMORY_READ) && !shared_process_range(address, 2 * granule, false) &&
          shared_process_range(address + 2 * granule, 2 * granule, true) && bound(address, granule, HV_MEMORY_READ),
          "its neighbors stay");
    check(unmap_process_memory(address + 2 * granule, 2 * granule) == 2 * granule && unmapped_at == place + 2 * granule,
          "the rest is still at its place");
    check(map(memory, address, place + 4 * granule, granule, HV_MEMORY_READ, "process-copy") == HV_SUCCESS &&
          unmap_process_memory(address, granule) == 2 * granule, "every view of it goes");
    munmap(memory, 4 * granule);
    mprotect(host, granule, PROT_NONE);
    check(map(host, no_address, 0x4000000, granule, HV_MEMORY_READ, "missing-backing") != HV_SUCCESS,
          "live backing policy remains enforced");
    check(before_run() && map_calls == 3,
          "no journal creation, writes or syncs on normal paths");
    munmap(host, granule);
    std::printf("EL1 mapping validation: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
