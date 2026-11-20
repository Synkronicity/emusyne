// Exercise publication lifetimes through the production EL1 mapping backend.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <string>

namespace {
int payload(void *arg) {
    auto &pc = *static_cast<PC::core *>(arg);
    void *fallback = pc.cpu.visit([](auto &cpu) -> void * {
        return cpu.native_host_dispatch_fallback;
    });
    if (!fallback) return 1;
    static u8 entries[4], validators[4];
    constexpr u32 physical = 0x10000, suffix = 0x12;
    // No target or suffix is present when BEGIN arrives. A publication made
    // while that page is writable must stay at fallback; each ending phase
    // must release the quarantine so a later publication can be installed.
    constexpr u32 empty_physical = 0x30000, empty_offset = 0x140;
    void *empty_base = nullptr;
    const auto publish_empty = [&](void *entry) {
        void *base = X86::host_mmu::host_dispatch_publish(
            0, empty_physical + empty_offset, empty_physical + empty_offset,
            entry, fallback);
        if (!empty_base) empty_base = base;
        return base && base == empty_base;
    };
    const auto empty_slot = [&] {
        return __atomic_load_n(
            &static_cast<void **>(empty_base)[empty_physical + empty_offset],
            __ATOMIC_ACQUIRE);
    };
    for (u8 ending : {X86::HOST_DISPATCH_CODE_WRITE_CANCEL,
                      X86::HOST_DISPATCH_CODE_WRITE_COMMIT,
                      X86::HOST_DISPATCH_CODE_WRITE_REARM}) {
        X86::host_mmu::host_dispatch_code_write(empty_physical + empty_offset, 1, 1,
                                             X86::HOST_DISPATCH_CODE_WRITE_BEGIN);
        if (!publish_empty(&entries[0]) || empty_slot() != fallback) return 33;
        X86::host_mmu::host_dispatch_code_write(empty_physical + empty_offset, 1, 2, ending);
        if (!publish_empty(&entries[0]) || empty_slot() != &entries[0]) return 34;
        if (!publish_empty(fallback) || empty_slot() != fallback) return 35;
    }
    // First pass uses the shared physical page; the second forces a private
    // alias page and retains a dependency on a separate physical source page.
    for (const bool alias : {false, true}) {
        const u32 linear = alias ? 0x20000 : physical;
        X86::host_dispatch_validation_chain chains[4];
        u32 versions[4] = {6, 6, 6, 6};
        u8 rearms[4]{};
        void *base = nullptr;
        const auto publish = [&](u32 n) {
            const X86::host_mmu::dispatch_source_span source{suffix, suffix, 16, 32};
            void *result = X86::host_mmu::host_dispatch_publish_sources(
                0, linear + 0x100 + n * 0x40, physical + 0x100 + n * 0x40,
                &entries[n], fallback, n % 2 ? &validators[n] : nullptr,
                0x20, &versions[n], &rearms[n], &source,
                alias && n % 2 ? 1 : 0, &chains[n]);
            if (!base) base = result;
            return result && result == base;
        };
        const auto load = [&](u32 n) {
            return __atomic_load_n(&static_cast<void **>(base)[linear + 0x100 + n * 0x40],
                                   __ATOMIC_ACQUIRE);
        };
        for (u32 n = 0; n < 4; ++n)
            if (!publish(n) || load(n) != &entries[n] || !chains[n].first) return 2;
        auto *proof1 = chains[1].first;
        auto *proof3 = chains[3].first;
        X86::host_mmu::host_dispatch_code_write(physical, 0, 6, X86::HOST_DISPATCH_CODE_WRITE_BEGIN);
        for (u32 n = 0; n < 4; ++n) if (load(n) != fallback) return 3;
        X86::host_mmu::host_dispatch_code_write(physical, 0, 7, X86::HOST_DISPATCH_CODE_WRITE_CANCEL);
        for (u32 n = 0; n < 4; ++n)
            if (load(n) != &entries[n] || versions[n] != 7 || rearms[n]) return 4;
        // Drop alternating entries with no validator. The retained validators
        // must keep their original proof objects, chain links, and suffix index.
        for (u32 n : {0u, 2u}) {
            X86::host_mmu::host_dispatch_code_write(physical + 0x100 + n * 0x40, 1, 8,
                                                X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
            if (load(n) != fallback || chains[n].first) return 5;
        }
        if (chains[1].first != proof1 || chains[3].first != proof3 ||
            proof1->next || proof3->next || load(1) != &entries[1] ||
            load(3) != &entries[3] || versions[1] != 8 || versions[3] != 8) return 6;
        X86::host_mmu::host_dispatch_code_write(physical, 0, 8, X86::HOST_DISPATCH_CODE_WRITE_BEGIN);
        if (load(1) != fallback || load(3) != fallback) return 7;
        X86::host_mmu::host_dispatch_code_write(physical + 0x140, 1, 9,
                                            X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
        if (load(1) != &validators[1] || load(3) != &validators[3] ||
            !proof1->primary_invalid || proof3->primary_invalid ||
            !rearms[1] || !rearms[3] || versions[1] != 8 || versions[3] != 9) return 8;
        X86::host_mmu::host_dispatch_code_write(physical, 0, 9, X86::HOST_DISPATCH_CODE_WRITE_REARM);
        if (!proof1->primary_invalid || !proof3->primary_invalid ||
            load(1) != &validators[1] || load(3) != &validators[3]) return 9;
        if (!publish(1) || !publish(3) || chains[1].first != proof1 ||
            chains[3].first != proof3 || proof1->primary_invalid ||
            proof3->primary_invalid || load(1) != &entries[1] || load(3) != &entries[3]) return 10;
        if (alias) {
            X86::host_mmu::host_dispatch_code_write(suffix << 12, 1, 10,
                                                X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
            if (load(1) != &entries[1] || load(3) != &entries[3]) return 11;
            X86::host_mmu::host_dispatch_code_write((suffix << 12) + 16, 1, 11,
                                                X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
            if (!proof1->suffix_invalid || !proof3->suffix_invalid ||
                load(1) != &validators[1] || load(3) != &validators[3]) return 12;
        }
        X86::host_mmu::host_dispatch_invalidate(physical >> 12);
        if (chains[1].first || chains[3].first || load(1) != fallback || load(3) != fallback)
            return 13;
        // This must find no stale dependency after publication teardown.
        X86::host_mmu::host_dispatch_code_write((suffix << 12) + 16, 1, 12,
                                            X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
        if (load(1) != fallback || load(3) != fallback) return 14;
    }
    // A physical page can retain its canonical target while its last private alias is removed.
    // Revoke and recreate that alias to cover the empty -> live directory transition again.
    constexpr u32 alias_linear = 0x20000, offset = 0x280;
    const auto publish_direct = [&](u32 linear, void *entry) {
        return X86::host_mmu::host_dispatch_publish(0, linear + offset,
                                                   physical + offset, entry, fallback);
    };
    const auto load_direct = [&](void *base, u32 linear) {
        return __atomic_load_n(&static_cast<void **>(base)[linear + offset], __ATOMIC_ACQUIRE);
    };
    void *canonical_base = publish_direct(physical, &entries[0]);
    void *alias_base = publish_direct(alias_linear, &entries[1]);
    if (!canonical_base || !alias_base ||
        load_direct(canonical_base, physical) != &entries[0] ||
        load_direct(alias_base, alias_linear) != &entries[1]) return 15;
    X86::host_mmu::host_dispatch_code_write(physical, 0, 13, X86::HOST_DISPATCH_CODE_WRITE_BEGIN);
    if (load_direct(canonical_base, physical) != fallback ||
        load_direct(alias_base, alias_linear) != fallback) return 16;
    X86::host_mmu::host_dispatch_code_write(physical, 0, 14, X86::HOST_DISPATCH_CODE_WRITE_CANCEL);
    if (load_direct(canonical_base, physical) != &entries[0] ||
        load_direct(alias_base, alias_linear) != &entries[1]) return 17;

    if (publish_direct(alias_linear, fallback) != alias_base ||
        load_direct(alias_base, alias_linear) != fallback) return 18;
    X86::host_mmu::host_dispatch_code_write(physical + offset, 1, 15,
                                         X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
    if (load_direct(canonical_base, physical) != fallback ||
        load_direct(alias_base, alias_linear) != fallback) return 19;
    if (publish_direct(alias_linear, &entries[1]) != alias_base) return 25;
    X86::host_mmu::invalidate(alias_linear);
    alias_base = publish_direct(alias_linear, &entries[1]);
    if (!alias_base || load_direct(alias_base, alias_linear) != &entries[1]) return 26;
    X86::host_mmu::host_dispatch_code_write(physical + offset, 1, 16,
                                         X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
    if (load_direct(alias_base, alias_linear) != fallback) return 27;

    if (publish_direct(alias_linear, &entries[1]) != alias_base) return 30;
    X86::host_mmu::flush_all();
    alias_base = publish_direct(alias_linear, &entries[1]);
    if (!alias_base || load_direct(alias_base, alias_linear) != &entries[1]) return 31;
    X86::host_mmu::host_dispatch_code_write(physical + offset, 1, 17,
                                         X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
    if (load_direct(alias_base, alias_linear) != fallback) return 32;

    X86::host_mmu::host_dispatch_reset();
    canonical_base = publish_direct(physical, &entries[0]);
    alias_base = publish_direct(alias_linear, &entries[1]);
    if (!canonical_base || !alias_base ||
        load_direct(canonical_base, physical) != &entries[0] ||
        load_direct(alias_base, alias_linear) != &entries[1]) return 28;
    X86::host_mmu::host_dispatch_code_write(physical + offset, 1, 18,
                                         X86::HOST_DISPATCH_CODE_WRITE_COMMIT);
    if (load_direct(canonical_base, physical) != fallback ||
        load_direct(alias_base, alias_linear) != fallback) return 29;
    return 0;
}

int run(bool dynamic) {
    system_config config{};
    if (dynamic) config.pc_realtime_clock = {100, 500};
    config.pc_execution.native = true;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;

    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 200;
    auto *pc = new PC::core(config);
    pc->reset();
    // Default CFG uses target throughput even while a governor varies the live
    // clock. Reconfiguration must not silently change the compiled owner policy.
    const u64 target_hz = pc->clock.dynamic_cpu ? pc->clock.dynamic_max_hz : pc->clock.cpu_hz;
    const auto policy = pc->cpu.visit([](auto &cpu) { return cpu.native_policy_debug().text; });
    if (policy.find("target-hz=" + std::to_string(target_hz) + ",") == std::string::npos ||
        policy.find("shared CFG = on") == std::string::npos ||
        // Configured P5/P6 owners are bounded to 256 instructions.
        policy.find("instructions=256,") == std::string::npos) return 23;
    if (pc->clock.dynamic_cpu) {
        const u64 original_hz = pc->clock.cpu_hz;
        for (u64 hz : {pc->clock.dynamic_min_hz, pc->clock.dynamic_max_hz}) {
            pc->clock.set_effective_cpu_hz(hz);
            if (pc->cpu.visit([](auto &cpu) { return cpu.native_policy_debug().text; }) != policy)
                return 24;
        }
        pc->clock.set_effective_cpu_hz(original_hz);
    }
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 20;
    int result = el1::enter(payload, pc);
    if (!el1::shutdown()) result = 21;
    el1::remove_pc_memory();
    delete pc;
    std::printf("EL1 dispatch lifetime result=%d %s\n", result, result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    const bool dynamic = argc == 2 && std::string(argv[1]) == "--dynamic";
    if (argc != 1 && !dynamic) return 2;
    if (!el1::prepare_pc_memory()) return 22;
    int result = 1;
    std::thread worker([&] { result = run(dynamic); });
    worker.join();
    return result;
}
