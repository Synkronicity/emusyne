// Real PC I/O wait charges through EL1 cached CI and native execution.
#include <cstdlib>
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
constexpr u32 code = 0x10000, data = 0x40000, output = 0x50000, stack = 0x60000;
constexpr u32 deadline_tag = 0x494f5754; // IOWT
void deadline_event(void *, u64, u64, u32) {}

u32 get32(PC::core &pc, u32 address) {
    u32 value{};
    std::memcpy(&value, pc.ram_at(address), 4);
    return value;
}

u64 get64(PC::core &pc, u32 address) {
    return u64{get32(pc, address + 4)} << 32 | get32(pc, address);
}

u64 distance(u64 a, u64 b) { return a > b ? a - b : b - a; }

// Test-only alias: EEh reads the same device byte as 61h, without entering
// the timed PC bus thunk. Both measurements execute the same guest code owner.
X86::x86_in8_t original_in8{};
std::array<u64, 128> port61_read_times{};
u32 port61_read_count{};
bool record_port61_reads{};
u8 alias_in8(void *ptr, u16 port) {
    auto &pc = *static_cast<PC::core *>(ptr);
    if (port == 0xee) return pc.io_read8(0x61);
    const u8 value = original_in8(ptr, port);
    if (record_port61_reads && port == 0x61 &&
        port61_read_count < port61_read_times.size())
        port61_read_times[port61_read_count++] = pc.clock.now();
    return value;
}

struct event_observation { u64 actual{}; u32 reads{}; };
void observed_event(void *ptr, u64, u64 actual, u32) {
    auto &event = *static_cast<event_observation *>(ptr);
    event.actual = actual;
    event.reads = port61_read_count;
}

struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b) { bytes.insert(bytes.end(), b); }
    void imm(u32 v) { for (u32 n = 0; n < 4; ++n) bytes.push_back(v >> (8 * n)); }
    void store_eax(u32 address) { emit({0xa3}); imm(address); }
    void store_edx(u32 address) { emit({0x89, 0x15}); imm(address); }
    void mov_dx(u32 port) { emit({0xba}); imm(port); }
    void out_al(u32 port, u8 value) {
        mov_dx(port); emit({0xb0, value, 0xee});
    }

    void done() {
        emit({0xc7, 0x05}); imm(output + 16); imm(1);
        emit({0xeb, 0xfe});
    }

    void jnz(u32 target) {
        emit({0x75, static_cast<u8>(static_cast<i32>(target) -
                                   static_cast<i32>(bytes.size() + 2))});
    }
};

enum class operation : u8 { in, out, ins, outs };
program timed_program(operation op, u8 width, u32 count) {
    program p;
    p.emit({0x0f, 0x31}); // RDTSC; preserve both halves before DX <- BX.
    p.store_eax(output); p.store_edx(output + 4);
    p.emit({0x89, 0xda, 0xb9}); p.imm(count); // MOV EDX,EBX; MOV ECX,count
    if (op == operation::in || op == operation::out) {
        const u32 loop = p.bytes.size();
        const u8 opcode = op == operation::in ? (width == 1 ? 0xec : 0xed)
                                                : (width == 1 ? 0xee : 0xef);
        if (width == 2) p.emit({0x66});
        p.emit({opcode, 0x49}); // I/O, DEC ECX, JNZ loop
        p.jnz(loop);
    } else {
        if (width == 2) p.emit({0xf3, 0x66});
        else p.emit({0xf3});
        p.emit({static_cast<u8>(op == operation::ins
                                  ? (width == 1 ? 0x6c : 0x6d)
                                  : (width == 1 ? 0x6e : 0x6f))});
    }
    p.emit({0x0f, 0x31});
    p.store_eax(output + 8); p.store_edx(output + 12);
    p.done();
    return p;
}

program poll_program() {
    program p;
    p.emit({0x89, 0xda, 0x31, 0xc9}); // MOV EDX,EBX; XOR ECX,ECX.
    const u32 loop = p.bytes.size();
    p.emit({0xec, 0xa8, 0x10, 0x41}); // IN AL,DX; TEST AL,10h; INC ECX.
    p.emit({0xeb, static_cast<u8>(static_cast<i32>(loop) -
                                   static_cast<i32>(p.bytes.size() + 2))});
    return p;
}

program pit_program(u8 reload) {
    program p;
    p.out_al(0x61, 0);       // Stop PIT channel 2, including speaker gate.
    p.out_al(0x43, 0x90);    // Channel 2, low byte only, mode 0.
    p.out_al(0x42, reload);
    p.out_al(0xeb, 0);       // Board delay before and after the latch.
    p.out_al(0x43, 0x80);
    p.out_al(0xeb, 0);
    p.mov_dx(0x42); p.emit({0xec, 0x0f, 0xb6, 0xc0}); // IN AL,DX; MOVZX EAX,AL.
    p.store_eax(output);
    p.done();
    return p;
}

struct fixture {
    PC::core &pc;
    bool native{}, governed{};
    u32 checks{}, failures{};
    std::array<char, 64> case_name{};
    void check(bool ok, const char *message, u64 observed = 0) {
        ++checks;
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "PC I/O wait %s/%s %s: %s (%llu)\n",
                native ? "native" : "ci", governed ? "75/450" : "fixed450",
                case_name.data(), message, static_cast<unsigned long long>(observed));
        }
    }

    void state(u32 entry, u16 port) {
        std::memset(pc.ram_at(output), 0xff, 20);
        std::memset(pc.ram_at(data), 0x5a, 256);
        pc.cpu.visit([&](auto &cpu) {
            cpu.regs = X86::REGS{};
            cpu.regs.F.unpack(2);
            cpu.regs.EIP = entry;
            cpu.regs.ESP = stack + 0x1000;
            cpu.regs.EBX = port;
            cpu.regs.EDX = port;
            cpu.regs.EAX = 0x12345678;
            cpu.regs.ESI = cpu.regs.EDI = data;
            cpu.regs.CS = 8;
            cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 0x10;
            cpu.regs.CR0 = 1; // Flat protected mode, ring 0, paging off.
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
    }

    void run_to_marker() {
        for (u32 attempt = 0; attempt < 4 && get32(pc, output + 16) != 1; ++attempt) {
            const u64 deadline = pc.clock.master_cycles + pc.clock.master_duration_for_cpu(20'000);
            pc.scheduler.only_add_abs_w_tag(deadline, 0, nullptr, deadline_event,
                                             nullptr, deadline_tag);
            pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(deadline_tag);
        }
        check(get32(pc, output + 16) == 1, "guest program reached marker");
    }

    u64 measure(u32 entry, u16 port) {
        state(entry, port);
        run_to_marker();
        return get64(pc, output + 8) - get64(pc, output);
    }
    struct poll_sample {
        u64 iterations{}, cpu_ticks{}, board_ticks{}, tsc_ticks{}, host_ns{}, compiles{}, entries{};
        u64 gui_cpu_ticks{};
        bool gui_cpu_valid{};
    };
    poll_sample poll(u32 entry, u16 port, u64 board_duration) {
        state(entry, port);
        pc.cpu.regs().ECX = 0;
        const u64 board_before = pc.clock.master_cycles;
        const u64 cpu_before = pc.clock.cpu_cycles;
        const auto before = pc.cpu.visit([](auto &cpu) {
            return std::tuple{cpu.timestamp_cycles(cpu.cpu_clock()),
                              cpu.native_debug().compiles, cpu.native_debug().entries_native};
        });
        framevars frame_before{};
        pc.get_framevars(frame_before);
        const auto host_before = std::chrono::steady_clock::now();
        pc.scheduler.only_add_abs_w_tag(board_before + board_duration, 0, nullptr,
                                         deadline_event, nullptr, deadline_tag);
        pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(deadline_tag);
        const auto host_after = std::chrono::steady_clock::now();
        framevars frame_after{};
        pc.get_framevars(frame_after);
        const auto after = pc.cpu.visit([](auto &cpu) {
            return std::tuple{cpu.timestamp_cycles(cpu.cpu_clock()),
                              cpu.native_debug().compiles, cpu.native_debug().entries_native};
        });
        return {pc.cpu.regs().ECX, pc.clock.cpu_cycles - cpu_before,
                pc.clock.master_cycles - board_before, std::get<0>(after) - std::get<0>(before),
                static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    host_after - host_before).count()), std::get<1>(after) - std::get<1>(before),
                std::get<2>(after) - std::get<2>(before),
                frame_after.cpu_cycle - frame_before.cpu_cycle,
                frame_before.cpu_cycle_valid && frame_after.cpu_cycle_valid};
    }

    void print_poll(u32 mhz, const char *name, const poll_sample &s) {
        const double host_ns = static_cast<double>(s.host_ns ? s.host_ns : 1);
        const double actual_eq_mhz = 1000.0 * s.cpu_ticks / host_ns;
        const double target_board_eq_mhz = 450.0 * s.board_ticks / host_ns;
        std::printf("EL1 port61 poll %s %uMHz iter=%llu cpu=%llu board_ns=%llu "
                    "tsc=%llu host_ms=%.3f cpu_eqMHz=%.1f target_board_eqMHz=%.1f\n",
            name, mhz, static_cast<unsigned long long>(s.iterations),
            static_cast<unsigned long long>(s.cpu_ticks),
            static_cast<unsigned long long>(s.board_ticks),
            static_cast<unsigned long long>(s.tsc_ticks), host_ns / 1'000'000.0,
            actual_eq_mhz, target_board_eq_mhz);
    }

    void poll_and_short_event() {
        if (!governed) return; // This comparison needs the 1 GHz board domain.
        constexpr u32 poll_site = code + 0x4000, rep_site = poll_site + 0x100;
        const auto loop = poll_program();
        std::memcpy(pc.ram_at(poll_site), loop.bytes.data(), loop.bytes.size());
        pc.cpu.visit([](auto &cpu) {
            original_in8 = cpu.bus_access[0].in8;
            cpu.bus_access[0].in8 = &alias_in8;
        });
        for (u32 mhz : {75u, 150u, 450u}) {
            const u64 tsc_before = pc.cpu.visit([](auto &cpu) {
                return cpu.timestamp_cycles(cpu.cpu_clock());
            });
            pc.clock.set_effective_cpu_hz(u64{mhz} * 1'000'000);
            pc.cpu.visit([&](auto &cpu) { cpu.set_timestamp_rate(mhz); });
            check(pc.cpu.visit([](auto &cpu) {
                return cpu.timestamp_cycles(cpu.cpu_clock());
            }) == tsc_before, "rate change preserves TSC epoch");
            // Exclude first-use decode/JIT compilation from both host timings.
            (void)poll(poll_site, 0xee, 100'000);
            (void)poll(poll_site, 0x61, 100'000);
            std::snprintf(case_name.data(), case_name.size(), "poll %uMHz", mhz);
            const auto alias = poll(poll_site, 0xee, 50'000'000);
            const auto timed = poll(poll_site, 0x61, 50'000'000);
            print_poll(mhz, "untimed-alias", alias);
            print_poll(mhz, "timed-61h", timed);
            check(!alias.compiles && !timed.compiles,
                  "measurements exclude native compilation");
            check(native ? alias.entries > 0 && timed.entries > 0
                         : alias.entries == 0 && timed.entries == 0,
                  "measured polling loops execute the selected tier", timed.entries);
            check(alias.gui_cpu_valid && timed.gui_cpu_valid &&
                  alias.gui_cpu_ticks == alias.cpu_ticks &&
                  timed.gui_cpu_ticks == timed.cpu_ticks,
                  "GUI CPU counter equals measured scheduler CPU ticks", timed.gui_cpu_ticks);
            check(alias.board_ticks >= 50'000'000 && timed.board_ticks >= 50'000'000 &&
                  alias.board_ticks <= 50'005'000 && timed.board_ticks <= 50'005'000,
                  "both loops run the same requested board interval", timed.board_ticks);
            for (const auto &sample : {alias, timed}) {
                const u64 expected_cpu = sample.board_ticks * mhz / 1000;
                const u64 expected_tsc = sample.board_ticks * 450 / 1000;
                check(distance(sample.cpu_ticks, expected_cpu) <= 5'000,
                      "CPU ticks follow effective MHz over board time", sample.cpu_ticks);
                check(distance(sample.tsc_ticks, expected_tsc) <= 10'000,
                      "TSC ticks follow 450 MHz target over board time", sample.tsc_ticks);
            }
            check(timed.iterations > 0 && timed.iterations < alias.iterations,
                  "ISA wait reduces polling iterations over the board interval",
                  timed.iterations);
        }

        // Start just before a refresh edge. The short event falls inside the
        // REP: its early reads must not pin every later read to that event time.
        constexpr u64 refresh_half = PC::CLOCK::BOARD_HZ * 18 / 1'193'182;
        pc.clock.set_effective_cpu_hz(75'000'000);
        pc.cpu.visit([](auto &cpu) { cpu.set_timestamp_rate(75); });
        pc.scheduler.clear();
        pc.scheduler.cycles_left_to_run = 0;
        const u64 edge = ((pc.clock.master_cycles + 105'000) / refresh_half + 1) * refresh_half;
        const u64 start = edge - 5'000;
        pc.clock.master_cycles = start;
        pc.clock.cpu_cycles = pc.clock.cpu_target_at(start);
        pc.cpu.visit([&](auto &cpu) { cpu.cycles = pc.clock.cpu_cycles; });
        const auto rep = timed_program(operation::ins, 1, 64);
        std::memcpy(pc.ram_at(rep_site), rep.bytes.data(), rep.bytes.size());
        std::snprintf(case_name.data(), case_name.size(), "short-event REP INSB 61h");
        state(rep_site, 0x61);
        port61_read_count = 0;
        record_port61_reads = true;
        event_observation event{};
        pc.scheduler.only_add_abs(start + 2'000, 0, &event, observed_event, nullptr);
        pc.scheduler.only_add_abs_w_tag(start + 100'000, 0, nullptr, deadline_event,
                                         nullptr, deadline_tag);
        pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(deadline_tag);
        record_port61_reads = false;
        check(get32(pc, output + 16) == 1 && port61_read_count == 64,
              "REP completed all 64 device reads", port61_read_count);
        const u8 *bytes = pc.ram_at(data);
        check((bytes[0] & 0x10) != (bytes[10] & 0x10),
              "refresh bit changes after wait crosses edge inside REP", bytes[10]);
        bool monotonic = event.actual >= start + 2'000;
        for (u32 n = 1; n < port61_read_count; ++n)
            monotonic &= port61_read_times[n] >= port61_read_times[n - 1];
        if (event.reads && event.reads <= port61_read_count)
            monotonic &= event.actual >= port61_read_times[event.reads - 1];
        if (port61_read_count)
            monotonic &= pc.clock.master_cycles >= port61_read_times[port61_read_count - 1];
        monotonic &= pc.clock.master_cycles >= event.actual;
        check(monotonic, "device and event clocks never move backward", event.actual);

        const u64 tsc_before = pc.cpu.visit([](auto &cpu) {
            return cpu.timestamp_cycles(cpu.cpu_clock());
        });
        pc.clock.set_effective_cpu_hz(150'000'000);
        pc.cpu.visit([](auto &cpu) { cpu.set_timestamp_rate(150); });
        check(pc.cpu.visit([](auto &cpu) {
            return cpu.timestamp_cycles(cpu.cpu_clock());
        }) == tsc_before, "post-boundary rate change preserves TSC");
        const u64 plain = measure(rep_site, 0xee);
        const u64 waited = measure(rep_site, 0x61);
        check(waited - plain == 64 * 432ull,
              "REP wait remains charged once after boundary and rate change",
              waited - plain);
        pc.cpu.visit([](auto &cpu) { cpu.bus_access[0].in8 = original_in8; });
        original_in8 = nullptr;
        pc.clock.set_effective_cpu_hz(75'000'000);
        pc.cpu.visit([](auto &cpu) { cpu.set_timestamp_rate(75); });
    }
    struct step_sample { u32 consumed{}; u64 tsc{}; };
    step_sample step_io(u32 site, u16 port, bool write, bool word = false) {
        if (word) {
            *pc.ram_at(site) = 0x66;
            *pc.ram_at(site + 1) = write ? 0xef : 0xed;
        } else *pc.ram_at(site) = write ? 0xee : 0xec;
        state(site, port);
        pc.cpu.regs().EAX = 0; // Safe 8042/RTC write value.
        pc.cpu.select_bus_access<true>();
        const u64 cycles_before = pc.cpu.visit([](auto &cpu) { return cpu.cycles; });
        const u64 tsc_before = pc.cpu.visit([](auto &cpu) {
            return cpu.timestamp_cycles(cpu.cpu_clock());
        });
        const u32 consumed = pc.cpu.debugger_step_unchecked<true>();
        const u64 cycles_after = pc.cpu.visit([](auto &cpu) { return cpu.cycles; });
        const u64 tsc_after = pc.cpu.visit([](auto &cpu) {
            return cpu.timestamp_cycles(cpu.cpu_clock());
        });
        check(cycles_after - cycles_before == consumed,
              "single I/O step returns its exact CPU-cycle charge", consumed);
        return {consumed, tsc_after - tsc_before};
    }

    void decoded_legacy_ports() {
        constexpr u32 site = code + 0x5000;
        const auto baseline_in = step_io(site, 0xee, false);
        const auto baseline_out = step_io(site, 0xee, true);
        for (u16 port : {u16{0x60}, u16{0x64}}) {
            std::snprintf(case_name.data(), case_name.size(), "KBC %02x",
                          static_cast<unsigned>(port));
            const auto read = step_io(site, port, false);
            const auto write = step_io(site, port, true);
            check(read.tsc - baseline_in.tsc == 432,
                  "KBC read adds eight ISA clocks", read.tsc - baseline_in.tsc);
            check(write.tsc == baseline_out.tsc,
                  "KBC write has no additional ISA wait", write.tsc - baseline_out.tsc);
        }
        const u8 original_cb = pc.bx6.isa[0xcb];
        for (u8 cb : {u8{0}, u8{1}, u8{4}, u8{5}}) {
            pc.bx6.isa[0xcb] = static_cast<u8>((original_cb & ~u8{5}) | cb);
            for (u16 port : {u16{0x70}, u16{0x71}, u16{0x72}, u16{0x73}}) {
                std::snprintf(case_name.data(), case_name.size(),
                              "RTC CBh=%02x port=%02x", static_cast<unsigned>(cb),
                              static_cast<unsigned>(port));
                const u64 expected = (port <= 0x71 ? bool(cb & 1) : bool(cb & 5))
                                         ? 432ull : 0ull;
                const auto read = step_io(site, port, false);
                const auto write = step_io(site, port, true);
                check(read.tsc - baseline_in.tsc == expected,
                      "RTC read wait follows CBh decode", read.tsc - baseline_in.tsc);
                check(write.tsc - baseline_out.tsc == expected,
                      "RTC write wait follows CBh decode", write.tsc - baseline_out.tsc);
            }
            std::snprintf(case_name.data(), case_name.size(), "RTC CBh=%02x IN/OUT70 word",
                          static_cast<unsigned>(cb));
            const auto word_baseline_in = step_io(site, 0xee, false, true);
            const auto word_baseline_out = step_io(site, 0xee, true, true);
            const u64 expected_word = (cb & 1) ? 864ull : 0ull;
            const auto word_read = step_io(site, 0x70, false, true);
            const auto word_write = step_io(site, 0x70, true, true);
            check(word_read.tsc - word_baseline_in.tsc == expected_word,
                  "word IN70 sums 70h and 71h waits", word_read.tsc - word_baseline_in.tsc);
            check(word_write.tsc - word_baseline_out.tsc == expected_word,
                  "word OUT70 sums 70h and 71h waits", word_write.tsc - word_baseline_out.tsc);
        }
        pc.bx6.isa[0xcb] = original_cb;
    }

    void scheduled_debug_refresh_edge() {
        if (!governed) return;
        constexpr u32 site = code + 0x6000;
        constexpr u64 refresh_half = PC::CLOCK::BOARD_HZ * 18 / 1'193'182;
        std::snprintf(case_name.data(), case_name.size(), "scheduled debug IN61 edge");
        // Two debugger steps use the scheduler's live CPU cursor. The first
        // read passes a deliberately short event deadline, and the second
        // passes the following port-61 refresh transition.
        const u64 edge = ((pc.clock.master_cycles + 105'000) / refresh_half + 1) * refresh_half;
        const u64 start = edge - 1'300;
        pc.clock.master_cycles = start;
        pc.clock.cpu_cycles = pc.clock.cpu_target_at(start);
        pc.cpu.visit([&](auto &cpu) {
            cpu.cycles = pc.clock.cpu_cycles;
            cpu.set_timestamp_rate(75);
        });
        *pc.ram_at(site) = 0xec;
        *pc.ram_at(site + 1) = 0xec;
        state(site, 0x61);
        pc.cpu.select_bus_access<true>();
        pc.clock.begin_cpu_slice(start + 300);
        u64 &cursor = pc.clock.cpu_cycles;
        const u64 before = cursor;
        const u32 first_cost = pc.cpu.debugger_step_unchecked<true>(&cursor);
        cursor += first_cost;
        const u8 first = static_cast<u8>(pc.cpu.regs().EAX);
        const u64 first_time = pc.clock.now();
        const u32 second_cost = pc.cpu.debugger_step_unchecked<true>(&cursor);
        cursor += second_cost;
        const u8 second = static_cast<u8>(pc.cpu.regs().EAX);
        const u64 second_time = pc.clock.now();
        check(cursor - before == first_cost + second_cost + 2 * 72,
              "scheduled debugger charges each 61h wait once", cursor - before);
        check(first_time > start + 300 && first_time < edge && second_time > edge,
              "debugger device clock crosses the short event and refresh edge",
              second_time);
        check((first & 0x10) != (second & 0x10),
              "scheduled debugger reads observe the refresh transition", second);
        pc.clock.end_cpu_slice(std::max({pc.clock.master_cycles, second_time,
                                         pc.clock.master_target_for_cpu(cursor)}));
    }

    void exercise() {
        poll_and_short_event();
        u32 site = code;
        for (operation op : {operation::in, operation::out,
                             operation::ins, operation::outs}) {
            for (u8 width : {u8{1}, u8{2}, u8{4}}) {
                for (u32 count : {0u, 64u}) {
                    if (count == 0 && (op == operation::in || op == operation::out)) continue;
                    const char *name = op == operation::in ? "in" :
                                       op == operation::out ? "out" :
                                       op == operation::ins ? "ins" : "outs";
                    std::snprintf(case_name.data(), case_name.size(), "%s%u count=%u",
                                  name, static_cast<unsigned>(width) * 8, count);
                    const auto p = timed_program(op, width, count);
                    std::memcpy(pc.ram_at(site), p.bytes.data(), p.bytes.size());
                    // Same bytes and decoded owner on both sides; only the port changes.
                    (void)measure(site, 0xee); // Warm the selected tier.
                    const u64 plain = measure(site, 0xee);
                    const u64 waited = measure(site, 0xed);
                    const u64 expected = count * 150ull; // 1/3 us at target TSC 450 MHz.
                    check(waited - plain == expected, "timed-minus-untimed TSC delta",
                          waited - plain);
                    if (count == 0 && op == operation::ins)
                        check(*pc.ram_at(data) == 0x5a,
                              "zero-count REP INS must leave destination untouched");
                    site += 0x100;
                }
            }
        }
        // Port 61h is a read-only probe here. Wider OUTs would also write
        // neighbouring ports, including the 8042 command port at 64h; INs
        // still exercise each architectural callback width and REP count.
        for (operation op : {operation::in, operation::ins}) {
            for (u8 width : {u8{1}, u8{2}, u8{4}}) {
                for (u32 count : {0u, 64u}) {
                    if (count == 0 && op == operation::in) continue;
                    std::snprintf(case_name.data(), case_name.size(), "port61 %s%u count=%u",
                                  op == operation::in ? "in" : "ins",
                                  static_cast<unsigned>(width) * 8, count);
                    const auto p = timed_program(op, width, count);
                    std::memcpy(pc.ram_at(site), p.bytes.data(), p.bytes.size());
                    (void)measure(site, 0xee);
                    const u64 plain = measure(site, 0xee);
                    const u64 waited = measure(site, 0x61);
                    // A dword read from 61h also reaches timed KBC status port 64h.
                    const u64 expected = count * (width == 4 ? 864ull : 432ull);
                    check(waited - plain == expected, "port 61h TSC wait per transaction",
                          waited - plain);
                    if (count == 0)
                        check(*pc.ram_at(data) == 0x5a,
                              "zero-count port 61h REP INS leaves destination untouched");
                    site += 0x100;
                }
            }
        }
        const u64 entries = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().entries_native;
        });
        const u64 compiles = pc.cpu.visit([](auto &cpu) {
            return cpu.native_debug().compiles;
        });
        check(native ? entries && compiles : !entries && !compiles,
              "selected tier executed guest I/O", entries);

        for (u8 reload : {u8{0xff}, u8{0}}) {
            std::snprintf(case_name.data(), case_name.size(), "pit2 reload=%02x",
                          static_cast<unsigned>(reload));
            const auto p = pit_program(reload);
            std::memcpy(pc.ram_at(site), p.bytes.data(), p.bytes.size());
            state(site, 0);
            run_to_marker();
            check(get32(pc, output) == reload,
                  "PIT2 gate-low latch returns programmed low byte", get32(pc, output));
            site += 0x100;
        }
        // No scheduler cursor: the debugger adapter receives the wait in its
        // returned consumed count, while the CPU clock is charged once.
        *pc.ram_at(site) = 0xee; // OUT DX,AL
        std::snprintf(case_name.data(), case_name.size(), "debugger OUT DX,AL");
        std::array<u32, 2> step_cost{};
        for (u32 n = 0; n < 2; ++n) {
            state(site, n ? 0xed : 0xee);
            pc.cpu.select_bus_access<true>();
            const u64 before = pc.cpu.visit([](auto &cpu) { return cpu.cycles; });
            step_cost[n] = pc.cpu.debugger_step_unchecked<true>();
            const u64 after = pc.cpu.visit([](auto &cpu) { return cpu.cycles; });
            check(after - before == step_cost[n], "debug step CPU and returned ticks agree");
        }
        check(step_cost[1] - step_cost[0] == (governed ? 25u : 150u),
              "debug step returns one delay-port transaction", step_cost[1] - step_cost[0]);
        decoded_legacy_ports();
        scheduled_debug_refresh_edge();
        std::printf("EL1 PC I/O wait tier=%s clock=%s checks=%u failures=%u compiles=%llu entries=%llu\n",
            native ? "native" : "ci", governed ? "75/450" : "fixed450",
            checks, failures, static_cast<unsigned long long>(compiles),
            static_cast<unsigned long long>(entries));
    }
};

int payload(void *ptr) {
    auto &test = *static_cast<fixture *>(ptr);
    if (test.native) test.pc.cpu.visit([](auto &cpu) { cpu.set_native_enabled(true); });
    test.exercise();
    return test.failures ? 1 : 0;
}

int run(bool native, bool governed) {
    system_config cfg{};
    cfg.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    cfg.pc_board = 1; cfg.pc_bios = 2; // BX6 board and Award BIOS.
    cfg.pc_ram_mb = 16; cfg.pc_cpu_mhz = 450;
    if (governed) cfg.pc_realtime_clock = {75, 450};
    cfg.pc_execution.native = native;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    auto pc = std::make_unique<PC::core>(cfg);
    pc->reset();
    pc->dynamic_clock_governor.enabled = false; // Hold the effective 75 MHz rate.
    pc->scheduler.run.func[1] = pc->scheduler.run.func[0];
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 3;
    fixture test{*pc, native, governed};
    X86::host_mmu::flush();
    const int result = el1::enter(payload, &test);
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return clean ? result : 4;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 3 || (std::string_view(argv[1]) != "ci" &&
                      std::string_view(argv[1]) != "native") ||
        (std::string_view(argv[2]) != "fixed" &&
         std::string_view(argv[2]) != "governed75")) {
        std::fprintf(stderr, "usage: el1-pc-io-wait-tests ci|native fixed|governed75\n");
        return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] {
        result = run(std::string_view(argv[1]) == "native",
                     std::string_view(argv[2]) == "governed75");
    });
    worker.join();
    return result;
}
