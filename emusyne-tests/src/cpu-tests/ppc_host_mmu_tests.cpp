// The PowerPC binding of the host memory layer: a physical page revoked leaves every context's window, the one set up
// with the layer too (it had no alias lists until 2026-12-15, and kept its mappings: once the contexts ran out it was
// reused for a guest thread's key, whose stores then went past a page taken from the CPU). The mappings go to a stand-in
// for the resident host that records them: nothing is mapped, no VM.
#include <cstdio>
#include <map>
#if !defined(_WIN32)
#include <sys/mman.h>
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"

namespace {
void *reserve(size_t bytes) { return mmap(nullptr, bytes, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0); }

std::map<uintptr_t, u64> live; // window page -> the file offset it shows
int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) ++failures;
    std::printf("%s: %s\n", ok ? "pass" : "FAIL", what);
}

host_memory::mapping_backend recorder() {
    host_memory::mapping_backend b;
    b.backing = [](void *, int32_t, uint64_t, void *, size_t) { return true; };
    b.window = [](void *, void *, size_t) { return true; };
    b.map = [](void *, void *address, size_t bytes, int32_t, int32_t, int32_t fd, uint64_t offset) -> void * {
        if (fd < 0) return address ? address : reserve(bytes); // a new context's window
        for (size_t n = 0; n < bytes; n += 4096) live[reinterpret_cast<uintptr_t>(address) + n] = offset + n;
        return address;
    };
    b.protect = [](void *, void *, size_t, int32_t) -> int32_t { return 0; };
    b.unmap = [](void *, void *address, size_t bytes) -> int32_t {
        const auto at = reinterpret_cast<uintptr_t>(address);
        live.erase(live.lower_bound(at), live.lower_bound(at + bytes));
        return 0;
    };
    return b;
}

size_t showing(u64 physical) {
    size_t n = 0;
    for (const auto &[at, offset] : live) n += offset == physical;
    return n;
}
} // namespace

int main() {
    using namespace PPC::host_mmu;
    constexpr u32 RAM = 16u << 20, A = 0x5000, B = 0x6000;
    u8 *ram = nullptr;
    // As the resident hosts do: the windows only reserved, whatever the process's own page size.
    prepare_resident_layout(&reserve);
    if (!setup(client{}, nullptr, RAM, &ram) || !install_mapping_backend(recorder())) {
        std::printf("FAIL: the layer could not be set up\n");
        return 1;
    }
    u8 *const first = window();
    check(map_page(0x10000, A, true) && map_page(0x20000, A, true) && map_page(0x11000, B, true) && showing(A) == 2,
          "the first context maps a page at two addresses, and another page");
    revoke_physical_range(A, A + 0x1000);
    check(showing(A) == 0, "revoked: gone from the first context, at both addresses");
    check(showing(B) == 1, "the other page stays");
    check(map_page(0x10000, A, true) && showing(A) == 1, "mapped again");
    revoke_physical_range(A, A + 0x1000);
    check(showing(A) == 0, "revoked again");

    // Keys until the first context is reused for one: a page mapped in each, then revoked from all.
    bool reused = false;
    for (u64 key = 1; key <= 64 && !reused; ++key) {
        if (!select_context(key) || !window()) break;
        reused = window() == first;
        map_page(0x30000, A, true);
    }
    check(reused, "the first context reused for another key once the contexts run out");
    check(showing(A) > 1, "the page mapped in several contexts");
    revoke_physical_range(A, A + 0x1000);
    check(showing(A) == 0, "revoked: gone from every context, the reused first one too");
    teardown();
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
#else
int main() { return 0; } // the resident host there brings its own reservations
#endif
