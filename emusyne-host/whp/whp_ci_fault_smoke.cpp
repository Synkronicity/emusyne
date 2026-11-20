#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "component/cpu/x86/ci/fault_map.h"
#include "component/cpu/x86/ci/fault_map.inc"

namespace {
constexpr uint64_t alias = 0x800000000ull;
struct shared {
    alignas(4096) unsigned char backing[8192];
    uint64_t cpu{}, cell{};
    unsigned width{}, kind{}, faults{}, checks{};
    bool writing{}, bad{};
};
bool fault(void *opaque, whp::fault_context &context) {
    auto &s = *static_cast<shared *>(opaque);
    X86::ci_fault::identity recovered{};
    bool ok = context.address == alias + 4096 &&
        X86::ci_fault::lookup(context.pc, context.gpr.data(), recovered) &&
        recovered.cpu == reinterpret_cast<uintptr_t>(&s.cpu) &&
        recovered.cell == reinterpret_cast<uintptr_t>(&s.cell) &&
        recovered.dynamic_cycles == (s.kind == 1) &&
        recovered.cycles == (s.kind == 1 ? 137u : 0u) &&
        recovered.fixed_cycles == (s.kind == 2 ? 10u : 0u);
    X86::ci_fault::identity unknown{};
    ok &= !X86::ci_fault::lookup(context.pc + 1, context.gpr.data(), unknown);
    // A cross-page x86 store must not commit its first byte before the #PF.
    if (s.writing && s.width > 1) ok &= s.backing[4095] == 0xcd;
    if (!ok) { s.bad = true; return false; }
    ++s.faults;
    return whp::map_memory(alias + 4096, s.backing + 4096, 4096, true);
}

template<typename T, unsigned Kind> int exercise(void *opaque) {
    auto &s = *static_cast<shared *>(opaque);
    const auto offset = sizeof(T) == 1 ? 4096 : 4095;
    auto *address = reinterpret_cast<void *>(alias + offset);
    const T expected = static_cast<T>(0x8877665544332211ull);
    for (bool write : {false, true}) {
        s.width = sizeof(T); s.kind = Kind; s.writing = write;
        std::memset(s.backing, 0xcd, sizeof(s.backing));
        if (!write) std::memcpy(s.backing + offset, &expected, sizeof(T));
        if (!whp::unmap_memory(alias, 8192) || !whp::map_memory(alias, s.backing, 4096, true)) return 1;
        const unsigned before = s.faults;
        if (write) {
            X86::ci_fault::store<T, Kind == 1, Kind == 2 ? 10 : 0>(&s.cpu, &s.cell, address, expected, 137);
            T actual{};
            std::memcpy(&actual, s.backing + offset, sizeof(actual));
            if (actual != expected) return 2;
        } else {
            const T actual = X86::ci_fault::load<T, Kind == 1, Kind == 2 ? 10 : 0>(&s.cpu, &s.cell, address, 137);
            if (actual != expected) return 3;
        }
        if (s.faults != before + 1 || s.bad) return 4;
        ++s.checks;
    }
    return 0;
}
}

int main() {
    X86::ci_fault::initialize();
    auto *s = static_cast<shared *>(VirtualAlloc(nullptr, 16384, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!s) return 1;
    bool pass = whp::initialize() && whp::add_runtime_modules() && whp::add_memory(s, 16384, true) && whp::set_fault_handler(s, fault);
    pass = pass && whp::add_object(const_cast<void *>(static_cast<const void *>(X86::ci_fault::table)),
                                  X86::ci_fault::table_size * sizeof(*X86::ci_fault::table), false);
    using entry = int (*)(void *);
    const entry cases[]{
        exercise<uint8_t,0>,exercise<uint16_t,0>,exercise<uint32_t,0>,exercise<uint64_t,0>,
        exercise<uint8_t,1>,exercise<uint16_t,1>,exercise<uint32_t,1>,exercise<uint64_t,1>,
        exercise<uint8_t,2>,exercise<uint16_t,2>,exercise<uint32_t,2>,exercise<uint64_t,2>};
    for (auto fn : cases) if (pass) {
        const int result = whp::enter(fn, s);
        if (result) { std::fprintf(stderr, "WHP CI raw-site result=%d width=%u kind=%u write=%u\n", result,s->width,s->kind,s->writing); pass=false; }
    }
    std::printf("WHP immutable CI sites: records=%zu checks=%u faults=%u bad=%u %s\n",
        X86::ci_fault::table_size,s->checks,s->faults,s->bad,pass ? "PASS" : "FAIL");
    const bool stopped = whp::shutdown();
    if (stopped) VirtualFree(s, 0, MEM_RELEASE);
    return pass && stopped ? 0 : 1;
}
