// Pentium II board straps and backside-L2 diagnostics through real EL1 guest MSRs.
// Run as `el1-p2-msr-tests ci` and `el1-p2-msr-tests native`.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "component/cpu/x86/x86_p6_l2.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

namespace {
constexpr u32 gdt = 0x4000, idt = 0x5000, handler = 0x8000;
constexpr u32 first_code = 0x10000, output = 0x40000, stack = 0x50000;
constexpr u32 marker = output, result_lo = output + 4, result_hi = output + 8;
constexpr u32 fault_ip = output + 12, fault_error = output + 16;
constexpr u32 deadline_tag = 0x50324d53; // "P2MS", private to this fixture.
void deadline_event(void *, u64, u64, u32) {}

void put32(PC::core &pc, u32 address, u32 value) {
    std::memcpy(pc.ram_at(address), &value, sizeof value);
}

u32 get32(PC::core &pc, u32 address) {
    u32 value{};
    std::memcpy(&value, pc.ram_at(address), sizeof value);
    return value;
}

struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b) { bytes.insert(bytes.end(), b); }
    void imm(u32 v) { for (u32 n = 0; n < 4; ++n) bytes.push_back(v >> (8 * n)); }
    void store_eax(u32 address) { emit({0xa3}); imm(address); }
    void store_edx(u32 address) { emit({0x89, 0x15}); imm(address); }
    void store_imm(u32 address, u32 value) {
        emit({0xc7, 0x05}); imm(address); imm(value);
    }
};

void install_fault_handler(PC::core &pc) {
    const std::array<u64, 3> descriptors = {
        0, 0x00cf9a000000ffffull, 0x00cf92000000ffffull
    };
    std::memcpy(pc.ram_at(gdt), descriptors.data(), sizeof descriptors);
    const u64 gate = (handler & 0xffffu) | (u64{8} << 16) |
        (u64{0x8e} << 40) | (u64{handler >> 16} << 48);
    std::memcpy(pc.ram_at(idt + 13 * 8), &gate, sizeof gate);
    program p;
    p.store_eax(result_lo);                    // Preserve the operands on #GP.
    p.store_edx(result_hi);
    p.emit({0x8b, 0x44, 0x24, 0x04});          // Faulting EIP follows error code.
    p.store_eax(fault_ip);
    p.emit({0x8b, 0x04, 0x24});                // #GP error code.
    p.store_eax(fault_error);
    p.store_imm(marker, 2);
    p.emit({0xeb, 0xfe});
    std::memcpy(pc.ram_at(handler), p.bytes.data(), p.bytes.size());
}

struct observation {
    u64 value{};
    u32 marker{}, ip{}, error{}, expected_ip{};
    u64 native_entries{};
};

struct fixture {
    PC::core &pc;
    bool native{};
    u32 next_code{first_code};
    u32 checks{}, failures{};

    bool check(bool ok, const char *what, u32 msr = 0, u64 value = 0) {
        ++checks;
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "P2 MSR %s: %s msr=%03x value=%016llx\n",
                native ? "native" : "ci", what, msr,
                static_cast<unsigned long long>(value));
        }
        return ok;
    }

    observation execute(u32 msr, u64 input, bool write) {
        const u32 entry = next_code;
        next_code += 0x100; // Each access has a distinct immutable code identity.
        program p;
        p.emit({0xbd}); p.imm(64);             // MOV EBP,64
        p.emit({0x47, 0x4d, 0x75, 0xfc});      // INC EDI; DEC EBP; JNZ warm
        p.emit({0xb9}); p.imm(msr);            // MOV ECX,index
        p.emit({0xb8}); p.imm(static_cast<u32>(input));
        p.emit({0xba}); p.imm(static_cast<u32>(input >> 32));
        const u32 instruction = entry + p.bytes.size();
        p.emit({0x0f, static_cast<u8>(write ? 0x30 : 0x32)});
        p.store_eax(result_lo);
        p.store_edx(result_hi);
        p.store_imm(marker, 1);
        p.emit({0xeb, 0xfe});
        std::memcpy(pc.ram_at(entry), p.bytes.data(), p.bytes.size());
        std::memset(pc.ram_at(output), 0xff, 20);
        pc.cpu.visit([&](auto &cpu) {
            cpu.regs = X86::REGS{};
            cpu.regs.F.unpack(2);
            cpu.regs.EIP = entry;
            cpu.regs.ESP = stack + 0x1000;
            cpu.regs.CS = 8;
            cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x10;
            cpu.regs.CR0 = 1;                 // Protected mode, ring 0, paging off.
            cpu.regs.GDTR.base = gdt;
            cpu.regs.GDTR.limit = 3 * 8 - 1;
            cpu.regs.IDTR.base = idt;
            cpu.regs.IDTR.limit = 14 * 8 - 1;
            for (auto &seg : cpu.segd) {
                seg.base = 0;
                seg.limit = 0xffffffff;
                seg.db = seg.wr = seg.valid = seg.flat = seg.flat_write = true;
                seg.pl = 0;
            }
            cpu.rf_pending_clear = false;
            cpu.halted = cpu.shutdown = false;
            cpu.native_mask_refresh();
        });
        const auto before = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().entries_native;
        });
        // The PC scheduler owns guest fault recovery and serializing WRMSR
        // reentry. Its ordinary run_for_cycles budget can overshoot to a
        // distant device event and carry the resulting negative debt into the
        // next access. Give each access a real deadline event instead.
        for (u32 attempt = 0; attempt < 8 && get32(pc, marker) == 0xffffffffu;
             ++attempt) {
            pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 20'000, 0,
                nullptr, deadline_event, nullptr, deadline_tag);
            pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(deadline_tag);
        }
        observation result;
        result.marker = get32(pc, marker);
        result.value = u64{get32(pc, result_hi)} << 32 | get32(pc, result_lo);
        result.ip = get32(pc, fault_ip);
        result.error = get32(pc, fault_error);
        result.expected_ip = instruction;
        result.native_entries = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().entries_native;
        }) - before;
        if (result.marker == 0xffffffffu)
            std::fprintf(stderr,
                "P2 MSR stalled msr=%03x write=%u entry=%x eip=%x master=%llu native-entries=%llu\n",
                msr, write, entry, pc.cpu.regs().EIP,
                static_cast<unsigned long long>(pc.clock.master_cycles),
                static_cast<unsigned long long>(result.native_entries));
        return result;
    }

    observation access(u32 msr, u64 input, bool write, bool fault = false) {
        std::optional<X86::p6_l2_state> before_l2;
        std::optional<X86::p6_poweron_state> before_poweron;
        if (fault) pc.cpu.visit([&](auto &cpu) {
            before_l2 = cpu.p6_l2;
            before_poweron = cpu.p6_poweron;
        });
        auto result = execute(msr, input, write);
        check(result.marker == (fault ? 2u : 1u),
            fault ? "expected #GP(0)" : "unexpected fault or incomplete guest access", msr, input);
        if (fault) {
            check(result.ip == result.expected_ip && result.error == 0,
                "#GP must point at the MSR instruction with error code zero", msr, result.ip);
            check(result.value == input,
                "fault must preserve EAX and EDX operands", msr, result.value);
            check(pc.cpu.visit([&](auto &cpu) {
                return cpu.p6_l2 == *before_l2 && cpu.p6_poweron == *before_poweron;
            }), "fault must not mutate either MSR state", msr, input);
        }
        return result;
    }

    void read(u32 msr, u64 expected) {
        const auto r = access(msr, 0xdeadbeef12345678ull, false);
        check(r.marker == 1 && r.value == expected, "readback mismatch", msr, r.value);
    }

    void write(u32 msr, u64 value) { access(msr, value, true); }

    void command(u32 address, u32 control) {
        write(0x116, address);
        write(0x119, control);
        write(0x11a, 0);
        read(0x11b, 0); // Synchronous command has cleared BUSY.
    }

    void write_line(u32 address, u32 way, const std::array<u64, 4> &data, u64 ecc) {
        for (u32 n = 0; n < 4; ++n) write(0x88 + n, data[n]);
        write(0x118, ecc);
        command(address, (way << 8) | 0x1c); // TWW
    }

    void read_line(u32 address, u32 way, const std::array<u64, 4> &data, u64 ecc) {
        command(address, (way << 8) | 0x0e); // TRR
        read(0x119, (way << 8) | (way << 10) | 0x0e);
        for (u32 n = 0; n < 4; ++n) read(0x88 + n, data[n]);
        read(0x118, ecc);
    }

    void control_register(u32 index, u32 expected) {
        command(index << 5, 2); // CR read
        const auto r = access(0x116, 0, false);
        check(r.marker == 1 && ((r.value >> 21) & 0xff) == expected,
            "cache control register mismatch", index, r.value);
    }

    void run() {
        // 450 MHz Pentium II on the modeled 100 MHz bus: physical RESET pins
        // are read-only, software standby bits are writable, reserved bits #GP.
        read(0x2a, 0x05880000);
        write(0x2a, 0x05880002);
        read(0x2a, 0x05880002);
        write(0x2a, 0x05c00002); // Attempt to replace read-only ratio pins.
        read(0x2a, 0x05880002);
        access(0x2a, 0x05880003, true, true);
        access(0x2a, 0x0000000105880002ull, true, true);
        read(0x2a, 0x05880002);

        read(0x11e, 0x00304400); // 512 KiB, four ways, disabled initially.
        write(0x11e, 0x00304500);
        read(0x11e, 0x00304500);
        write(0x11e, 0x00b04500); // Hardware-disable status cannot be written.
        read(0x11e, 0x00304500);
        access(0x11e, 0x00384500, true, true); // Reserved bit 19.
        access(0x11e, 0x00306500, true, true); // Invalid size encoding.
        read(0x11e, 0x00304500);
        control_register(0, 0);
        control_register(2, 3); // Four-way cartridge.
        control_register(3, 3); // 4 GiB physical tag range.
        control_register(4, 0);
        command((4u << 5) | (0x5au << 21), 3); // CR write then readback.
        control_register(4, 0x5a);

        // Each way holds 128 KiB. Address 0x20000 aliases zero within a way;
        // 0x8000 occupies another set, and identical set addresses in other
        // ways remain independent. All four 64-bit chunks and ECC round-trip.
        constexpr std::array<u64, 4> a{0x0123456789abcdefull, 0xfedcba9876543210ull,
            0xa55a5aa51234abcdull, 0x0011223344556677ull};
        constexpr std::array<u64, 4> b{0x1111111122222222ull, 0x3333333344444444ull,
            0x5555555566666666ull, 0x7777777788888888ull};
        constexpr std::array<u64, 4> c{0xdeadbeefcafebabeull, 0x0f1e2d3c4b5a6978ull,
            0x80ff0080ff0080ffull, 0x1020304050607080ull};
        write_line(0, 0, a, 0x31415926);
        write_line(0x8000, 0, b, 0x27182818);
        read_line(0, 0, a, 0x31415926);
        read_line(0x8000, 0, b, 0x27182818);
        for (u32 way = 1; way < 4; ++way)
            write_line(0, way, b, 0xabc00000u + way);
        write_line(0x20000, 0, c, 0x16180339);
        read_line(0, 0, c, 0x16180339);
        read_line(0x8000, 0, b, 0x27182818);
        for (u32 way = 1; way < 4; ++way)
            read_line(0, way, b, 0xabc00000u + way);

        // Unlike Award's invalid-tag TWW(1C), TWW(1E) writes a valid MESI
        // state. TRR reports hit, state and way; a different tag on the same
        // 128 KiB physical index still returns data but clears hit.
        for (u32 n = 0; n < 4; ++n) write(0x88 + n, a[n]);
        write(0x118, 0x42424242);
        command(0x4000, (2u << 8) | 0x1e);
        command(0x4000, (2u << 8) | 0x0e);
        read(0x119, 0x20000 | (2u << 14) | (2u << 10) | (2u << 8) | 0x0e);
        command(0x24000, (2u << 8) | 0x0e);
        read(0x119, (2u << 14) | (2u << 10) | (2u << 8) | 0x0e);
        for (u32 n = 0; n < 4; ++n) read(0x88 + n, a[n]);
        read(0x118, 0x42424242);

        access(0x116, 1ull << 36, true, true);
        access(0x116, 1, true, true); // Address low three bits are reserved.
        access(0x119, 1ull << 22, true, true);
        access(0x11a, 1, true, true);
        access(0x11a, 0, false, true);  // Trigger is write-only.
        access(0x11b, 0, true, true);   // BUSY is read-only.
        write(0x119, 0x01);
        access(0x11a, 0, true, true);   // Unsupported command.
        read(0x11e, 0x00304500);

        u64 compiles{}, entries{};
        pc.cpu.visit([&](auto &cpu) {
            const auto debug = cpu.native_debug();
            compiles = debug.compiles;
            entries = debug.entries_native;
        });
        check(native ? compiles > 0 && entries > 0 :
                       compiles == 0 && entries == 0,
            "surrounding guest loop must use the selected execution tier");
        std::printf("EL1 P2 MSR tier=%s checks=%u failures=%u compiles=%llu entries=%llu %s\n",
            native ? "native" : "ci", checks, failures,
            static_cast<unsigned long long>(compiles),
            static_cast<unsigned long long>(entries),
            failures ? "FAIL" : "PASS");
    }
};

int payload(void *arg) {
    auto &test = *static_cast<fixture *>(arg);
    if (test.native) test.pc.cpu.visit([](auto &cpu) { cpu.set_native_enabled(true); });
    test.run();
    return test.failures ? 1 : 0;
}

int run(bool native) {
    system_config cfg{};
    cfg.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    cfg.pc_bios = 1; // Compatible board, existing Bochs modern BIOS.
    cfg.pc_ram_mb = 16;
    cfg.pc_cpu_mhz = 450;
    cfg.pc_execution.native = native;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    auto pc = std::make_unique<PC::core>(cfg);
    pc->reset();
    pc->scheduler.run.func[1] = pc->scheduler.run.func[0];
    // The compatible board does not define a P6 bus strap. Give this isolated
    // CPU fixture the same physical 450/100 pins as the BX6 profile.
    if (!pc->cpu.visit([](auto &cpu) { return cpu.p6_poweron.configure(450, 100); }))
        return 5;
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 3;
    install_fault_handler(*pc);
    fixture test{*pc, native};
    X86::host_mmu::flush();
    const int result = el1::enter(payload, &test);
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return clean ? result : 4;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 2 || (std::string_view(argv[1]) != "ci" &&
                      std::string_view(argv[1]) != "native")) {
        std::fprintf(stderr, "usage: el1-p2-msr-tests ci|native\n");
        return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(std::string_view(argv[1]) == "native"); });
    worker.join();
    return result;
}
