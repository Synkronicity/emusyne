// Directed limited-segment CI tests on the production EL1 memory backend.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

namespace X86 {
struct limited_cs_test_status {
    u32 candidates{}, direct{}, generic{};
    u32 deferred{};
    const void *owner_identity{};
    bool found{}, eligible{}, bound{}, generic_inc{}, generic_branch{};
};
template<variants V> struct x86_limited_cs_test_access {
    static limited_cs_test_status inspect(core<V> &cpu, u32 linear, bool current_mode = true) {
        limited_cs_test_status status{};
        for (const auto &[key, owner] : cpu.persistent_current) {
            if (!owner->valid || owner->start_linear != linear ||
                (current_mode && owner->mode != cpu.cached_block_mode()) ||
                !owner->extra_sources) continue;
            const auto &binding = *owner->extra_sources;
            status.found = true;
            status.owner_identity = owner;
            status.eligible = binding.limited_cs_eligible;
            status.bound = binding.limited_cs_bound;
            status.candidates = static_cast<u32>(binding.limited_cs_cells.size());
            for (u32 index = 0; index < owner->cells.size(); ++index) {
                if (!owner->instruction_slot(index)) continue;
                const auto &cell = owner->cells[index];
                status.deferred += cell.exec == &core<V>::cached_deferred_fetch;
                if (index == 0 && cell.opcode == 0x43) {
                    typename core<V>::decoded_cell_build build{};
                    static_cast<typename core<V>::decoded_cell &>(build) = cell;
                    status.generic_inc = cell.exec == cpu.resolve_generic_cell_exec(build);
                }
                if (index == 0 && cell.opcode == 0xE9) {
                    typename core<V>::decoded_cell_build build{};
                    static_cast<typename core<V>::decoded_cell &>(build) = cell;
                    status.generic_branch = cell.exec == cpu.resolve_generic_cell_exec(build);
                }
            }
            for (const auto &candidate : binding.limited_cs_cells) {
                const auto exec = owner->cells[candidate.index].exec;
                status.direct += exec == candidate.direct;
                status.generic += exec == candidate.generic ||
                    exec == cpu.checked_ci_cell_exec(owner->cells[candidate.index], owner->mode);
            }
            return status;
        }
        return status;
    }

    static bool checked_roundtrip(core<V> &cpu, u32 linear) {
        for (const auto &[key, owner] : cpu.persistent_current) {
            if (!owner->valid || owner->start_linear != linear ||
                owner->mode != cpu.cached_block_mode() || !owner->extra_sources ||
                !owner->extra_sources->limited_cs_bound) continue;
            cpu.set_ci_checked_policy(*owner, true);
            bool checked = owner->ci_checked_bound();
            for (const auto &candidate : owner->extra_sources->limited_cs_cells)
                checked &= owner->cells[candidate.index].exec ==
                    cpu.checked_ci_cell_exec(owner->cells[candidate.index], owner->mode);
            cpu.set_ci_checked_policy(*owner, false);
            bool restored = !owner->ci_checked_bound();
            for (const auto &candidate : owner->extra_sources->limited_cs_cells)
                restored &= owner->cells[candidate.index].exec == candidate.direct;
            return checked && restored;
        }
        return false;
    }

    static void invalidate_data_page(core<V> &cpu, u32 linear) {
        cpu.invalidate_tlb(linear);
    }
};
template<variants V>
limited_cs_test_status limited_cs_status_for(core<V> &cpu, u32 linear,
                                             bool current_mode = true) {
    return x86_limited_cs_test_access<V>::inspect(cpu, linear, current_mode);
}

template<variants V> bool limited_cs_checked_roundtrip(core<V> &cpu, u32 linear) {
    return x86_limited_cs_test_access<V>::checked_roundtrip(cpu, linear);
}

template<variants V> void limited_cs_invalidate_data_page(core<V> &cpu, u32 linear) {
    x86_limited_cs_test_access<V>::invalidate_data_page(cpu, linear);
}
}

namespace {
struct state {
    PC::core *pc;
    bool native{}, base_switch{};
    u32 clear_after_warm{}, test_limit{};
    u64 native_before{};
    bool a20_toggle{}, had_raw_mapping{}, paging_switch{}, transitions_ok{true};
    bool minimum_int{};
    u64 expected_tsc{};
    bool limited_rebind{};
    bool branch_rebind{};
    bool segment_rebind{};
    bool checked_roundtrip{};
    X86::limited_cs_test_status first_cs{}, second_cs{};
};
void advance(PC::core &pc) {
    const u64 end = pc.clock.master_cycles + 100'000;
    pc.scheduler.only_add_abs(end, 0, nullptr, [](void *, u64, u64, u32) {}, nullptr);
    pc.scheduler.run_for_cycles<false, scheduler_execution::bus_cpu_split>(100'000);
}

int payload(void *ptr) {
    auto &s = *static_cast<state *>(ptr); auto &pc = *s.pc;
    if (s.limited_rebind || s.branch_rebind || s.segment_rebind) {
        const auto initial = pc.cpu.regs();
        const auto initial_segments = pc.cpu.visit([](auto &cpu) {
            const auto *bytes = reinterpret_cast<const u8 *>(cpu.segd);
            return std::vector<u8>(bytes, bytes + sizeof cpu.segd);
        });
        advance(pc);
        s.first_cs = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, 0x10100);
        });
        s.checked_roundtrip = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_checked_roundtrip(cpu, 0x10100);
        });
        pc.cpu.visit([&](auto &cpu) {
            cpu.regs = initial;
            if (initial_segments.size() != sizeof cpu.segd) std::abort();
            std::memcpy(cpu.segd, initial_segments.data(), initial_segments.size());
            cpu.halted = false;
            cpu.segd[X86::SEG_CS].limit = s.test_limit;
            cpu.native_mask_refresh();
        });
        advance(pc);
        s.second_cs = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, 0x10100);
        });
        return 0;
    }
    if (s.native || s.minimum_int) {
        pc.cpu.visit([&](auto &cpu) {
            const auto initial = cpu.regs;
            const auto segments = std::to_array(cpu.segd);
            // The minimum-int INT's cost; see its scenario.
            const u64 cold_tsc = cpu.timestamp_cycles(cpu.cpu_clock() + cpu.instruction_ticks(17 + 31)) +
                                 cpu.tsc_offset;
            advance(pc);
            if (s.minimum_int)
                s.transitions_ok &= ((u64(cpu.regs.EDX) << 32) | cpu.regs.EAX) == cold_tsc;
            if (s.base_switch) {
                cpu.regs = initial; cpu.halted = false; cpu.native_mask_refresh();
                advance(pc); // populate the old-base native directory before changing CS.base
            }
            s.native_before = cpu.native_debug().entries_native;
            cpu.regs = initial;
            if (s.clear_after_warm) std::memset(pc.ram_at(s.clear_after_warm), 0, 2);
            std::copy(segments.begin(), segments.end(), cpu.segd);
            cpu.halted = false;
            if (s.base_switch) cpu.segd[X86::SEG_CS].base = 0x20000;
            if (s.test_limit) cpu.segd[X86::SEG_CS].limit = s.test_limit;
            cpu.native_mask_refresh();
        });
    }
    if (s.minimum_int) pc.cpu.visit([&](auto &cpu) {
        s.expected_tsc = cpu.timestamp_cycles(cpu.cpu_clock() + cpu.instruction_ticks(17 + 31)) +
                         cpu.tsc_offset;
    });
    advance(pc);
    if (s.base_switch) {
        // The new base's first traversal compiles its owners. On re-entry its
        // first native owner jumps to an offset still cached for the old base.
        pc.cpu.visit([](auto &cpu) {
            cpu.regs.EIP = 0x100; cpu.regs.BX = 0; cpu.halted = false;
            cpu.native_mask_refresh();
        });
        advance(pc);
    }
    if (s.paging_switch) {
        s.transitions_ok &= pc.cpu.regs().BX == 0x1111;
        for (auto [entry, expected] : {std::pair{0x180u, 0x5555u}, {0x190u, 0x1111u}}) {
            pc.cpu.visit([&](auto &cpu) {
                cpu.regs.EIP = entry; cpu.regs.BX = 0; cpu.halted = false;
                cpu.native_mask_refresh();
            });
            advance(pc);
            s.transitions_ok &= pc.cpu.regs().BX == expected;
        }
    }
    if (s.a20_toggle) {
        s.had_raw_mapping = pc.cpu.visit([](auto &cpu) {
            return (cpu.host_mmu_mapping_flags[0x130] & 2) != 0;
        });
        pc.io_write8(0x92, 0); pc.sync_fast_ram_a20();
        pc.cpu.visit([](auto &cpu) {
            cpu.regs.EIP = 0x100; cpu.regs.BX = 0; cpu.halted = false;
            cpu.native_mask_refresh();
        });
        advance(pc);
    }
    return 0;
}

constexpr u32 segment_pd = 0x1000, segment_pt = 0x2000;
constexpr u32 segment_gdt = 0x4000, segment_idt = 0x5000, segment_tss = 0x7000;
constexpr u32 segment_code = 0x10100, segment_handler = 0x11000;
constexpr u32 segment_stack = 0x14000, segment_kernel_stack = 0xb000;
constexpr u32 segment_data0 = 0x30000, segment_data1 = 0x40000;
void put32(PC::core &pc, u32 at, u32 value) {
    std::memcpy(pc.ram_at(at), &value, sizeof value);
}

u32 get32(PC::core &pc, u32 at) {
    u32 value{};
    std::memcpy(&value, pc.ram_at(at), sizeof value);
    return value;
}

void put_segment_descriptor(PC::core &pc, u32 at, u32 base, u32 limit, u8 access) {
    const u8 bytes[]{u8(limit), u8(limit >> 8), u8(base), u8(base >> 8),
                     u8(base >> 16), access, u8((limit >> 16) & 15u | 0x40u),
                     u8(base >> 24)};
    std::memcpy(pc.ram_at(at), bytes, sizeof bytes);
}

constexpr u32 segment_handler_for(u32 vector) {
    return segment_handler + (vector - 11) * 16;
}

struct segment_protected_state {
    PC::core *pc;
    bool live_gdt{}, pop_np{}, store_pf{}, load_pf{};
    X86::limited_cs_test_status first_cs{}, second_cs{};
    X86::REGS fault_regs{};
    u32 first_base{}, second_base{};
    u32 fault_memory{};
    u16 first_bx{}, second_bx{};
    bool first_accessed{};
};
int segment_protected_payload(void *ptr) {
    auto &s = *static_cast<segment_protected_state *>(ptr);
    auto &pc = *s.pc;
    const auto initial = pc.cpu.regs();
    const auto initial_segments = pc.cpu.visit([](auto &cpu) {
        const auto *bytes = reinterpret_cast<const u8 *>(cpu.segd);
        return std::vector<u8>(bytes, bytes + sizeof cpu.segd);
    });
    advance(pc);
    s.first_cs = pc.cpu.visit([&](auto &cpu) {
        return X86::limited_cs_status_for(cpu, segment_code,
                                          s.live_gdt || s.pop_np);
    });
    if (s.store_pf || s.load_pf) {
        s.fault_regs = pc.cpu.regs();
        s.fault_memory = get32(pc, segment_data0);
        // Model guest PTE repair followed by INVLPG. This revokes the stale
        // data alias while leaving the separate code owner available to rebind.
        put32(pc, segment_pt + (segment_data0 >> 12) * 4, segment_data0 | 7);
        pc.cpu.visit([&](auto &cpu) {
            X86::limited_cs_invalidate_data_page(cpu, segment_data0);
            cpu.regs = initial;
            if (initial_segments.size() != sizeof cpu.segd) std::abort();
            std::memcpy(cpu.segd, initial_segments.data(), initial_segments.size());
            cpu.halted = false;
            cpu.native_mask_refresh();
        });
        advance(pc);
        s.second_cs = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, segment_code);
        });
        return 0;
    }
    s.first_accessed = (*pc.ram_at(segment_gdt + 0x30 + 5) & 1) != 0;
    s.first_bx = pc.cpu.regs().BX;
    s.first_base = pc.cpu.visit([](auto &cpu) {
        return cpu.segd[X86::SEG_DS].base;
    });
    if (s.live_gdt)
        put_segment_descriptor(pc, segment_gdt + 0x30, segment_data1, 0xffff, 0xf3);
    else
        *pc.ram_at(segment_gdt + 0x30 + 5) = 0x73; // same selector, now not present
    pc.cpu.visit([&](auto &cpu) {
        cpu.regs = initial;
        if (initial_segments.size() != sizeof cpu.segd) std::abort();
        std::memcpy(cpu.segd, initial_segments.data(), initial_segments.size());
        cpu.halted = false;
        cpu.native_mask_refresh();
    });
    advance(pc);
    s.second_cs = pc.cpu.visit([&](auto &cpu) {
        return X86::limited_cs_status_for(cpu, segment_code, s.live_gdt);
    });
    s.second_bx = pc.cpu.regs().BX;
    s.second_base = pc.cpu.visit([](auto &cpu) {
        return cpu.segd[X86::SEG_DS].base;
    });
    return 0;
}

int run_segment_protected(std::string_view scenario) {
    const bool live_gdt = scenario == "segment-live-gdt";
    const bool pop_np = scenario == "segment-pop-np";
    const bool store_pf = scenario == "segment-store-pf";
    const bool load_pf = scenario == "segment-load-pf";
    if (!live_gdt && !pop_np && !store_pf && !load_pf) return 2;

    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution.native = false;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = true;
    auto machine = std::make_unique<PC::core>(config);
    auto &pc = *machine;
    pc.reset(); pc.scheduler.clear();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 3;

    put32(pc, segment_pd, segment_pt | 7);
    for (u32 linear : {segment_gdt, segment_idt, segment_tss,
                       segment_kernel_stack - 0x1000, segment_code & ~0xfffu,
                       segment_handler, segment_stack, segment_data0, segment_data1})
        put32(pc, segment_pt + (linear >> 12) * 4, linear | 0x67);
    if (store_pf)
        put32(pc, segment_pt + (segment_data0 >> 12) * 4, segment_data0 | 5);
    if (load_pf)
        put32(pc, segment_pt + (segment_data0 >> 12) * 4, 0);

    const u64 kernel_code_desc = 0x00cf9a000000ffffull;
    const u64 kernel_data_desc = 0x00cf92000000ffffull;
    const u64 user_code_desc = 0x00cffa000000ffffull;
    const u64 user_data_desc = 0x00cff2000000ffffull;
    std::memcpy(pc.ram_at(segment_gdt + 0x08), &kernel_code_desc, sizeof kernel_code_desc);
    std::memcpy(pc.ram_at(segment_gdt + 0x10), &kernel_data_desc, sizeof kernel_data_desc);
    std::memcpy(pc.ram_at(segment_gdt + 0x18), &user_code_desc, sizeof user_code_desc);
    std::memcpy(pc.ram_at(segment_gdt + 0x20), &user_data_desc, sizeof user_data_desc);
    const u8 tss_desc[]{0xff,0,0,0x70,0,0x89,0,0};
    std::memcpy(pc.ram_at(segment_gdt + 0x28), tss_desc, sizeof tss_desc);
    put_segment_descriptor(pc, segment_gdt + 0x30, segment_data0, 0xffff,
                           live_gdt ? 0xf2 : 0xf3); // first-A fallback, then warm hit
    put32(pc, segment_tss + 4, segment_kernel_stack);
    const u16 kernel_ss = 0x10;
    std::memcpy(pc.ram_at(segment_tss + 8), &kernel_ss, sizeof kernel_ss);
    for (u32 vector : {11u, 13u, 14u}) {
        const u32 entry = segment_handler_for(vector);
        const u64 gate = (entry & 0xffffu) | (u64{0x08} << 16) |
                         (u64{0x8e} << 40) | (u64{entry >> 16} << 48);
        std::memcpy(pc.ram_at(segment_idt + vector * 8), &gate, sizeof gate);
        const u8 handler_code[]{0xba, u8(vector), 0, 0, 0, 0xeb, 0xfe};
        std::memcpy(pc.ram_at(entry), handler_code, sizeof handler_code);
    }
    put32(pc, segment_data0, load_pf ? 0xdead0033u : 0xdeadbeefu);
    const u16 first_data = 0x1111, second_data = 0x2222, stack_selector = 0x33;
    std::memcpy(pc.ram_at(segment_data0 + 0x200), &first_data, sizeof first_data);
    std::memcpy(pc.ram_at(segment_data1 + 0x200), &second_data, sizeof second_data);
    std::memcpy(pc.ram_at(segment_stack), &stack_selector, sizeof stack_selector);
    const std::array<u8, 11> live_code{0x8e,0xd8,0x66,0x8b,0x1d,0,2,0,0,0xeb,0xfe};
    const std::array<u8, 3> pop_code{0x07,0xeb,0xfe};
    const std::array<u8, 8> store_code{0x8c,0x1d,0,0,3,0,0xeb,0xfe};
    const std::array<u8, 8> load_code{0x8e,0x1d,0,0,3,0,0xeb,0xfe};
    if (live_gdt) std::memcpy(pc.ram_at(segment_code), live_code.data(), live_code.size());
    else if (pop_np) std::memcpy(pc.ram_at(segment_code), pop_code.data(), pop_code.size());
    else if (store_pf) std::memcpy(pc.ram_at(segment_code), store_code.data(), store_code.size());
    else std::memcpy(pc.ram_at(segment_code), load_code.data(), load_code.size());

    pc.cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{}; cpu.regs.F.unpack(2);
        cpu.regs.EIP = 0x100; cpu.regs.EAX = 0x33; cpu.regs.ESP = segment_stack;
        cpu.regs.CS = 0x1b; cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
        cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = segment_pd;
        cpu.regs.GDTR.base = segment_gdt; cpu.regs.GDTR.limit = 0x3f;
        cpu.regs.IDTR.base = segment_idt; cpu.regs.IDTR.limit = 0x7ff;
        cpu.regs.TR.sel = 0x28; cpu.regs.TR.base = segment_tss; cpu.regs.TR.limit = 0xff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffffffffu; seg.db = true;
            seg.wr = seg.valid = true; seg.ed = false;
            seg.flat = seg.flat_write = true; seg.pl = 3;
        }
        auto &cs = cpu.segd[X86::SEG_CS];
        cs.base = 0x10000; cs.limit = 0x200; cs.flat = cs.flat_write = false;
        cs.wr = false;
        cpu.halted = cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    segment_protected_state s{&pc, live_gdt, pop_np, store_pf, load_pf};
    const int result = el1::enter(segment_protected_payload, &s);
    const auto &regs = pc.cpu.regs();
    bool ok = result == 0 && s.first_cs.found && s.first_cs.eligible &&
              s.first_cs.candidates >= 1;
    if (live_gdt) {
        ok &= s.first_cs.bound && s.first_cs.direct == 1 &&
              s.second_cs.found && s.second_cs.bound && s.second_cs.direct == 1 &&
              s.first_accessed && s.first_base == segment_data0 &&
              s.second_base == segment_data1 && s.first_bx == 0x1111 &&
              s.second_bx == 0x2222 && regs.DS == 0x33 &&
              regs.CS == 0x1b && regs.EIP == 0x109;
    } else {
        const u32 vector = pop_np ? 11u : 14u;
        const auto &fault_regs = pop_np ? regs : s.fault_regs;
        const u32 frame = fault_regs.ESP; // TSS ring-zero stack is identity-mapped.
        const bool frame_valid = frame >= segment_kernel_stack - 0x1000 &&
                                 frame <= segment_kernel_stack - 24;
        ok &= frame_valid && fault_regs.EDX == vector && fault_regs.CS == 0x08 &&
              fault_regs.SS == 0x10 &&
              fault_regs.EIP == segment_handler_for(vector) + 5;
        if (frame_valid) {
            ok &= get32(pc, frame) == (pop_np ? 0x30u : store_pf ? 7u : 4u) &&
                  get32(pc, frame + 4) == 0x100 &&
                  get32(pc, frame + 8) == 0x1bu &&
                  get32(pc, frame + 16) == segment_stack &&
                  get32(pc, frame + 20) == 0x23u;
        }
        if (pop_np) {
            ok &= s.first_cs.bound && s.first_cs.direct == 1 &&
                  s.first_accessed && regs.ES == 0x23;
        } else {
            const u32 expected_memory = load_pf ? 0xdead0033u : 0xdeadbeefu;
            ok &= fault_regs.CR2 == segment_data0 &&
                  s.fault_memory == expected_memory && fault_regs.DS == 0x23 &&
                  s.first_cs.owner_identity == s.second_cs.owner_identity &&
                  s.second_cs.found && s.second_cs.eligible && s.second_cs.bound &&
                  s.second_cs.candidates >= 1 &&
                  s.second_cs.direct == s.second_cs.candidates && regs.EDX == 0 &&
                  regs.CS == 0x1b && regs.SS == 0x23 && regs.EIP == 0x106;
            if (store_pf)
                ok &= regs.DS == 0x23 && get32(pc, segment_data0) == 0xdead0023u;
            else
                ok &= regs.DS == 0x33 && get32(pc, segment_data0) == expected_memory &&
                      pc.cpu.visit([](auto &cpu) {
                          return cpu.segd[X86::SEG_DS].base == segment_data0;
                      });
        }
    }
    std::printf("segment %.*s: first=%u/%u direct second=%u/%u direct "
                "BX=%04x DS=%04x EIP=%08x vector=%u %s\n",
                int(scenario.size()), scenario.data(), s.first_cs.direct,
                s.first_cs.candidates, s.second_cs.direct, s.second_cs.candidates,
                regs.BX, regs.DS, regs.EIP, regs.EDX, ok ? "PASS" : "FAIL");
    if (!el1::shutdown()) ok = false;
    el1::remove_pc_memory();
    return ok ? 0 : 1;
}

int run(std::string_view scenario, bool native) {
    if (scenario == "segment-live-gdt" || scenario == "segment-pop-np" ||
        scenario == "segment-store-pf" || scenario == "segment-load-pf")
        return native ? 2 : run_segment_protected(scenario);
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = true;
    auto machine = std::make_unique<PC::core>(config);
    auto &pc = *machine;
    pc.reset(); pc.scheduler.clear();
    pc.kbc.a20 = false; pc.io.a20_port92 = true; pc.refresh_fast_ram();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!el1::install_pc_memory()) return 2;
    auto put16 = [&](u32 address, u16 value) { std::memcpy(pc.ram_at(address), &value, 2); };
    // Real-mode #GP/#SS handlers mark DX and halt; this is an architectural
    // expected-state test, not a comparison against single-stepping.
    for (u32 vector : {12u, 13u}) {
        put16(vector * 4, 0x80); put16(vector * 4 + 2, 0);
    }
    const u8 handler[] = {0xba, 0xad, 0xde, 0xf4};
    std::memcpy(pc.ram_at(0x80), handler, sizeof handler);
    std::vector<u8> code{0xb8, 0x34, 0x12, // MOV AX,1234
                         0x89, 0x06, 0x00, 0x02, // MOV DS:[200],AX
                         0xff, 0x06, 0x00, 0x02, // INC word DS:[200]
                         0x8b, 0x1e, 0x00, 0x02, // MOV BX,DS:[200]
                         0xf4};
    u32 limit = 0xffff, ip = 0x100, data_offset = 0x200;
    const bool a20_toggle = scenario == "a20-toggle", paging_switch = scenario == "paging-switch";
    const bool code_data_loop = scenario == "code-data-loop";
    const bool minimum_int = scenario == "minimum-int" || scenario == "minimum-int-scaled";
    const u32 data_base = code_data_loop ? 0x10000 : 0x30000;
    const bool wide = scenario == "code32" || scenario == "call32" || scenario == "pm32" ||
                      scenario == "cfg32" || scenario == "narrow-branch32" ||
                      scenario == "branch-near32-jcc" || scenario == "branch-o16-cs32-wrap";
    const bool base_switch = scenario == "base-switch";
    u32 initial_sp = 0x8000, test_limit = 0;
    bool fault = false;
    u16 saved_ip = 0, expected_bx = 0x1235, expected_mem = 0x1235;
    if (minimum_int) {
        // VM86 INT enters a ring-zero gate and changes EL1's access key. The completed
        // decoded block charges INT imm8's 17-tick transfer base plus the 31-tick surcharge
        // of an inner-ring gate with a stack switch, identically in both tiers.
        code = {0xcd, 3}; expected_bx = expected_mem = 0;
        auto put32 = [&](u32 at, u32 value) { std::memcpy(pc.ram_at(at), &value, 4); };
        put32(0x2000, 0x3007);
        for (u32 n = 0; n < 1024; ++n) put32(0x3000 + n * 4, n * 4096 + 7);
        const u8 code_desc[]{0xff,0xff,0,0,0,0x9b,0xcf,0};
        const u8 data_desc[]{0xff,0xff,0,0,0,0x93,0xcf,0};
        std::memcpy(pc.ram_at(0x5008), code_desc, 8);
        std::memcpy(pc.ram_at(0x5010), data_desc, 8);
        const u8 tss_desc[]{0xff,0,0,0x70,0,0x89,0,0};
        std::memcpy(pc.ram_at(0x5028), tss_desc, 8);
        const u8 gate[]{0,0x90,8,0,0,0xee,0,0};
        std::memcpy(pc.ram_at(0x6000 + 3 * 8), gate, 8);
        put32(0x7004, 0xb800); put16(0x7008, 0x10);
        const u8 timestamp_handler[]{0x0f,0x31,0xf4}; // RDTSC; HLT
        std::memcpy(pc.ram_at(0x9000), timestamp_handler, sizeof timestamp_handler);
    } else if (scenario == "call-limit" || scenario == "ret-limit") {
        test_limit = 0x1ff; limit = native ? 0xffff : test_limit;
        code = scenario == "call-limit" ? std::vector<u8>{0xe8,0xfd,1,0xf4} :
                                          std::vector<u8>{0xc3};
        *pc.ram_at(0x10300) = scenario == "call-limit" ? 0xc3 : 0xf4;
        put16(initial_sp, 0x300);
        fault = true; saved_ip = ip; expected_bx = expected_mem = 0;
    } else if (scenario == "rep16" || scenario == "rep16-zero") {
        code = {0xf3,0xa4,0x90,0x90,0xf4};
        put16(0x30200,0x1234);
        expected_bx = 0; expected_mem = 0x1234;
    } else if (scenario == "ea16") {
        code = {0xbb,0xf0,0xff,0xbe,0x20,0,0xb8,0x34,0x12,
                0x89,0x00,0xff,0x00,0x8b,0x18,0xf4};
        data_offset = 0x10;
    } else if (scenario == "stack16") {
        code = {0x50,0x5b,0x90,0x90,0xf4};
        initial_sp = 0xabcd0000; expected_bx = 0x5678; expected_mem = 0;
    } else if (scenario == "call16") {
        code = {0xe8,1,0,0xf4,0x43,0xc3};
        expected_bx = 1; expected_mem = 0;
    } else if (scenario == "indirect-call16") {
        code = {0xb8,8,1,0xff,0xd0,0xf4,0x90,0x90,0x43,0xc3};
        expected_bx = 1; expected_mem = 0;
    } else if (scenario == "loop16") {
        code = {0x43,0xe2,0xfd,0xf4};
        expected_bx = 3; expected_mem = 0;
    } else if (base_switch) {
        code = {0xbb,0x10,0x11,0xeb,0,0x43,0xf4};
        const u8 other[] = {0xbb,0x20,0x22,0xeb,0,0x83,0xc3,2,0xf4};
        std::memcpy(pc.ram_at(0x20100), other, sizeof other);
        expected_bx = native ? 0x2222 : 0x1111; expected_mem = 0;
    } else if (scenario == "code32" || scenario == "pm32") {
        code = {0xb8,0x34,0x12,0,0,0xa3,0,2,0,0,
                0xff,0x05,0,2,0,0,0x8b,0x1d,0,2,0,0,0xf4};
    } else if (scenario == "narrow-branch32" || scenario == "branch-o16-cs32-wrap") {
        ip = 0x10100;
        // The limited-CS case proves the 16-bit truncated target 0120. An
        // all-ones mask would reject its untruncated 10120 beyond this limit.
        limit = scenario == "branch-o16-cs32-wrap" ? 0x1010f : 0x1ffff;
        code = {0x66,0xe9,0x1c,0}; // 16-bit target truncates 10120 to 0120
        const u8 target[] = {0xbb,42,0,0,0,0xf4};
        std::memcpy(pc.ram_at(0x10120), target, sizeof target);
        expected_bx = 42; expected_mem = 0;
    } else if (scenario == "cfg32") {
        code = {0xb9,3,0,0,0,0x43,0x49,0x75,0xfc,0xf4};
        expected_bx = 3; expected_mem = 0;
    } else if (scenario == "call32") {
        code = {0xe8,1,0,0,0,0xf4,0x43,0xc3};
        expected_bx = 1; expected_mem = 0;
    } else if (scenario == "cs-end") {
        code = {0x43}; // INC BX commits, then #GP at the next IP
        limit = ip; fault = true; saved_ip = ip + 1; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "limited-rebind") {
        // First entry proves the whole owner interior. On the retained owner's
        // second entry, a narrower hidden CS limit permits MOV and PUSH to
        // commit, then requires post-instruction #GP before POP executes.
        code = {0xbb, 0x11, 0x11, 0x50, 0x59, 0x43, 0xf4};
        test_limit = ip + 3;
        fault = true; saved_ip = ip + 4;
        expected_bx = 0x1111; expected_mem = 0;
    } else if (scenario == "segment-selector-store") {
        // 8C memory is word-sized even with a later O32 register destination.
        code = {0x8c,0x1e,0x00,0x02,0x66,0x8c,0xd8,0xf4};
        u32 sentinel = 0xaabbccdd;
        std::memcpy(pc.ram_at(data_base + data_offset), &sentinel, sizeof sentinel);
        expected_bx = 0; expected_mem = 0x3000;
    } else if (scenario == "segment-push-pop") {
        // O32 POP ES reads a word but steps B16 SP by four, preserving high ESP.
        code = {0x66,0x1e,0x66,0x07,0xf4};
        initial_sp = 0xabcd0000; expected_bx = expected_mem = 0;
    } else if (scenario == "segment-cs-end" || scenario == "segment-rebind") {
        code = {0x8e,0xd8,0xf4}; // MOV DS,AX must commit before a CS-end #GP
        limit = scenario == "segment-cs-end" ? ip + 1 : ip + 3;
        if (scenario == "segment-rebind") test_limit = ip + 1;
        fault = true; saved_ip = ip + 2;
        expected_bx = expected_mem = 0;
    } else if (scenario == "segment-ss-shadow") {
        code = {0x8e,0xd0,0x43,0xf4}; // MOV SS,AX; protected successor
        expected_bx = 1; expected_mem = 0;
    } else if (scenario == "segment-lss-excluded") {
        // An earlier PUSH DS must not be promoted in an owner ending with LSS.
        code = {0x1e,0x0f,0xb2,0x06,0x00,0x02,0xf4};
        put16(data_base + data_offset, 0x1234);
        put16(data_base + data_offset + 2, 0x3000);
        expected_bx = 0; expected_mem = 0x1234;
    } else if (scenario == "branch-jcc-taken" || scenario == "branch-jcc-untaken-invalid" ||
               scenario == "branch-jcc-taken-invalid") {
        code = {0x74,0x02,0x43,0xf4,0x43,0xf4};
        limit = scenario == "branch-jcc-taken" ? ip + 5 : ip + 3;
        fault = scenario == "branch-jcc-taken-invalid";
        saved_ip = ip; expected_bx = fault ? 0 : 1; expected_mem = 0;
    } else if (scenario == "branch-near-jcc") {
        code = {0x0f,0x84,0x01,0x00,0x43,0x43,0xf4};
        limit = ip + 6; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "branch-near32-jcc") {
        code = {0x0f,0x84,0x01,0,0,0,0x43,0x43,0xf4};
        limit = ip + 8; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "branch-jmp-near") {
        code = {0xe9,0x01,0x00,0x43,0x43,0xf4};
        limit = ip + 5; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "branch-loop-valid" || scenario == "branch-loop-invalid" ||
               scenario == "branch-loop-fallthrough" || scenario == "branch-rebind") {
        code = {0xe2,0x02,0x43,0xf4,0x43,0xf4};
        limit = scenario == "branch-loop-valid" || scenario == "branch-rebind" ? ip + 5 : ip + 3;
        if (scenario == "branch-rebind") test_limit = ip + 3;
        fault = scenario == "branch-loop-invalid" || scenario == "branch-rebind";
        saved_ip = ip; expected_bx = fault ? 0 : 1; expected_mem = 0;
    } else if (scenario == "branch-jmp-wrap") {
        ip = 0; code = {0xeb,0xfd}; // 0002 - 3 wraps to FFFF
        *pc.ram_at(0x1ffff) = 0xf4;
        limit = 0xffff; expected_bx = expected_mem = 0;
    } else if (scenario == "branch-jecxz-a32") {
        // 67 selects full ECX in a 16-bit CS: CX=0, ECX!=0 must fall through.
        code = {0x67,0xe3,0x02,0x43,0xf4,0x4b,0xf4};
        limit = ip + 6; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "branch-o32-excluded") {
        code = {0x66,0xe9,0,0,0,0,0xf4};
        limit = ip + 6; expected_bx = expected_mem = 0;
    } else if (scenario == "cs-branch-end") {
        code = {0xeb, 0xfd}; // branch from last byte to HLT just before entry
        limit = ip + 1; *pc.ram_at(0x10000 + ip - 1) = 0xf4;
        expected_bx = expected_mem = 0;
    } else if (scenario == "cs-fetch-fault") {
        code = {0xb8, 0x34, 0x12}; limit = ip + 1;
        fault = true; saved_ip = ip; expected_bx = expected_mem = 0;
    } else if (scenario == "ds-limit" || scenario == "ss-limit") {
        code = {0xb8, 0x34, 0x12, 0x89, 0x06, 0xff, 0xff, 0xf4};
        if (scenario == "ss-limit") code.insert(code.begin() + 3, 0x36);
        fault = true; saved_ip = ip + 3; expected_bx = expected_mem = 0;
    } else if (scenario == "wrap-ip") {
        code = {0x43}; ip = 0xffff;
        fault = true; saved_ip = 0; expected_bx = 1; expected_mem = 0;
    } else if (scenario == "cs-memory-end") {
        code = {0x89, 0x06, 0x00, 0x02};
        limit = ip + 3; fault = true; saved_ip = ip + 4;
        expected_bx = 0; expected_mem = 0x5678;
    } else if (scenario == "self-modify") {
        // Rewrite the immediate in this already-decoded owner's next MOV.
        code = {0x2e, 0xc6, 0x06, 0x07, 0x01, 0x78, 0xbb, 0x34, 0x12, 0xf4};
        expected_bx = 0x1278; expected_mem = 0;
    } else if (code_data_loop) {
        // Data shares the owner's source page. Each trip through the backward
        // edge can rearm that page; the exact writer must learn after one fault
        // even though this 16-bit owner has no native artifact.
        code = {0xb9, 64, 0, 0xff, 0x06, 0x00, 0x02, 0xeb, 0x00,
                0x49, 0x75, 0xf7, 0x8b, 0x1e, 0x00, 0x02, 0xf4};
        expected_bx = expected_mem = 64;
    } else if (scenario == "split-page") {
        data_offset = 0xfff;
        for (u32 byte : {5u, 9u, 13u}) { code[byte] = 0xff; code[byte + 1] = 0x0f; }
    } else if (paging_switch) {
        code = {0x8b, 0x1e, 0x00, 0x02, 0xf4};
        expected_bx = expected_mem = 0x1111;
        put16(0x30200, 0x1111); put16(0x50200, 0x5555);
        auto put32 = [&](u32 at, u32 value) { std::memcpy(pc.ram_at(at), &value, 4); };
        put32(0x2000, 0x3003); // page directory / table, supervisor RW
        put32(0x3000, 3); put32(0x3000 + 0x10 * 4, 0x10003);
        put32(0x3000 + 0x30 * 4, 0x50003);
        // Change PG/PE architecturally; CS's hidden 16-bit cache stays live.
        for (auto [entry, cr0] : {std::pair{0x180u, 0x80000001u}, {0x190u, 0u}}) {
            std::vector<u8> transition{0x66, 0xb8, u8(cr0), u8(cr0 >> 8), u8(cr0 >> 16),
                u8(cr0 >> 24), 0x0f, 0x22, 0xc0, 0xe9};
            const u16 displacement = u16(0x100 - (entry + 12));
            transition.push_back(u8(displacement)); transition.push_back(u8(displacement >> 8));
            std::memcpy(pc.ram_at(0x10000 + entry), transition.data(), transition.size());
        }
    } else if (scenario != "interior" && scenario != "pm16" && scenario != "vm86" && !a20_toggle) return 2;
    if (scenario == "vm86") { code.back() = 0xeb; code.push_back(0xfe); }
    std::memcpy(pc.ram_at(0x10000 + ip), code.data(), code.size());
    X86::cached_mov_leaf_observer_state selected{};
    pc.cpu.visit([&](auto &cpu) {
        cpu.set_cached_mov_leaf_observer(&selected);
        cpu.regs = X86::REGS{}; cpu.regs.F.unpack(2);
        if (scenario == "pm16" || scenario == "pm32" || scenario == "vm86") cpu.regs.CR0 = 1;
        if (scenario == "vm86") { cpu.regs.F.VM = true; cpu.regs.F.IOPL = 3; }
        cpu.regs.CS = 0x1000; cpu.regs.DS = 0x3000;
        cpu.regs.EIP = ip; cpu.regs.ESP = initial_sp; cpu.regs.AX = 0x5678;
        cpu.regs.IDTR.limit = 0x3ff;
        if (scenario == "loop16") cpu.regs.ECX = 0x12340003;
        if (scenario == "branch-loop-valid" || scenario == "branch-loop-invalid" ||
            scenario == "branch-rebind") cpu.regs.ECX = 0x12340002;
        if (scenario == "branch-loop-fallthrough") cpu.regs.ECX = 0x12340001;
        if (scenario == "branch-jecxz-a32") cpu.regs.ECX = 0x00010000;
        if (scenario == "branch-jcc-taken" || scenario == "branch-jcc-taken-invalid" ||
            scenario == "branch-near-jcc" || scenario == "branch-near32-jcc")
            cpu.regs.F.ZF = true;
        if (scenario == "rep16" || scenario == "rep16-zero") {
            cpu.regs.ECX = scenario == "rep16" ? 0x12340002 : 0x12340000;
            cpu.regs.ESI = 0xabcd0200; cpu.regs.EDI = 0x56780400;
        }
        if (paging_switch) cpu.regs.CR3 = 0x2000;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffff; seg.db = false;
            seg.wr = seg.valid = true; seg.flat = seg.flat_write = false; seg.pl = scenario == "vm86" ? 3 : 0;
        }
        cpu.segd[X86::SEG_CS].db = wide;
        cpu.segd[X86::SEG_CS].base = 0x10000; cpu.segd[X86::SEG_CS].limit = limit;
        cpu.segd[X86::SEG_DS].base = a20_toggle ? 0x130000 : data_base;
        if (minimum_int) {
            if (scenario == "minimum-int-scaled") cpu.instruction_tick_scale = 105;
            cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x2000;
            cpu.regs.F.VM = true; cpu.regs.F.IOPL = 3;
            cpu.regs.GDTR.base = 0x5000; cpu.regs.GDTR.limit = 0x2f;
            cpu.regs.IDTR.base = 0x6000; cpu.regs.IDTR.limit = 0x7ff;
            cpu.regs.TR.sel = 0x28; cpu.regs.TR.base = 0x7000; cpu.regs.TR.limit = 0xff;
            for (auto &seg : cpu.segd) seg.pl = 3;
        }
        cpu.halted = cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    state s{&pc, native, base_switch, code_data_loop ? data_base + data_offset : 0, test_limit, 0, a20_toggle, false, paging_switch, true, minimum_int};
    s.limited_rebind = scenario == "limited-rebind";
    s.branch_rebind = scenario == "branch-rebind";
    s.segment_rebind = scenario == "segment-rebind";
    int result = el1::enter(payload, &s);
    u16 memory{}, frame_ip{};
    std::memcpy(&memory, pc.ram_at(data_base + data_offset), 2);
    std::memcpy(&frame_ip, pc.ram_at(pc.cpu.regs().SP), 2);
    const auto &regs = pc.cpu.regs();
    bool ok = !result && pc.cpu.halted() == (scenario != "vm86") && regs.BX == expected_bx && memory == expected_mem &&
        regs.DX == (fault ? 0xdead : 0) && (!fault || frame_ip == saved_ip);
    if (!native && (scenario == "interior" || scenario == "split-page" || a20_toggle))
        ok &= selected.cells[1][0][0][3][0] && selected.cells[3][0][0][3][0];
    if (scenario == "stack16" || scenario == "call16" || scenario == "call32" ||
        scenario == "indirect-call16") ok &= regs.ESP == initial_sp;
    if (scenario == "loop16") ok &= regs.ECX == 0x12340000;
    if (scenario == "branch-loop-valid") ok &= regs.ECX == 0x12340001;
    if (scenario == "branch-loop-invalid" || scenario == "branch-rebind")
        ok &= regs.ECX == 0x12340002;
    if (scenario == "branch-loop-fallthrough") ok &= regs.ECX == 0x12340000;
    if (scenario == "branch-jecxz-a32") ok &= regs.ECX == 0x00010000;
    if (scenario == "rep16" || scenario == "rep16-zero") {
        const bool copied = scenario == "rep16";
        u16 destination{}; std::memcpy(&destination, pc.ram_at(0x400), 2);
        ok &= destination == (copied ? 0x1234 : 0) && regs.ECX == 0x12340000 &&
              regs.ESI == (copied ? 0xabcd0202 : 0xabcd0200) &&
              regs.EDI == (copied ? 0x56780402 : 0x56780400);
    }
    if (minimum_int) {
        const u64 tsc = (u64(regs.EDX) << 32) | regs.EAX;
        std::printf("INT timestamp: %llu expected %llu\n",
            (unsigned long long)tsc, (unsigned long long)s.expected_tsc);
        ok &= s.transitions_ok && tsc == s.expected_tsc && regs.CS == 8 && !regs.F.VM;
    }
    if (test_limit) ok &= regs.ESP == initial_sp - (s.limited_rebind ? 8 : 6);
    if (s.limited_rebind) {
        u16 pushed{};
        std::memcpy(&pushed, pc.ram_at(initial_sp - 2), sizeof pushed);
        ok &= pushed == 0x5678 && regs.CX == 0 && s.checked_roundtrip &&
            s.first_cs.found && s.first_cs.eligible && s.first_cs.bound &&
            s.first_cs.candidates >= 4 && s.first_cs.direct == s.first_cs.candidates &&
            s.second_cs.found && s.second_cs.eligible && !s.second_cs.bound &&
            s.second_cs.candidates == s.first_cs.candidates &&
            s.second_cs.generic == s.second_cs.candidates;
        std::printf("limited CS: first=%u/%u direct, second=%u/%u generic, push=%04x\n",
            s.first_cs.direct, s.first_cs.candidates,
            s.second_cs.generic, s.second_cs.candidates, pushed);
    }
    if (s.branch_rebind) {
        ok &= s.checked_roundtrip &&
            s.first_cs.found && s.first_cs.eligible && s.first_cs.bound &&
            s.first_cs.candidates == 1 && s.first_cs.direct == 1 &&
            s.second_cs.found && s.second_cs.eligible && !s.second_cs.bound &&
            s.second_cs.candidates == 1 && s.second_cs.generic == 1;
    }
    if (s.segment_rebind) {
        ok &= s.checked_roundtrip && regs.DS == 0x5678 &&
            s.first_cs.found && s.first_cs.eligible && s.first_cs.bound &&
            s.first_cs.candidates == 1 && s.first_cs.direct == 1 &&
            s.second_cs.found && s.second_cs.eligible && !s.second_cs.bound &&
            s.second_cs.candidates == 1 && s.second_cs.generic == 1;
    }
    if (scenario == "segment-selector-store") {
        u32 stored{};
        std::memcpy(&stored, pc.ram_at(data_base + data_offset), sizeof stored);
        ok &= stored == 0xaabb3000 && regs.EAX == 0x3000;
    }
    if (scenario == "segment-push-pop") {
        u32 pushed{};
        std::memcpy(&pushed, pc.ram_at(0xfffc), sizeof pushed);
        ok &= regs.ESP == initial_sp && regs.ES == 0x3000 &&
            pushed == 0x3000;
    }
    if (scenario == "segment-cs-end" || scenario == "segment-rebind")
        ok &= regs.DS == 0x5678 && pc.cpu.visit([](auto &cpu) {
            return cpu.segd[X86::SEG_DS].base == 0x56780;
        });
    if (scenario == "segment-ss-shadow") ok &= regs.SS == 0x5678;
    if (!native && (scenario == "segment-selector-store" ||
                    scenario == "segment-push-pop" ||
                    scenario == "segment-cs-end" ||
                    scenario == "segment-ss-shadow" ||
                    scenario == "segment-lss-excluded")) {
        const auto selection = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, 0x10000 + ip,
                scenario != "segment-cs-end");
        });
        if (scenario == "segment-selector-store" || scenario == "segment-push-pop")
            ok &= selection.found && selection.eligible && selection.bound &&
                selection.candidates == 2 && selection.direct == 2;
        else if (scenario == "segment-cs-end")
            ok &= selection.found && selection.eligible && !selection.bound &&
                   selection.candidates == 1 && selection.generic == 1;
        else ok &= selection.found && !selection.eligible && !selection.bound &&
                   selection.candidates == 0;
    }
    if (!native && scenario.starts_with("branch-")) {
        const auto selection = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, 0x10000 + ip);
        });
        if (scenario == "branch-o32-excluded")
            ok &= selection.found && !selection.eligible && !selection.bound &&
                selection.candidates == 0 && selection.generic_branch;
        else if (scenario != "branch-rebind") {
            const bool admitted = scenario == "branch-jcc-taken" ||
                scenario == "branch-near-jcc" || scenario == "branch-near32-jcc" ||
                scenario == "branch-jmp-near" || scenario == "branch-o16-cs32-wrap" ||
                scenario == "branch-jecxz-a32" ||
                scenario == "branch-loop-valid" || scenario == "branch-jmp-wrap";
            ok &= selection.found && selection.eligible &&
                selection.candidates == 1 && selection.bound == admitted &&
                (admitted ? selection.direct == 1 : selection.generic == 1);
        }
    }
    if (!native && (scenario == "cs-end" || scenario == "wrap-ip")) {
        const u32 linear = 0x10000 + ip;
        const auto selection = pc.cpu.visit([&](auto &cpu) {
            return X86::limited_cs_status_for(cpu, linear);
        });
        if (scenario == "cs-end") {
            // The post-INC fetch is beyond CS.limit, so speculative decode keeps
            // a deferred cell in this owner. Such owners remain wholly generic.
            ok &= selection.found && !selection.eligible && !selection.bound &&
                selection.candidates == 0 && selection.deferred == 1 &&
                selection.generic_inc;
        } else {
            ok &= selection.found && selection.eligible && !selection.bound &&
                selection.candidates != 0 && selection.generic == selection.candidates;
        }
    }
    if (a20_toggle) ok &= s.had_raw_mapping;
    if (paging_switch) ok &= s.transitions_ok;
    if (code_data_loop) pc.cpu.visit([&](auto &cpu) {
        std::printf("code/data loop: %llu code-write hand-offs\n",
            static_cast<unsigned long long>(cpu.native_checked_write_bails));
        // The INC writes data beside its owner's source bytes on the owner's own page. That
        // store commits in place (the page stays protected for the running source); only a
        // store over the running source itself hands off to the CI.
        ok &= cpu.native_checked_write_bails == 0;
        if (!native) ok &= cpu.native_debug().entries_native == 0;
    });
    if (native) pc.cpu.visit([&](auto &cpu) {
        const auto count = cpu.native_debug();
        const auto compiled = cpu.native_compile_debug();
        std::printf("native: entries=%llu ci-entries=%llu compiles=%llu adopted=%llu "
                    "baseline=%llu/%llu\n",
            (unsigned long long)count.entries_native, (unsigned long long)count.entries_ci,
            (unsigned long long)compiled.compiles, (unsigned long long)count.adopted,
            (unsigned long long)count.baseline_compiles,
            (unsigned long long)count.baseline_rejects);
        // self-modify rewrites its own next instruction, so each pass enters a new version
        // of its owner once, on the entry that compiles it (which the CI runs); native SMC is
        // covered by the el1-smc tests.
        if (!fault && !a20_toggle && !paging_switch && scenario != "self-modify")
            ok &= count.entries_native > s.native_before;
    });
    std::printf("segmented %.*s: BX=%04x memory=%04x DX=%04x savedIP=%04x %s\n",
        int(scenario.size()), scenario.data(), regs.BX, memory, regs.DX, frame_ip, ok ? "PASS" : "FAIL");
    if (!el1::shutdown()) ok = false;
    el1::remove_pc_memory();
    return ok ? 0 : 1;
}
}

int main(int argc, char **argv) {
    if ((argc != 2 && argc != 3) || !el1::prepare_pc_memory()) return 2;
    int result = 1;
    std::thread worker([&] { result = run(argv[1], argc == 3 && std::string_view(argv[2]) == "native"); }); worker.join();
    return result;
}
