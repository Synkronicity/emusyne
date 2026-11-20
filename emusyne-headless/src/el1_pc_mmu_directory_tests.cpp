// Exercise the complete PC page-directory snapshot and retained-context comparison.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {
constexpr u32 directory = 0x1000;
constexpr u32 alias = 0x00402000, alias_physical = 0x5000;

void put_pde(PC::core &pc, u32 index, u32 value) {
    std::memcpy(pc.ram_at(directory + index * 4), &value, sizeof(value));
}

int payload(void *arg) {
    auto &pc = *static_cast<PC::core *>(arg);
    std::array<u32, 1024> expected{}, observed{};
    expected[0] = 0x13579000;
    expected[1] = 0x2007;
    expected[5] = 0x3007;
    expected[511] = 0xB007;
    expected[512] = 0xC000;
    expected[1023] = 0xD000;
    for (u32 n = 0; n < expected.size(); ++n) put_pde(pc, n, expected[n]);
    pc.cpu.visit([](auto &cpu) {
        cpu.regs.CR0 = 0x80000001;
        cpu.regs.CR3 = directory;
        cpu.regs.CR4 = 0;
    });
    const auto snapshot = [&](u64 &key) {
        return pc.cpu.visit([&](auto &cpu) {
            return cpu.host_mmu_context_snapshot(key, observed.data());
        });
    };
    u64 key{};
    const u64 view = pc.cpu.visit([](auto &cpu) {
        return u64(cpu.host_mmu_access_key()) << 48;
    });
    if (!snapshot(key) || observed != expected ||
        key != (((u64{1} << 32) | 0x2000u) ^ view)) return 1;

    // Force the original bus-peek fallback on the same RAM-backed directory.
    pc.cpu.visit([&](auto &cpu) { cpu.set_fast_ram(pc.ram_at(0), 0); });
    const u64 fast_key = key;
    const bool fallback_ok = snapshot(key) && key == fast_key && observed == expected;
    pc.refresh_fast_ram();
    if (!fallback_ok) return 2;

    // A directory without private PDEs retains every dword and uses the CR3 key.
    for (u32 n : {1u, 5u, 511u}) {
        expected[n] = 0;
        put_pde(pc, n, 0);
    }
    if (!snapshot(key) || observed != expected ||
        key != ((0xFFFF000000000000ull | directory) ^ view)) return 3;
    expected[1] = 0x2007;
    expected[5] = 0x3007;
    put_pde(pc, 1, expected[1]);
    put_pde(pc, 5, expected[5]);

    X86::host_mmu::flush();
    const auto alias_present = [&] {
        const u8 *flags = X86::host_mmu::mapping_flags();
        return flags && (flags[alias >> 12] & 1u);
    };
    if (!X86::host_mmu::map_page(alias, alias_physical, false) || !alias_present())
        return 4;
    const auto token = [&] {
        return pc.cpu.visit([](auto &cpu) { return cpu.host_mmu_context_token; });
    };
    const u32 initial = token();
    if (!initial) return 5;
    X86::host_mmu::flush();
    if (token() != initial || !alias_present()) return 6; // exact directory equality

    put_pde(pc, 5, 0x303F); // ordinary PDE A/PWT/PCD differ; mapping does not
    X86::host_mmu::flush();
    if (token() != initial || !alias_present()) return 7;
    put_pde(pc, 5, 0x3007);
    X86::host_mmu::flush();
    if (token() != initial || !alias_present()) return 8;

    // A protected directory can be written back with identical bytes. At CR3 only aliases whose
    // recorded walk went through a written table retire (retire_mutated_tables); this alias's walk
    // used its leaf table, and the unchanged directory snapshot proves every PDE equal, so the
    // alias survives. The context token still advances: native links key on it, and a written
    // table may hold a code translation which no alias records.
    if (!X86::host_mmu::track_page_table(directory) ||
        !X86::host_mmu::page_table_write_fault(directory)) return 9;
    X86::host_mmu::flush();
    const u32 after_mutation = token();
    if (!after_mutation || after_mutation == initial || !alias_present()) return 10;
    if (!X86::host_mmu::map_page(alias, alias_physical, false) || !alias_present())
        return 11;

    put_pde(pc, 5, 0x3005); // writable mapping bit changed
    X86::host_mmu::flush();
    const u32 changed = token();
    if (!changed || changed == after_mutation || alias_present()) return 12;

    pc.cpu.visit([](auto &cpu) { cpu.regs.CR4 = 0x10; });
    put_pde(pc, 5, 0x00800087); // PSE leaf with A/D initially clear
    X86::host_mmu::flush();
    const u32 pse = token();
    if (!pse || pse == changed) return 13;
    X86::host_mmu::flush();
    if (token() != pse) return 14;
    put_pde(pc, 5, 0x008000A7); // large-page A is mapping-sensitive
    X86::host_mmu::flush();
    if (token() == pse) return 15;

    const u32 before_view = token();
    pc.cpu.visit([](auto &cpu) { cpu.regs.CR0 |= 0x10000; }); // supervisor WP view
    X86::host_mmu::flush();
    if (!token() || token() == before_view) return 16;

    pc.cpu.visit([](auto &cpu) { cpu.regs.CR0 = 0; });
    if (!snapshot(key) || key != 0x8003000000000000ull) return 17;
    for (u32 pde : observed) if (pde) return 18;
    return 0;
}

int run() {
    system_config config{};
    config.pc_execution.native = true;
    config.pc_execution.asynchronous = false;
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios = 1;
    config.pc_ram_mb = 16;
    config.pc_cpu_mhz = 200;
    auto *pc = new PC::core(config);
    pc->reset();
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 19;
    int result = el1::enter(payload, pc);
    if (!el1::shutdown()) result = 20;
    el1::remove_pc_memory();
    delete pc;
    std::printf("EL1 MMU directory result=%d %s\n", result, result ? "FAIL" : "PASS");
    return result;
}
}

int main() {
    if (!el1::prepare_pc_memory()) return 21;
    int result = 1;
    std::thread worker([&] { result = run(); });
    worker.join();
    return result;
}
