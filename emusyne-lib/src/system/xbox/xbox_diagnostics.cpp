#include "xbox_bus.h"
#include "helpers/test_env.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <set>
#include <utility>

namespace XBOX {
void DIAGNOSTICS::say_guest_exceptions(bool kernel_restarted) {
    auto &exceptions = guest_exceptions;
    static constexpr const char *names[20]{"#DE", "#DB", "NMI", "#BP", "#OF", "#BR", "#UD", "#NM", "#DF", "",
                                           "#TS", "#NP", "#SS", "#GP", "#PF", "", "#MF", "#AC", "#MC", "#XM"};
    const u32 kept = std::min<u32>(exceptions.count, exceptions.notes.size());
    for (; exceptions.said < kept; ++exceptions.said) {
        const auto &note = exceptions.notes[exceptions.said];
        char detail[48]{};
        if (note.vector == 14) std::snprintf(detail, sizeof detail, " (error %x, address %08x)", note.err, note.cr2);
        else if (note.err >= 0) std::snprintf(detail, sizeof detail, " (error %x)", note.err);
        fprintf(stderr, "[xbox-cpu] frame %llu: exception %u %s at %08x%s\n", static_cast<unsigned long long>(note.frame),
                note.vector, note.vector < 20 ? names[note.vector] : "", note.eip, detail);
    }
    if (!kernel_restarted) return;
    if (exceptions.count > kept || exceptions.lazy_x87)
        fprintf(stderr, "[xbox-cpu] that kernel load took %u exceptions (%u more not shown) and %u #NM\n",
                exceptions.count, exceptions.count - kept, exceptions.lazy_x87);
    exceptions.count = exceptions.said = exceptions.lazy_x87 = 0;
}

u32 DIAGNOSTICS::ram_dword(u32 at) const {
    if (static_cast<u64>(at) + 4 > core::ram_size) return 0;
    u32 value;
    std::memcpy(&value, bus->ram_data() + at, 4);
    return value;
}

// The kernel sits at physical 10000h (virtual 80010000h); its export table names each variable by
// ordinal. Kernel memory is mapped at 80000000h plus its physical address.
// A variable of the kernel's, 0 while it still holds what memory held at power-on: the kernel's image is there some
// frames before it clears its variables.
u32 DIAGNOSTICS::kernel_variable(u32 at) const {
    const u32 value = ram_dword(at);
    return value == core::power_on_ram_byte * 0x01010101u ? 0 : value;
}

void DIAGNOSTICS::resolve_kernel_watch() {
    auto &watch = kernel_watch;
    constexpr u32 kernel = 0x10000;
    if ((ram_dword(kernel) & 0xffff) != 0x5a4d) return; // MZ
    const u32 pe = kernel + ram_dword(kernel + 0x3c);
    if (pe >= kernel + 0x1000 || ram_dword(pe) != 0x4550) return; // PE
    const u32 optional = pe + 24, size = ram_dword(optional + 56), exports = ram_dword(optional + 96);
    if (!exports || static_cast<u64>(exports) + 40 > size) return;
    const u32 directory = kernel + exports, first = ram_dword(directory + 16), count = ram_dword(directory + 20);
    const u32 functions = kernel + ram_dword(directory + 28);
    const auto variable = [&](u32 ordinal) -> u32 {
        if (ordinal < first || ordinal - first >= count) return 0;
        const u32 rva = ram_dword(functions + (ordinal - first) * 4);
        return rva && rva < size ? kernel + rva : 0;
    };
    watch.tick_at = variable(156);
    watch.launch_at = variable(164);
    if (!watch.tick_at || !watch.launch_at) return;
    watch.resolved = true;
    u32 region = 0;
    const bool sealed = bus->smbus.eeprom.loaded && eeprom_region(bus->smbus.eeprom.bytes, region);
    u32 standard;
    std::memcpy(&standard, &bus->smbus.eeprom.bytes[0x58], 4);
    const char *place = !sealed ? "unknown (another key seals it)" : region == 1 ? "North America" :
                        region == 2                                                            ? "Japan" : region == 4                                                            ? "Europe" : "unknown";
    const char *tv = standard == 0x00400100 ? "NTSC-M" : standard == 0x00400200 ? "NTSC-J" :
                     standard == 0x00800300                                                ? "PAL-I" : standard == 0x00400400                                                ? "PAL-M" : "unknown";
    // A PAL console's dashboard switch for 60 Hz (PAL60): a title that offers 60 Hz reads it.
    u32 video;
    std::memcpy(&video, &bus->smbus.eeprom.bytes[0x94], 4);
    const char *pal60 = standard != 0x00800300 ? "" : (video & 0x00400000) ? ", 60 Hz allowed (PAL60)" : ", 50 Hz only";
    fprintf(stderr, "[xbox-kernel] frame %llu: the console's region is %s, its video %s (%08x)%s\n",
            static_cast<unsigned long long>(bus->frames), place, tv, standard, pal60);
    watch.last_tick = kernel_variable(watch.tick_at);
    watch.last_launch = kernel_variable(watch.launch_at);
}

// The TV encoder's active lines a field, register 84h with 86h bit 7 above it: 288 for PAL's
// 625-line 50 Hz frame, 240-242 for the 525-line 60 Hz frame of NTSC and PAL60. The refresh is
// the encoder's: its clock drives the CRTC, which keeps 525 lines a frame for a 640x480 picture
// the encoder scales to PAL's 576.
void DIAGNOSTICS::report_display_mode() {
    auto &watch = kernel_watch;
    if (const auto &fp = bus->gpu.fp; fp.vdisplay_end && fp.vtotal > fp.vdisplay_end) {
        const u32 field = bus->smbus.encoder.registers[0x84] | static_cast<u32>(bus->smbus.encoder.registers[0x86] >> 7) << 8;
        const u64 mode = static_cast<u64>(fp.hdisplay_end) | static_cast<u64>(fp.vdisplay_end) << 16 | static_cast<u64>(fp.vtotal) << 32 | static_cast<u64>(field) << 48;
        if (mode != watch.mode_said) {
            watch.mode_said = mode;
            u32 standard;
            std::memcpy(&standard, &bus->smbus.eeprom.bytes[0x58], 4);
            const char *rate = field >= 280 && field <= 290 ? "625 lines at 50 Hz (PAL50)"
                             : field < 236 || field > 246                ? "not a standard-definition TV mode"
                             : standard == 0x00800300                    ? "525 lines at 60 Hz (PAL60)" : "525 lines at 60 Hz";
            fprintf(stderr, "[xbox-video] frame %llu: the display: a %ux%u picture, the TV encoder %u active lines a "
                            "field: %s\n",
                    static_cast<unsigned long long>(bus->frames), fp.hdisplay_end + 1, fp.vdisplay_end + 1, field, rate);
        }
    }
}

void DIAGNOSTICS::report_launch(u32 launch) {
    auto &watch = kernel_watch;
    const u8 *memory = bus->ram_data();
    // LAUNCH_DATA_HEADER: the launch type, the launching title, and the image's path.
    const u32 page = launch - 0x80000000u;
    if (launch >= 0x80000000u && static_cast<u64>(page) + 4096 <= core::ram_size) {
        char path[121]{};
        std::memcpy(path, memory + page + 8, sizeof(path) - 1);
        for (char &c : path) if (c && (c < 32 || c > 126)) c = '?';
        u64 contents = 1469598103934665603ull;
        for (u32 n = 0; n < 8 + sizeof(path); ++n) contents = (contents ^ memory[page + n]) * 1099511628211ull;
        if (contents == watch.said && bus->frames - watch.said_frame < 60) return;
        watch.said = contents;
        watch.said_frame = bus->frames;
        fprintf(stderr, "[xbox-kernel] frame %llu: a title launches an image (launch data at %08x: type %u, "
                "title %08x, path \"%s\")\n", static_cast<unsigned long long>(bus->frames), launch, ram_dword(page),
                ram_dword(page + 4), path);
        // Type 1 asks the dashboard for a screen: the page's data at 400h is the reason, a context, and two
        // parameters (for an error, which one; for settings, which page).
        if (ram_dword(page) == 1) {
            const u32 reason = ram_dword(page + 0x400), first = ram_dword(page + 0x408);
            static constexpr const char *reasons[]{"its main menu", "an error", "its memory area", "its settings",
                                                   "its music", "its network settings", "an Xbox Live sign-up"};
            static constexpr const char *errors[]{"", ": the title's image is invalid", ": the hard disk is invalid",
                                                  ": the title is for another region",
                                                  ": parental controls block the title",
                                                  ": the title may not run from this media"};
            static constexpr const char *settings[]{": the clock", ": the time zone", ": the language", ": video",
                                                    ": audio"};
            const char *detail = reason == 1 && first < std::size(errors)            ? errors[first]
                               : reason == 3 && first >= 0x40 && first < 0x40 + std::size(settings) ? settings[first - 0x40]
                               : "";
            fprintf(stderr, "[xbox-kernel] frame %llu: the title asks the dashboard for %s%s (reason %u, context "
                            "%08x, parameters %08x %08x)\n", static_cast<unsigned long long>(bus->frames),
                    reason < std::size(reasons) ? reasons[reason] : "an unknown screen", detail, reason,
                    ram_dword(page + 0x404), first, ram_dword(page + 0x40c));
        }
    } else {
        fprintf(stderr, "[xbox-kernel] frame %llu: a title launches an image (launch data at %08x)\n",
                static_cast<unsigned long long>(bus->frames), launch);
    }
}

void DIAGNOSTICS::watch_kernel_launches() {
    auto &watch = kernel_watch;
    if (!watch.resolved) {
        resolve_kernel_watch();
        if (!watch.resolved) return;
    }
    report_display_mode();
    const u32 tick = kernel_variable(watch.tick_at), launch = kernel_variable(watch.launch_at);
    say_guest_exceptions(tick < watch.last_tick);
    if (tick < watch.last_tick)
        fprintf(stderr, "[xbox-kernel] frame %llu: the kernel restarted (KeTickCount %u, was %u)\n",
                static_cast<unsigned long long>(bus->frames), tick, watch.last_tick);
    if (launch != watch.last_launch && launch) report_launch(launch);
    watch.last_tick = tick;
    watch.last_launch = launch;
}

static const char *kind_name(access_kind kind) {
    switch (kind) {
        case access_kind::memory_read: return "a read of memory address";
        case access_kind::memory_write: return "a write to memory address";
        case access_kind::io_read: return "a read of I/O port";
        case access_kind::io_write: return "a write to I/O port";
        case access_kind::device_transfer: return "a device transfer at";
        case access_kind::smc_boot: return "the SMC's boot handshake, register";
        case access_kind::cpu_config: return "a CPU setting, MSR";
        case access_kind::pm_event: return "a power management event (SMI) at";
        case access_kind::dsp_execution: return "an audio DSP's program at";
        case access_kind::voice_execution: return "an audio voice's record at";
    }
    return "an access at";
}

// Each kind and address once, from the CPU's thread or the APU's.
void DIAGNOSTICS::report_refused(const stop_record &record) const {
    static std::mutex lock;
    static std::set<std::pair<u8, u32>> said;
    std::lock_guard guard(lock);
    if (said.size() >= 256 || !said.emplace(static_cast<u8>(record.kind), record.address).second) return;
    fprintf(stderr, "\n[unmodelled] Xbox: nothing here answers %s %08x, %u bytes, value %08x; the game goes on (frame %llu, EIP %08x)\n",
            kind_name(record.kind), record.address, record.width, record.value, static_cast<unsigned long long>(bus->frames), record.eip);
}

void DIAGNOSTICS::report_stop(const stop_record &record) const {
    fprintf(stderr, "\n[xbox] THE MACHINE STOPPED at frame %llu: %s %08x, value %08x, EIP %08x. The game stays frozen until it is "
            "started again: please report it with this log\n", static_cast<unsigned long long>(bus->frames), kind_name(record.kind),
            record.address, record.value, record.eip);
}

void DIAGNOSTICS::watch_stuck_guest() {
    auto &w = stuck_watch;
    framevars vars;
    bus->get_framevars(vars);
    const u64 ran = vars.cpu_cycle - w.cpu, idled = vars.cpu_idle_cycle - w.idle;
    w.cpu = vars.cpu_cycle;
    w.idle = vars.cpu_idle_cycle;
    if (!ran || (ran - std::min(ran, idled)) * 100 >= ran) {
        w.idle_frames = 0;
        w.reported = false;
        return;
    }
    if (++w.idle_frames == idle_report_frames && !w.reported) {
        w.reported = true;
        report_stuck_guest();
    }
}

void DIAGNOSTICS::report_stuck_guest() {
    const auto u32_at = [&](u32 physical) -> u32 {
        u32 v = 0;
        if (static_cast<u64>(physical) + 4 <= core::ram_size) std::memcpy(&v, bus->ram_data() + physical, 4);
        return v;
    };
    fprintf(stderr, "[xbox-stuck] frame %llu: the guest has run under 1%% busy for %u frames%s\n",
            static_cast<unsigned long long>(bus->frames), idle_report_frames,
            kernel_watch.resolved ? "" : " (kernel exports not found)");
    if (kernel_watch.resolved)
        fprintf(stderr, "[xbox-stuck]   KeTickCount %u, LaunchDataPage %08x\n", u32_at(kernel_watch.tick_at),
                u32_at(kernel_watch.launch_at));
    fprintf(stderr, "[xbox-stuck]   PIC master irr/isr/imr %02x/%02x/%02x, slave %02x/%02x/%02x\n", bus->lpc.pic[0].irr,
            bus->lpc.pic[0].isr, bus->lpc.pic[0].imr, bus->lpc.pic[1].irr, bus->lpc.pic[1].isr, bus->lpc.pic[1].imr);
    static const char *const names[] = {"gpu", "usb0", "usb1", "nic", "apu", "aci", "ide", "sci", "smbus"};
    fprintf(stderr, "[xbox-stuck]   device lines (level line asserts):");
    for (u8 s = 0; s < static_cast<u8>(irq_source::count); ++s)
        fprintf(stderr, " %s=%u/%u/%llu", names[s], static_cast<u32>((bus->lpc.device_irqs.IF >> s) & 1),
                bus->lpc.device_irq_line(static_cast<irq_source>(s)), static_cast<unsigned long long>(bus->lpc.irq_source_asserts[s]));
    fprintf(stderr, "\n");
    const u64 at = bus->now();
    fprintf(stderr, "[xbox-stuck]   IDE: irq=%u selected=%u last command %02x; disk status %02x error %02x dma %u; "
            "DVD status %02x error %02x dma %u; bus master %02x/%02x; completion %s%lld us\n",
            static_cast<u32>(bus->ata.irq()), bus->ata.selected, bus->ata.last_command, bus->ata.drives[0].status, bus->ata.drives[0].error,
            static_cast<u32>(bus->ata.drives[0].dma_pending), bus->ata.drives[1].status, bus->ata.drives[1].error,
            static_cast<u32>(bus->ata.drives[1].dma_pending), bus->ata.bus_masters[0].command, bus->ata.bus_masters[0].status,
            bus->ide_done_at ? "due in " : "none ", bus->ide_done_at ? static_cast<long long>(static_cast<i64>(bus->ide_done_at - at) / static_cast<i64>(core::timing_hz / 1'000'000)) : 0ll);
    u32 intr = 0, intr_enable = 0, fifo = 0, graph = 0, crtc = 0;
    bus->gpu.read(0x000100, 4, intr);
    bus->gpu.read(0x000140, 4, intr_enable);
    bus->gpu.read(0x002100, 4, fifo);
    bus->gpu.read(0x400100, 4, graph);
    bus->gpu.read(0x600100, 4, crtc);
    fprintf(stderr, "[xbox-stuck]   GPU: PMC intr %08x enable %x; PFIFO %08x PGRAPH %08x PCRTC %08x\n", intr,
            intr_enable, fifo, graph, crtc);
    fprintf(stderr, "[xbox-stuck]   APU: status %08x enable %08x, SE control %x, front end control %08x, samples %u; "
            "SMBus status %02x pending %u\n", bus->apu.interrupt_status, bus->apu.interrupt_enable, bus->apu.se_control,
            bus->apu.front_end.control, bus->apu.sample_counter, bus->smbus.io.status, static_cast<u32>(bus->smbus.io.pending));
    for (const auto *dsp : {&bus->apu.gp, &bus->apu.ep}) {
        const auto &cpu = dsp->cpu;
        fprintf(stderr, "[xbox-stuck]   %s: reset %x, %s, pc %06x sr %06x sp %x, %s%s, stopped %u (word %06x), "
                "instructions %llu, runs %llu, booted %.3f s ago, "
                "observed %.3f s behind, bootstrap pending %u\n", dsp == &bus->apu.gp ? "GP" : "EP", dsp->reset_control,
                cpu.booted ? "booted" : "not booted", cpu.pc, cpu.sr, cpu.sp, cpu.halted ? "halted" : "running",
                cpu.frame_wait ? " (frame wait)" : "", static_cast<u32>(cpu.stopped), cpu.fault_word,
                static_cast<unsigned long long>(cpu.instructions), static_cast<unsigned long long>(dsp->run_calls),
                static_cast<f64>(static_cast<i64>(bus->now() - cpu.booted_at)) / static_cast<f64>(core::timing_hz),
                static_cast<f64>(static_cast<i64>(bus->now() - cpu.observed_ticks)) / static_cast<f64>(core::timing_hz), static_cast<u32>(cpu.bootstrap_pending));
    }
    for (u32 n = 0; n < bus->usb.size(); ++n)
        fprintf(stderr, "[xbox-stuck]   USB%u: control %08x status %08x enable %08x\n", n, bus->usb[n].control,
                bus->usb[n].interrupt_status, bus->usb[n].interrupt_enable);
    // Halted with interrupts off in the kernel is KeBugCheckEx: its code in EAX, then, on its
    // stack after the trap frame and exception record, the code again and its four parameters;
    // for 1Eh, an exception no handler took, the exception, its address and, for an access
    // violation, whether it wrote and where.
    const auto &r = bus->cpu.regs;
    fprintf(stderr, "[xbox-stuck]   CPU: eip %08x esp %08x eax %08x ecx %08x edx %08x, %s, interrupts %s%s\n", r.EIP,
            r.ESP, r.EAX, r.ECX, r.EDX, bus->cpu.halted ? "halted" : "running", r.F.IF ? "on" : "off",
            bus->cpu.halted && !r.F.IF ? ": a bug check (code in eax)" : "");
    fprintf(stderr, "[xbox-stuck]   stack:");
    for (u32 n = 0; n < 12; ++n) {
        u32 physical = 0;
        if (!bus->cpu.peek_translate(r.ESP + n * 4, physical)) break;
        fprintf(stderr, " %08x", u32_at(physical));
    }
    fprintf(stderr, "\n");
    // A bug check's trap frame, its first argument: the registers where the exception was taken.
    u32 frame_at = 0, frame_physical = 0;
    if (bus->cpu.halted && !r.F.IF && bus->cpu.peek_translate(r.ESP + 4, frame_physical)) frame_at = u32_at(frame_physical);
    const auto frame_word = [&](u32 index, u32 &value) {
        u32 physical = 0;
        if (!bus->cpu.peek_translate(frame_at + index * 4, physical)) return false;
        value = u32_at(physical);
        return true;
    };
    u32 trap[18]{};
    bool have_frame = frame_at != 0;
    for (u32 n = 0; n < 18 && have_frame; ++n) have_frame = frame_word(n, trap[n]);
    if (have_frame) {
        // The Xbox's KTRAP_FRAME: Dbg{Ebp,Eip,ArgMark,ArgPointer}, TempSegCs, TempEsp, Edx, Ecx, Eax,
        // ExceptionList, Edi, Esi, Ebx, Ebp, ErrCode, Eip, SegCs, EFlags.
        fprintf(stderr, "[xbox-stuck]   trap frame %08x: eip %08x eax %08x ecx %08x edx %08x ebx %08x esi %08x edi %08x "
                "ebp %08x error %x eflags %08x\n", frame_at, trap[15], trap[8], trap[7], trap[6], trap[12], trap[11],
                trap[10], trap[13], trap[14], trap[17]);
        fprintf(stderr, "[xbox-stuck]   code at %08x:", trap[15]);
        for (u32 n = 0; n < 16; ++n) {
            u32 physical = 0;
            if (!bus->cpu.peek_translate(trap[15] + n, physical) || physical >= core::ram_size) break;
            fprintf(stderr, " %02x", bus->ram_data()[physical]);
        }
        fprintf(stderr, "\n");
        // A trap taken in the kernel pushed no stack pointer: the stack it was taken on goes on past
        // EFlags. After a call to nothing (eip 0) its first word is the caller's return address.
        if ((trap[16] & 3) == 0) {
            fprintf(stderr, "[xbox-stuck]   stack there:");
            for (u32 n = 0, v = 0; n < 8 && frame_word(18 + n, v); ++n) fprintf(stderr, " %08x", v);
            fprintf(stderr, "\n");
        }
    }
}

#if XBOX_BOOT_DIAG
void boot_capture::append(boot_event event) {
    if (size) {
        auto &last = events[(dropped + size - 1) % capacity];
        if (event.kind == event_kind::io_read && last.kind == event.kind &&
            last.cs == event.cs && last.eip == event.eip &&
            last.address == event.address && last.width == event.width && last.value == event.value) {
            ++last.repeats;
            return;
        }
    }
    if (size == capacity) {
        events[dropped++ % capacity] = event;
        return;
    }
    events[size++] = event;
}

void boot_capture::transmit(u8 byte) {
    if (serial_size == serial.size()) ++serial_dropped;
    else serial[serial_size++] = byte;
}

void DIAGNOSTICS::record(event_kind kind, u32 address, u32 value, u8 width) {
    capture.append({.cycle = bus->cpu.diagnostic_instruction_ticks(), .eip = kind == event_kind::reset ? bus->cpu.regs.EIP : bus->cpu.diagnostic_instruction_eip(),
        .address = address, .value = value, .cs = bus->cpu.regs.CS, .width = width, .kind = kind});
}

void DIAGNOSTICS::checkpoint(u32 id) {
    capture.append({.cycle = bus->cpu.cpu_clock(), .eip = bus->cpu.regs.EIP,
        .address = id, .cs = bus->cpu.regs.CS, .kind = event_kind::checkpoint});
}
#endif

#if defined(XBOX_DIAG)
void DIAGNOSTICS::start_eip_census() {
    if (eip_census.enabled && !eip_census.started && bus->frames >= eip_census.from_frame) [[unlikely]] {
        eip_census.started = true;
        eip_census.start = bus->cpu.native_debug();
        eip_census.start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()) .count();
    }
}

void DIAGNOSTICS::report_eip_census() const {
    if (eip_census.enabled) {
        auto rows = eip_census.table;
        std::erase_if(rows, [](const auto &e) { return !e.second; });
        std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        u64 total = 0;
        for (const auto &e : rows) total += e.second;
        fprintf(stderr, "[xbox-eip] %llu samples, %zu blocks (0: board C, 1: other generated code)\n", static_cast<unsigned long long>(total), rows.size());
        size_t top = 40;
        if (const char *v = test_env("XBOX_EIP_CENSUS_TOP")) top = std::strtoull(v, nullptr, 10);
        if (!top) top = rows.size();
        for (size_t n = 0; n < rows.size() && n < top; ++n)
            fprintf(stderr, "[xbox-eip]   %08x %6.2f%% %llu\n", rows[n].first, 100.0 * rows[n].second / total, static_cast<unsigned long long>(rows[n].second));
        if (eip_census.started) {
            const auto now = bus->cpu.native_debug(), &was = eip_census.start;
            const f64 s = (std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()) .count() - eip_census.start_ns) / 1e9;
            const auto rate = [&](u64 a, u64 b) { return s > 0 ? static_cast<f64>(a - b) / s : 0.0; };
            fprintf(stderr, "[xbox-eip] x86 tier over %.1f s: entries native %.0f/s ci %.0f/s, compiles %.0f/s, "
                "ci-resumes %.0f/s, guard->sibling %.0f/s, guard->rebound %.0f/s, guard->copied %.0f/s, boundary calls %.0f/s, "
                "service calls %.0f/s, yield exits %.0f/s, fpu demotions %.0f/s\n", s,
                rate(now.entries_native, was.entries_native), rate(now.entries_ci, was.entries_ci),
                rate(now.compiles, was.compiles), rate(now.indexed_ci_resumes, was.indexed_ci_resumes),
                rate(now.guard_sibling_jumps, was.guard_sibling_jumps),
                rate(now.guard_rebound_resumes, was.guard_rebound_resumes),
                rate(now.guard_copied_resumes, was.guard_copied_resumes),
                rate(now.boundary_calls, was.boundary_calls), rate(now.service_calls, was.service_calls),
                rate(now.resolver_yield_exits, was.resolver_yield_exits),
                rate(now.fpu_demotions, was.fpu_demotions));
            fprintf(stderr, "[xbox-eip] sse over %.1f s: v128 cells compiled %llu, runs compiled %llu (%llu cells), "
                "run fallbacks %.0f/s, exact promotions %llu\n", s, static_cast<unsigned long long>(now.v128_cells - was.v128_cells),
                static_cast<unsigned long long>(now.sse_runs - was.sse_runs), static_cast<unsigned long long>(now.sse_run_cells - was.sse_run_cells),
                rate(now.sse_run_fallbacks, was.sse_run_fallbacks),
                static_cast<unsigned long long>(now.sse_exact_promotions - was.sse_exact_promotions));
        }
    }
}
#endif
}
