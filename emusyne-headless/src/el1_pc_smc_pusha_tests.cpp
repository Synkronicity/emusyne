// PUSHA's first store overlaps its compiled source, so native hands the
// instruction to CI before that store commits. A later piece takes a guest
// page fault; preceding stores must commit exactly once.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace {
constexpr u32 pd = 0x1000, pt = 0x2000, gdt = 0x4000, idt = 0x5000;
constexpr u32 tss = 0x7000, kernel_stack = 0xb000;
constexpr u32 absent = 0x11000, entry = absent - 24, pusha = absent - 8;
constexpr u32 warm_stack = 0x18040, handler = 0x21000, done = 0x30000;
constexpr u32 entry_esp = absent + 20;
constexpr u32 edi_value = 0x93827160, esi_value = 0x4b5c6d7e;
constexpr u32 ebp_value = 0x13579bdf, initial_ebx = 0x20;

void put32(PC::core &pc, u32 address, u32 value) {
    std::memcpy(pc.ram_at(address), &value, sizeof value);
}

u32 get32(PC::core &pc, u32 address) {
    u32 value{};
    std::memcpy(&value, pc.ram_at(address), sizeof value);
    return value;
}

void advance(PC::core &pc) {
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 20'000, 0, nullptr,
        [](void *, u64, u64, u32) {}, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
}

struct state {
    PC::core *pc{};
    bool native{}, direct{};
    u64 native_before{}, native_after{}, bails_before{}, bails_after{};
    u64 faults_before{}, faults_after{};
};
int payload(void *opaque) {
    auto &s = *static_cast<state *>(opaque);
    auto &pc = *s.pc;
    const auto initial = pc.cpu.regs();
    // Compile and run this exact byte image with a safe stack. The fault run
    // below must enter the already-published native artifact, not first-use CI.
    for (u32 trial = 0; trial < 16; ++trial) {
        pc.cpu.regs() = initial;
        pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
        advance(pc);
        if (pc.cpu.regs().EIP != done || pc.cpu.regs().EBX != initial_ebx + 1 ||
            pc.cpu.regs().ESP != warm_stack - 32) return 10;
        s.native_before = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().entries_native;
        });
        s.direct = pc.cpu.visit([](auto &cpu) {
            return cpu.native_host_dispatch_prefix_owner_is_direct(entry, true);
        });
        if (!s.native || (trial != 0 && s.native_before && s.direct)) break;
    }
    if (s.native && (!s.native_before || !s.direct)) return 11;
    if (!pc.cpu.visit([](auto &cpu) {
            return cpu.host_mmu_physical_is_code(entry);
        })) return 12;

    pc.cpu.regs() = initial;
    pc.cpu.regs().ESP = entry_esp;
    pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
    s.bails_before = pc.cpu.visit([](auto &cpu) {
        return cpu.native_checked_write_bails;
    });
    s.faults_before = el1::get_resident_memory_stats().faults;
    advance(pc);
    s.faults_after = el1::get_resident_memory_stats().faults;
    s.native_after = pc.cpu.visit([](auto &cpu) {
        return cpu.native_debug().entries_native;
    });
    s.bails_after = pc.cpu.visit([](auto &cpu) {
        return cpu.native_checked_write_bails;
    });
    return 0;
}

int run(bool native) {
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution = {.native = native, .asynchronous = false,
                           .hot_threshold = 0, .shared_cfg = false};
    auto machine = std::make_unique<PC::core>(config);
    auto &pc = *machine;
    pc.reset();
    pc.scheduler.run.func[1] = pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 3;

    put32(pc, pd, pt | 7);
    for (u32 page = 0; page < 1024; ++page)
        put32(pc, pt + page * 4, (page << 12) | 0x67);
    put32(pc, pt + (absent >> 12) * 4, 0); // fourth PUSHA piece faults
    std::memset(pc.ram_at(absent), 0xa5, 4096);
    const u64 kernel_code = 0x00cf9a000000ffffull;
    const u64 kernel_data = 0x00cf92000000ffffull;
    const u64 user_code = 0x00cffa000000ffffull;
    const u64 user_data = 0x00cff2000000ffffull;
    std::memcpy(pc.ram_at(gdt + 0x08), &kernel_code, 8);
    std::memcpy(pc.ram_at(gdt + 0x10), &kernel_data, 8);
    std::memcpy(pc.ram_at(gdt + 0x18), &user_code, 8);
    std::memcpy(pc.ram_at(gdt + 0x20), &user_data, 8);
    const u8 tss_descriptor[]{0xff, 0, 0, 0x70, 0, 0x89, 0, 0};
    std::memcpy(pc.ram_at(gdt + 0x28), tss_descriptor, sizeof tss_descriptor);
    put32(pc, tss + 4, kernel_stack);
    const u16 ss0 = 0x10;
    std::memcpy(pc.ram_at(tss + 8), &ss0, sizeof ss0);
    const u64 gate = (handler & 0xffffu) | (u64{0x08} << 16) |
                     (u64{0x8e} << 40) | (u64{handler >> 16} << 48);
    std::memcpy(pc.ram_at(idt + 14 * 8), &gate, sizeof gate);
    const u8 handler_code[]{0xba, 14, 0, 0, 0, 0xeb, 0xfe}; // EDX=#PF; stop
    std::memcpy(pc.ram_at(handler), handler_code, sizeof handler_code);
    pc.ram_at(done)[0] = 0xeb; pc.ram_at(done)[1] = 0xfe;

    // Entry is 24 bytes below the missing page. PUSHA is 16 bytes after entry,
    // and its first dword at absent-12 overwrites the MOV EBP immediate.
    // The next two dwords overwrite PUSHA/JMP bytes. CI completes the PUSHA
    // after native hands off at its first store, until the fourth piece faults.
    u8 code[22]{};
    u32 n = 0;
    code[n++] = 0x43; // INC EBX: distinguishes a replayed prefix
    const auto mov = [&](u8 opcode, u32 value) {
        code[n++] = opcode;
        std::memcpy(code + n, &value, 4); n += 4;
    };
    mov(0xbf, edi_value); mov(0xbe, esi_value); mov(0xbd, ebp_value);
    code[n++] = 0x60; // PUSHA at absent-8
    code[n++] = 0xe9;
    const u32 after_jump = entry + n + 4;
    const u32 displacement = done - after_jump;
    std::memcpy(code + n, &displacement, 4); n += 4;
    if (n != sizeof code) return 4;
    std::memcpy(pc.ram_at(entry), code, sizeof code);

    pc.cpu.visit([&](auto &cpu) {
        cpu.regs = X86::REGS{}; cpu.regs.F.unpack(2);
        cpu.regs.EIP = entry; cpu.regs.ESP = warm_stack;
        cpu.regs.EBX = initial_ebx;
        cpu.regs.CS = 0x1b;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x23;
        cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = pd;
        cpu.regs.GDTR.base = gdt; cpu.regs.GDTR.limit = 0x2f;
        cpu.regs.IDTR.base = idt; cpu.regs.IDTR.limit = 0x7ff;
        cpu.regs.TR.sel = 0x28; cpu.regs.TR.base = tss; cpu.regs.TR.limit = 0xff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffffffffu; seg.db = true;
            seg.wr = seg.valid = true; seg.ed = false;
            seg.flat = seg.flat_write = true; seg.pl = 3;
        }
        cpu.halted = cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    state s{&pc, native};
    const int result = el1::enter(payload, &s);
    const auto &regs = pc.cpu.regs();
    const u32 frame = regs.ESP;
    const bool frame_valid = frame >= kernel_stack - 0x1000 && frame <= kernel_stack - 24;
    const u32 saved_eip = frame_valid ? get32(pc, frame + 4) : 0;
    const u32 saved_esp = frame_valid ? get32(pc, frame + 16) : 0;
    const bool ok = result == 0 && frame_valid && regs.EDX == 14 &&
        regs.CS == 0x08 && regs.SS == 0x10 && regs.EIP == handler + 5 &&
        regs.CR2 == absent && saved_eip == pusha && saved_esp == entry_esp &&
        get32(pc, frame) == 6 && // user write to absent page
        get32(pc, absent - 12) == edi_value &&
        get32(pc, absent - 8) == esi_value &&
        get32(pc, absent - 4) == ebp_value &&
        get32(pc, absent) == 0xa5a5a5a5u &&
        regs.EBX == initial_ebx + 1 &&
        s.faults_after > s.faults_before &&
        s.bails_after - s.bails_before == static_cast<u64>(native) &&
        (!native || (s.native_after > s.native_before && s.direct));
    std::printf("SMC PUSHA tier=%s result=%d saved-eip=%08x saved-esp=%08x "
                "cr2=%08x ebx=%08x words=%08x/%08x/%08x faults=%llu "
                "native=%llu code-bails=%llu %s\n",
                native ? "native" : "ci", result, saved_eip, saved_esp,
                regs.CR2, regs.EBX, get32(pc, absent - 12), get32(pc, absent - 8),
                get32(pc, absent - 4),
                static_cast<unsigned long long>(s.faults_after - s.faults_before),
                static_cast<unsigned long long>(s.native_after - s.native_before),
                static_cast<unsigned long long>(s.bails_after - s.bails_before),
                ok ? "PASS" : "FAIL");
    bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    machine.reset();
    return ok && shutdown ? 0 : 1;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 2 || !el1::prepare_pc_memory()) return 2;
    const bool native = std::strcmp(argv[1], "native") == 0;
    if (!native && std::strcmp(argv[1], "ci") != 0) return 2;
    int result = 1;
    std::thread worker([&] { result = run(native); });
    worker.join();
    return result;
}
