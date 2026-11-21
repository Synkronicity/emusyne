// Directed raw CI stack tests on the production EL1 paging and fault backend.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>

namespace {
constexpr u32 pd = 0x1000, pt = 0x2000, gdt = 0x4000, idt = 0x5000;
constexpr u32 tss = 0x7000, kernel_stack_top = 0xb000;
constexpr u32 code = 0x10000, handler = 0x11000, stack_phys = 0x18000;
constexpr u32 ss_base = 0x20000, stack_linear = 0x34000;
constexpr u32 overflow_phys = 0x1a000;

void put32(PC::core &pc, u32 at, u32 value) {
    std::memcpy(pc.ram_at(at), &value, sizeof value);
}

u32 get32(PC::core &pc, u32 at) {
    u32 value{};
    std::memcpy(&value, pc.ram_at(at), sizeof value);
    return value;
}

u16 get16(PC::core &pc, u32 at) {
    u16 value{};
    std::memcpy(&value, pc.ram_at(at), sizeof value);
    return value;
}

constexpr u32 handler_for(u32 vector) { return handler + (vector - 12) * 16; }

void advance(PC::core &pc) {
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 20'000, 0, nullptr,
        [](void *, u64, u64, u32) {}, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
}

struct state {
    PC::core *pc;
    u64 faults_before{}, faults_after{};
    bool stack_write_mapped{};
};
int payload(void *arg) {
    auto &s = *static_cast<state *>(arg);
    s.faults_before = el1::get_resident_memory_stats().faults;
    advance(*s.pc);
    s.faults_after = el1::get_resident_memory_stats().faults;
    s.stack_write_mapped = s.pc->cpu.visit([](auto &cpu) {
        return (cpu.host_mmu_mapping_flags[stack_linear >> 12] & 2) != 0;
    });
    return 0;
}

int run(std::string_view scenario) {
    const bool base16 = scenario == "base16";
    const bool o16_b16 = scenario == "o16-b16";
    const bool cross_ffff = scenario == "cross-ffff";
    const bool pop_esp = scenario == "pop-esp";
    const bool repair = scenario == "repair";
    const bool write_denied = scenario == "write-denied";
    const bool read_absent = scenario == "read-absent";
    const bool cs_boundary = scenario == "cs-boundary";
    const bool ss_limit = scenario == "ss-limit";
    const bool ed_valid = scenario == "ed-valid";
    const bool paging_off = scenario == "paging-off";
    const bool segment_readonly = scenario == "segment-readonly";
    if (!base16 && !o16_b16 && !cross_ffff && !pop_esp && !repair && !write_denied && !read_absent &&
        !cs_boundary && !ss_limit && !ed_valid && !paging_off && !segment_readonly) return 2;

    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution.native = false;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    auto machine = std::make_unique<PC::core>(config);
    auto &pc = *machine;
    pc.reset();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 3;

    put32(pc, pd, pt | 7);
    for (u32 linear : {gdt, idt, tss, kernel_stack_top - 0x1000,
                       code, handler, stack_linear - 0x1000, stack_linear})
        put32(pc, pt + (linear >> 12) * 4,
              (linear == stack_linear ? stack_phys : linear) | 0x67);
    // A B16 stack uses the final bytes below the pointer wrap, with a nonzero SS base.
    put32(pc, pt + ((ss_base + 0xF000) >> 12) * 4, stack_phys | 0x67);
    put32(pc, pt + ((ss_base + 0x10000) >> 12) * 4, overflow_phys | 0x67);
    if (write_denied) put32(pc, pt + (stack_linear >> 12) * 4, stack_phys | 5);
    if (read_absent || ss_limit) put32(pc, pt + (stack_linear >> 12) * 4, 0);
    const u32 stack_data_physical = paging_off || segment_readonly ? stack_linear : stack_phys;
    std::memset(pc.ram_at(stack_data_physical), 0, 4096);
    std::memset(pc.ram_at(overflow_phys), 0, 4096);
    const u64 kernel_code_desc = 0x00cf9a000000ffffull;
    const u64 kernel_data_desc = 0x00cf92000000ffffull;
    const u64 user_code_desc = 0x00cffa000000ffffull;
    const u64 user_data_desc = 0x00cff2000000ffffull;
    std::memcpy(pc.ram_at(gdt + 0x08), &kernel_code_desc, sizeof kernel_code_desc);
    std::memcpy(pc.ram_at(gdt + 0x10), &kernel_data_desc, sizeof kernel_data_desc);
    std::memcpy(pc.ram_at(gdt + 0x18), &user_code_desc, sizeof user_code_desc);
    std::memcpy(pc.ram_at(gdt + 0x20), &user_data_desc, sizeof user_data_desc);
    const u8 tss_desc[]{0xff, 0, 0, 0x70, 0, 0x89, 0, 0};
    std::memcpy(pc.ram_at(gdt + 0x28), tss_desc, sizeof tss_desc);
    put32(pc, tss + 4, kernel_stack_top); // ESP0
    const u16 ss0 = 0x10;
    std::memcpy(pc.ram_at(tss + 8), &ss0, sizeof ss0);
    for (u32 vector : {12u, 13u, 14u}) {
        const u32 entry = handler_for(vector);
        const u64 gate = (entry & 0xffffu) | (u64{0x08} << 16) |
                         (u64{0x8e} << 40) | (u64{entry >> 16} << 48);
        std::memcpy(pc.ram_at(idt + vector * 8), &gate, sizeof gate);
        const u8 handler_code[]{0xba, static_cast<u8>(vector), 0, 0, 0, 0xeb, 0xfe};
        std::memcpy(pc.ram_at(entry), handler_code, sizeof handler_code);
    }

    const std::array<u8, 13> base16_code{0x50, 0x5b, 0x6a, 0x80, 0x59,
        0x68, 0x78, 0x56, 0x34, 0x12, 0x5a, 0xeb, 0xfe};
    const std::array<u8, 17> o16_b16_code{0x66, 0x50, 0x66, 0x5b,
        0x66, 0x6a, 0x80, 0x66, 0x59, 0x66, 0x68, 0x34, 0x12,
        0x66, 0x5a, 0xeb, 0xfe};
    const std::array<u8, 4> push_pop_code{0x50, 0x5b, 0xeb, 0xfe};
    const std::array<u8, 4> pop_code{0x50, 0x5c, 0xeb, 0xfe};
    const std::array<u8, 3> read_code{0x58, 0xeb, 0xfe};
    const std::array<u8, 3> push_code{0x50, 0xeb, 0xfe};
    if (base16) std::memcpy(pc.ram_at(code), base16_code.data(), base16_code.size());
    else if (o16_b16) std::memcpy(pc.ram_at(code), o16_b16_code.data(), o16_b16_code.size());
    else if (pop_esp) std::memcpy(pc.ram_at(code), pop_code.data(), pop_code.size());
    else if (read_absent) std::memcpy(pc.ram_at(code), read_code.data(), read_code.size());
    else if (repair || ed_valid || paging_off || cross_ffff)
        std::memcpy(pc.ram_at(code), push_pop_code.data(), push_pop_code.size());
    else std::memcpy(pc.ram_at(code), push_code.data(), push_code.size());

    const u32 initial_esp = base16 || o16_b16 ? 0xabcd0000u :
                            cross_ffff ? 0xabcd0002u :
                            read_absent ? 0x14000u : 0x14004u;
    if (cs_boundary) put32(pc, stack_phys, 0xdeadbeef);
    std::array<u64, 4> selected{};
    pc.cpu.visit([&](auto &cpu) {
        cpu.set_cached_stack_guard_observer(selected.data());
        cpu.regs = X86::REGS{}; cpu.regs.F.unpack(2);
        cpu.regs.EIP = code; cpu.regs.EAX = 0x76543210;
        cpu.regs.ESP = initial_esp;
        cpu.regs.CS = 0x1b; cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x23;
        cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.CR0 = paging_off || segment_readonly ? 1 : 0x80000001;
        cpu.regs.CR3 = pd;
        cpu.regs.GDTR.base = gdt; cpu.regs.GDTR.limit = 0x2f;
        cpu.regs.IDTR.base = idt; cpu.regs.IDTR.limit = 0x7ff;
        cpu.regs.TR.sel = 0x28; cpu.regs.TR.base = tss; cpu.regs.TR.limit = 0xff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffffffffu; seg.db = true;
            seg.wr = seg.valid = true; seg.ed = false;
            seg.flat = seg.flat_write = true; seg.pl = 3;
        }
        cpu.segd[X86::SEG_CS].limit = cs_boundary ? code : 0xffffffffu;
        auto &ss = cpu.segd[X86::SEG_SS];
        ss.base = ss_base; ss.flat = ss.flat_write = false;
        ss.db = !(base16 || o16_b16 || cross_ffff); ss.ed = ed_valid || ss_limit;
        ss.wr = !segment_readonly;
        ss.limit = ss_limit ? 0x14000u : ed_valid ? 0x13fffu :
                   cross_ffff ? 0x1ffffu : base16 || o16_b16 ? 0xffffu : 0xffffffffu;
        cpu.halted = cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    state s{&pc};
    const int result = el1::enter(payload, &s);
    const auto &regs = pc.cpu.regs();
    const bool guest_fault = write_denied || read_absent || cs_boundary || ss_limit ||
                             segment_readonly;
    const u32 expected_vector = write_denied || read_absent ? 14u :
                                ss_limit ? 12u : 13u;
    bool ok = result == 0 && (cs_boundary || read_absent || selected[3] != 0) &&
        regs.EDX == (guest_fault ? expected_vector :
        base16 ? 0x12345678u : o16_b16 ? 0x1234u : 0u);
    if (base16) {
        ok &= regs.EBX == 0x76543210 && regs.ECX == 0xffffff80u &&
              regs.ESP == initial_esp && get32(pc, stack_phys + 0xffc) == 0x12345678;
    } else if (o16_b16) {
        ok &= regs.EBX == 0x3210u && regs.ECX == 0xff80u &&
              regs.EDX == 0x1234u && regs.ESP == initial_esp &&
              get16(pc, stack_phys + 0xffe) == 0x1234u;
    } else if (cross_ffff) {
        ok &= regs.EBX == 0x76543210u && regs.ESP == initial_esp &&
              get16(pc, stack_phys + 0xffe) == 0x3210u &&
              get16(pc, overflow_phys) == 0x7654u;
    } else if (pop_esp) {
        ok &= regs.ESP == 0x76543210u;
    } else if (repair || ed_valid || paging_off) {
        ok &= regs.EBX == 0x76543210 && regs.ESP == initial_esp &&
              get32(pc, stack_data_physical) == 0x76543210u;
        if (repair) ok &= s.faults_after > s.faults_before && s.stack_write_mapped;
    } else {
        const u32 frame = regs.ESP; // TSS ring-zero stack is identity-mapped.
        const bool frame_valid = frame >= kernel_stack_top - 0x1000 &&
                                 frame <= kernel_stack_top - 24;
        ok &= frame_valid && regs.CS == 0x08 && regs.SS == 0x10 &&
              regs.EIP == handler_for(expected_vector) + 5;
        if (frame_valid) {
            const u32 error = get32(pc, frame);
            const u32 saved_eip = get32(pc, frame + 4);
            ok &= saved_eip == (cs_boundary ? code + 1 : code);
            ok &= error == (write_denied ? 7u : read_absent ? 4u : 0u);
            ok &= get32(pc, frame + 8) == 0x1bu &&
                  get32(pc, frame + 16) == (cs_boundary ? initial_esp - 4 : initial_esp) &&
                  get32(pc, frame + 20) == 0x23u;
        }
        if (write_denied || read_absent) ok &= regs.CR2 == stack_linear;
        if (cs_boundary) ok &= get32(pc, stack_data_physical) == 0x76543210u;
        else ok &= get32(pc, stack_data_physical) == 0;
        if (ss_limit) ok &= get32(pc, pt + (stack_linear >> 12) * 4) == 0;
    }
    if (!guest_fault) {
        const u32 loop_eip = code + (base16 ? 11u : o16_b16 ? 15u :
                                    pop_esp || repair || ed_valid || paging_off || cross_ffff ?
                                    2u : 1u);
        ok &= regs.CS == 0x1b && regs.EIP == loop_eip;
    }
    std::printf("stack-guard %.*s: guard3=%llu EIP=%08x ESP=%08x faults=%llu %s\n",
        int(scenario.size()), scenario.data(),
        static_cast<unsigned long long>(selected[3]), regs.EIP, regs.ESP,
        static_cast<unsigned long long>(s.faults_after - s.faults_before),
        ok ? "PASS" : "FAIL");
    if (!el1::shutdown()) ok = false;
    el1::remove_pc_memory();
    machine.reset();
    return ok ? 0 : 1;
}
}

int main(int argc, char **argv) {
    if (argc != 2 || !el1::prepare_pc_memory()) return 2;
    int result = 1;
    std::thread worker([&] { result = run(argv[1]); });
    worker.join();
    return result;
}
