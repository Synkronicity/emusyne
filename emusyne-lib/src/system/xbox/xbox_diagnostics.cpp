#include "xbox_bus.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace XBOX {
void core::say_guest_exceptions(bool kernel_restarted) {
    auto &g = guest_exceptions;
    static constexpr const char *names[20]{"#DE", "#DB", "NMI", "#BP", "#OF", "#BR", "#UD", "#NM", "#DF", "",
                                           "#TS", "#NP", "#SS", "#GP", "#PF", "", "#MF", "#AC", "#MC", "#XM"};
    const u32 kept = std::min<u32>(g.count, g.notes.size());
    for (; g.said < kept; ++g.said) {
        const auto &n = g.notes[g.said];
        char detail[48]{};
        if (n.vector == 14) std::snprintf(detail, sizeof detail, " (error %x, address %08x)", n.err, n.cr2);
        else if (n.err >= 0) std::snprintf(detail, sizeof detail, " (error %x)", n.err);
        fprintf(stderr, "[xbox-cpu] frame %llu: exception %u %s at %08x%s\n", static_cast<unsigned long long>(n.frame),
                n.vector, n.vector < 20 ? names[n.vector] : "", n.eip, detail);
    }
    if (!kernel_restarted) return;
    if (g.count > kept || g.lazy_x87)
        fprintf(stderr, "[xbox-cpu] that kernel load took %u exceptions (%u more not shown) and %u #NM\n",
                g.count, g.count - kept, g.lazy_x87);
    g.count = g.said = g.lazy_x87 = 0;
}

// The kernel sits at physical 10000h (virtual 80010000h); its export table names each variable by
// ordinal. Kernel memory is mapped at 80000000h plus its physical address.
void core::watch_kernel_launches() {
    auto &w = kernel_watch;
    const u8 *memory = ram_data();
    const auto dword = [&](u32 at) -> u32 {
        if (static_cast<u64>(at) + 4 > ram_size) return 0;
        u32 v;
        std::memcpy(&v, memory + at, 4);
        return v;
    };
    if (!w.resolved) {
        constexpr u32 kernel = 0x10000;
        if ((dword(kernel) & 0xffff) != 0x5a4d) return; // MZ
        const u32 pe = kernel + dword(kernel + 0x3c);
        if (pe >= kernel + 0x1000 || dword(pe) != 0x4550) return; // PE
        const u32 optional = pe + 24, size = dword(optional + 56), exports = dword(optional + 96);
        if (!exports || static_cast<u64>(exports) + 40 > size) return;
        const u32 directory = kernel + exports, first = dword(directory + 16), count = dword(directory + 20);
        const u32 functions = kernel + dword(directory + 28);
        const auto variable = [&](u32 ordinal) -> u32 {
            if (ordinal < first || ordinal - first >= count) return 0;
            const u32 rva = dword(functions + (ordinal - first) * 4);
            return rva && rva < size ? kernel + rva : 0;
        };
        w.tick_at = variable(156);
        w.launch_at = variable(164);
        if (!w.tick_at || !w.launch_at) return;
        w.resolved = true;
        u32 region = 0;
        const bool sealed = smbus.eeprom.loaded && eeprom_region(smbus.eeprom.bytes, region);
        u32 standard;
        std::memcpy(&standard, &smbus.eeprom.bytes[0x58], 4);
        const char *place = !sealed ? "unknown (another key seals it)" : region == 1 ? "North America" :
                            region == 2                                                            ? "Japan" : region == 4                                                            ? "Europe" : "unknown";
        const char *tv = standard == 0x00400100 ? "NTSC-M" : standard == 0x00400200 ? "NTSC-J" :
                         standard == 0x00800300                                                ? "PAL-I" : standard == 0x00400400                                                ? "PAL-M" : "unknown";
        // A PAL console's dashboard switch for 60 Hz (PAL60): a title that offers 60 Hz reads it.
        u32 video;
        std::memcpy(&video, &smbus.eeprom.bytes[0x94], 4);
        const char *pal60 = standard != 0x00800300 ? "" : (video & 0x00400000) ? ", 60 Hz allowed (PAL60)" : ", 50 Hz only";
        fprintf(stderr, "[xbox-kernel] frame %llu: the console's region is %s, its video %s (%08x)%s\n",
                static_cast<unsigned long long>(frames), place, tv, standard, pal60);
        w.last_tick = dword(w.tick_at);
        w.last_launch = dword(w.launch_at);
    }
    // The display mode the kernel set for the title, AvSetDisplayMode: the TV encoder's active
    // lines a field, register 84h with 86h bit 7 above it: 288 for PAL's 625-line 50 Hz frame,
    // 240-242 for the 525-line 60 Hz frame of NTSC and PAL60. The refresh is the encoder's: its
    // clock drives the CRTC, which keeps 525 lines a frame for a 640x480 picture the encoder
    // scales to PAL's 576.
    if (const auto &fp = gpu.fp; fp.vdisplay_end && fp.vtotal > fp.vdisplay_end) {
        const u32 field = smbus.encoder.registers[0x84] | static_cast<u32>(smbus.encoder.registers[0x86] >> 7) << 8;
        const u64 mode = static_cast<u64>(fp.hdisplay_end) | static_cast<u64>(fp.vdisplay_end) << 16 | static_cast<u64>(fp.vtotal) << 32 | static_cast<u64>(field) << 48;
        if (mode != w.mode_said) {
            w.mode_said = mode;
            u32 standard;
            std::memcpy(&standard, &smbus.eeprom.bytes[0x58], 4);
            const char *rate = field >= 280 && field <= 290 ? "625 lines at 50 Hz (PAL50)"
                             : field < 236 || field > 246                ? "not a standard-definition TV mode"
                             : standard == 0x00800300                    ? "525 lines at 60 Hz (PAL60)" : "525 lines at 60 Hz";
            fprintf(stderr, "[xbox-video] frame %llu: the display: a %ux%u picture, the TV encoder %u active lines a "
                            "field: %s\n",
                    static_cast<unsigned long long>(frames), fp.hdisplay_end + 1, fp.vdisplay_end + 1, field, rate);
        }
    }
    const u32 tick = dword(w.tick_at), launch = dword(w.launch_at);
    say_guest_exceptions(tick < w.last_tick);
    if (tick < w.last_tick)
        fprintf(stderr, "[xbox-kernel] frame %llu: the kernel restarted (KeTickCount %u, was %u)\n",
                static_cast<unsigned long long>(frames), tick, w.last_tick);
    if (launch != w.last_launch && launch) {
        // LAUNCH_DATA_HEADER: the launch type, the launching title, and the image's path.
        const u32 page = launch - 0x80000000u;
        if (launch >= 0x80000000u && static_cast<u64>(page) + 4096 <= ram_size) {
            char path[121]{};
            std::memcpy(path, memory + page + 8, sizeof(path) - 1);
            for (char &c : path) if (c && (c < 32 || c > 126)) c = '?';
            u64 contents = 1469598103934665603ull;
            for (u32 n = 0; n < 8 + sizeof(path); ++n) contents = (contents ^ memory[page + n]) * 1099511628211ull;
            if (contents == w.said && frames - w.said_frame < 60) {
                w.last_tick = tick;
                w.last_launch = launch;
                return;
            }
            w.said = contents;
            w.said_frame = frames;
            fprintf(stderr, "[xbox-kernel] frame %llu: a title launches an image (launch data at %08x: type %u, "
                    "title %08x, path \"%s\")\n", static_cast<unsigned long long>(frames), launch, dword(page),
                    dword(page + 4), path);
            // Type 1 asks the dashboard for a screen: the page's data at 400h is the reason, a context, and two
            // parameters (for an error, which one; for settings, which page).
            if (dword(page) == 1) {
                const u32 reason = dword(page + 0x400), first = dword(page + 0x408);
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
                                "%08x, parameters %08x %08x)\n", static_cast<unsigned long long>(frames),
                        reason < std::size(reasons) ? reasons[reason] : "an unknown screen", detail, reason,
                        dword(page + 0x404), first, dword(page + 0x40c));
            }
        } else {
            fprintf(stderr, "[xbox-kernel] frame %llu: a title launches an image (launch data at %08x)\n",
                    static_cast<unsigned long long>(frames), launch);
        }
    }
    w.last_tick = tick;
    w.last_launch = launch;
}

void core::watch_stuck_guest() {
    auto &w = stuck_watch;
    framevars f;
    get_framevars(f);
    const u64 ran = f.cpu_cycle - w.cpu, idled = f.cpu_idle_cycle - w.idle;
    w.cpu = f.cpu_cycle;
    w.idle = f.cpu_idle_cycle;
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

void core::report_stuck_guest() {
    const auto u32_at = [&](u32 physical) -> u32 {
        u32 v = 0;
        if (static_cast<u64>(physical) + 4 <= ram_size) std::memcpy(&v, ram_data() + physical, 4);
        return v;
    };
    fprintf(stderr, "[xbox-stuck] frame %llu: the guest has run under 1%% busy for %u frames%s\n",
            static_cast<unsigned long long>(frames), idle_report_frames,
            kernel_watch.resolved ? "" : " (kernel exports not found)");
    if (kernel_watch.resolved)
        fprintf(stderr, "[xbox-stuck]   KeTickCount %u, LaunchDataPage %08x\n", u32_at(kernel_watch.tick_at),
                u32_at(kernel_watch.launch_at));
    fprintf(stderr, "[xbox-stuck]   PIC master irr/isr/imr %02x/%02x/%02x, slave %02x/%02x/%02x\n", lpc.pic[0].irr,
            lpc.pic[0].isr, lpc.pic[0].imr, lpc.pic[1].irr, lpc.pic[1].isr, lpc.pic[1].imr);
    static const char *const names[] = {"gpu", "usb0", "usb1", "nic", "apu", "aci", "ide", "sci", "smbus"};
    fprintf(stderr, "[xbox-stuck]   device lines (level line asserts):");
    for (u8 s = 0; s < static_cast<u8>(irq_source::count); ++s)
        fprintf(stderr, " %s=%u/%u/%llu", names[s], static_cast<u32>((lpc.device_irqs.IF >> s) & 1),
                lpc.device_irq_line(static_cast<irq_source>(s)), static_cast<unsigned long long>(lpc.irq_source_asserts[s]));
    fprintf(stderr, "\n");
    const u64 at = now();
    fprintf(stderr, "[xbox-stuck]   IDE: irq=%u selected=%u last command %02x; disk status %02x error %02x dma %u; "
            "DVD status %02x error %02x dma %u; bus master %02x/%02x; completion %s%lld us\n",
            static_cast<u32>(ata.irq()), ata.selected, ata.last_command, ata.drives[0].status, ata.drives[0].error,
            static_cast<u32>(ata.drives[0].dma_pending), ata.drives[1].status, ata.drives[1].error,
            static_cast<u32>(ata.drives[1].dma_pending), ata.bm[0].command, ata.bm[0].status,
            ide_done_at ? "due in " : "none ", ide_done_at ? static_cast<long long>(static_cast<i64>(ide_done_at - at) / static_cast<i64>(timing_hz / 1'000'000)) : 0ll);
    u32 intr = 0, intr_enable = 0, fifo = 0, graph = 0, crtc = 0;
    gpu.read(0x000100, 4, intr);
    gpu.read(0x000140, 4, intr_enable);
    gpu.read(0x002100, 4, fifo);
    gpu.read(0x400100, 4, graph);
    gpu.read(0x600100, 4, crtc);
    fprintf(stderr, "[xbox-stuck]   GPU: PMC intr %08x enable %x; PFIFO %08x PGRAPH %08x PCRTC %08x\n", intr,
            intr_enable, fifo, graph, crtc);
    fprintf(stderr, "[xbox-stuck]   APU: status %08x enable %08x, SE control %x, front end control %08x, samples %u; "
            "SMBus status %02x pending %u\n", apu.interrupt_status, apu.interrupt_enable, apu.se_control,
            apu.front_end.control, apu.sample_counter, smbus.io.status, static_cast<u32>(smbus.io.pending));
    for (const auto *dsp : {&apu.gp, &apu.ep}) {
        const auto &c = dsp->cpu;
        fprintf(stderr, "[xbox-stuck]   %s: reset %x, %s, pc %06x sr %06x sp %x, %s%s, stopped %u (word %06x), "
                "instructions %llu, runs %llu, booted %.3f s ago, "
                "observed %.3f s behind, bootstrap pending %u\n", dsp == &apu.gp ? "GP" : "EP", dsp->reset_control,
                c.booted ? "booted" : "not booted", c.pc, c.sr, c.sp, c.halted ? "halted" : "running",
                c.frame_wait ? " (frame wait)" : "", static_cast<u32>(c.stopped), c.fault_word,
                static_cast<unsigned long long>(c.instructions), static_cast<unsigned long long>(dsp->run_calls),
                static_cast<f64>(static_cast<i64>(now() - c.booted_at)) / static_cast<f64>(timing_hz),
                static_cast<f64>(static_cast<i64>(now() - c.observed_ticks)) / static_cast<f64>(timing_hz), static_cast<u32>(c.bootstrap_pending));
    }
    for (u32 n = 0; n < usb.size(); ++n)
        fprintf(stderr, "[xbox-stuck]   USB%u: control %08x status %08x enable %08x\n", n, usb[n].control,
                usb[n].interrupt_status, usb[n].interrupt_enable);
    // Halted with interrupts off in the kernel is KeBugCheckEx: its code in EAX, then, on its
    // stack after the trap frame and exception record, the code again and its four parameters;
    // for 1Eh, an exception no handler took, the exception, its address and, for an access
    // violation, whether it wrote and where.
    const auto &r = cpu.regs;
    fprintf(stderr, "[xbox-stuck]   CPU: eip %08x esp %08x eax %08x ecx %08x edx %08x, %s, interrupts %s%s\n", r.EIP,
            r.ESP, r.EAX, r.ECX, r.EDX, cpu.halted ? "halted" : "running", r.F.IF ? "on" : "off",
            cpu.halted && !r.F.IF ? ": a bug check (code in eax)" : "");
    fprintf(stderr, "[xbox-stuck]   stack:");
    for (u32 n = 0; n < 12; ++n) {
        u32 physical = 0;
        if (!cpu.peek_translate(r.ESP + n * 4, physical)) break;
        fprintf(stderr, " %08x", u32_at(physical));
    }
    fprintf(stderr, "\n");
    // A bug check's trap frame, its first argument: the registers where the exception was taken.
    u32 frame_at = 0, frame_physical = 0;
    if (cpu.halted && !r.F.IF && cpu.peek_translate(r.ESP + 4, frame_physical)) frame_at = u32_at(frame_physical);
    const auto frame_word = [&](u32 index, u32 &value) {
        u32 physical = 0;
        if (!cpu.peek_translate(frame_at + index * 4, physical)) return false;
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
            if (!cpu.peek_translate(trap[15] + n, physical) || physical >= ram_size) break;
            fprintf(stderr, " %02x", ram_data()[physical]);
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
}
