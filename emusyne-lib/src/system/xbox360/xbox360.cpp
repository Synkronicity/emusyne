#include <set>
#include <optional>
#include <algorithm>
#include "helpers/host_call.h"
#include "helpers/ram_write_log.h"
#include "helpers/wall_stamp.h"
#include <chrono>
#include <thread>
#include <cmath>
#include <numeric>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "helpers/report_unmodelled.h"
#include "helpers/emu_rdtsc.h"
#include "xenos_tiling.h"
#include "helpers/sha1.h"
#include "helpers/test_env.h"
#include "xbox360.h"
#include "xbox360_bus.h"
#include "xbox360_patches.h"
#include "helpers/hardware_session.h"
#include "helpers/host_language.h"
#include "helpers/cpu_workers.h"
#include "helpers/host_debug.h"
#include "helpers/jit_guards.h"
#include "helpers/host_time_zone.h"
#include <ctime>
#if !defined(_WIN32)
#if !defined(_WIN32)
#include <unistd.h>
#endif
#endif
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#if !defined(_WIN32)
#include <dlfcn.h>
#else
// Windows has no dladdr: code addresses print without a symbol's name.
namespace {
struct Dl_info { const char *dli_sname = nullptr; void *dli_saddr = nullptr; };
[[maybe_unused]] int dladdr(const void *, Dl_info *) { return 0; }
} // namespace
#endif

void xbox360_set_host_timer(jsm_system *machine, const DYNAMIC::host_timer &timer) {
    auto &c = *static_cast<XBOX360::core *>(machine);
    c.host_clock = timer;
    c.host_clock_rates();
    if (c.real_time) c.real_time_start();
}

jsm_system *xbox360_new() {
    return new XBOX360::core();
}

// The host's page size (x86-64 Windows: always 4 KB).
static long host_page_bytes() {
#if defined(_WIN32)
    return 4096;
#else
    return getpagesize();
#endif
}

namespace XBOX360 {
// Real mode's chains asked whether keys fold (machine::fold_keys): folded, not for HRMOR's view, not
// for a VSID-0 TLB entry (the profile's line).
std::atomic<u64> fold_gate_counts[3]{};

// The picture: 720p until the GPU sets its own mode.
// The largest picture the output buffer holds (1080i/1080p's 1920x1080), and the picture before the
// CRTC is programmed.
static constexpr u32 MAX_PICTURE_WIDTH = 1920, MAX_PICTURE_HEIGHT = 1080, FIRST_WIDTH = 1280, FIRST_HEIGHT = 720;

core::core() {
    // The cycle tally (PPC::jit::cycle_tally), for each thread's speed on screen: on unless
    // XBOX360_CYCLE_TALLY=0, or under the MIR tier (its blocks do not count yet, and the tally
    // refuses links into them).
    if (const char *v = test_env("XBOX360_CYCLE_TALLY"); v && *v == '0') PPC::jit::cycle_tally = false;
    if (PPC::jit::mir_tier_mode()) PPC::jit::cycle_tally = false;
    if (const char *v = test_env("XBOX360_BLOCK_COUNT")) PPC::jit::block_count = *v != '0';
    std::snprintf(label, sizeof label, "Xbox 360");
    kind = jsm::systems::XBOX360;
    has.load_BIOS = true;
    has.set_audio_ring = true;
    for (u32 t = 0; t < THREADS; ++t) {
        PPC::core &c = threads[t];
        c.mem.ctx = this;
        c.mem.read = [](void *ctx, u64 ea, u32 size) { return static_cast<core *>(ctx)->read(ea, size); };
        c.mem.write = [](void *ctx, u64 ea, u32 size, u64 value) { static_cast<core *>(ctx)->write(ea, size, value); };
        c.mem.fetch = [](void *ctx, u64 ea) { return static_cast<core *>(ctx)->fetch(ea); };
        c.mem.mapping_changed = [](void *ctx, const PPC::mapping_change &m) { static_cast<core *>(ctx)->mapping_changed(m); };
        c.mem.ctrl_written = [](void *ctx, PPC::core &who, u32 v) {
            auto *m = static_cast<core *>(ctx);
            const machine_guard guard(*m);
            m->ctrl_written(who, v);
        };
        c.mem.external_check = [](void *ctx, PPC::core &who) {
            auto *m = static_cast<core *>(ctx);
            const u32 t = who.regs.pir;
            // Free running (each thread's own decrementer), one pending since EE was clear: taken
            // now, after the instruction that set EE, not at the next chunk's start (a chunk of
            // native code ends only at a timer or a kick).
            // The hint cleared first, then the state looked at: a touch or a decrementer after this
            // sets it again (PPC::core::irq_hint).
            std::atomic_ref<u8>(who.irq_hint).store(0, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const bool dec = m->dec_local && std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire);
            const auto rehint = [&] {
                if (!m->iic_none[t] || std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire)) who.hint_interrupt();
            };
            // Nothing new at the controller for this thread since it found nothing there: nothing to do.
            if (!dec && m->iic_none[t] && m->iic.version[t].load(std::memory_order_acquire) == m->iic_seen[t]) {
                rehint();
                return;
            }
            // Else the controller asked (its own lock) and the thread's own registers changed: the
            // machine's lock is not needed (XBOX360_LOCK_EVERY_TURN=1: taken, as before).
            std::optional<machine_guard> guard;
            if (m->lock_every_turn) guard.emplace(*m);
            const u32 version = m->iic.version[t].load(std::memory_order_acquire);
            m->take_external(who, dec);
            m->iic_seen[t] = version;
            m->iic_none[t] = m->iic.deliverable(t) == IIC::VECTOR_NONE;
            rehint();
        };
        c.mem.asked_in_place = [](void *ctx, PPC::core &who) { return static_cast<core *>(ctx)->asked_in_place(who); };
        c.mem.store_conditional = [](void *ctx, PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored) {
            return static_cast<core *>(ctx)->store_conditional(who, ea, size, expected, value, stored);
        };
        c.mem.host_call = [](void *ctx, PPC::core &who, u32 n, u64 &cycles) { return static_cast<core *>(ctx)->run_host_call(who, n, cycles); };
        c.shared = &cores[t / 2];
        c.second_thread = t & 1;
        c.own_time = false;
    }
    for (auto &c : threads)
        c.mem.code_invalidated = [](void *ctx, u64 ea) {
            auto *m = static_cast<core *>(ctx);
            const translation t = m->translate(ea, access::read);
            if (t.what != translation::kind::ram) return;
            const u32 page = static_cast<u32>(t.physical >> 12);
            if (!m->ci.holds_code(page)) return;
            const machine_guard guard(*m);
            m->ci.invalidate_page(page, PPC::ci::engine::gone::ICBI);
        };
    for (u32 t = 0; t < THREADS; ++t) iic.hints[t] = &threads[t].irq_hint;
    setup_ci();
    XBOX360::USB::wire_controller_ports(*this);
    soc.fuses = &fuses;
    // A first-board Xenon's CPU: DD3 or older by libxenon's board table. Whether launch units read
    // 0x710200 (DD2) instead is not settled; CB 8192 only asks whether it is below 0x710700.
    for (auto &c : threads) c.pvr = PPC::XENON_DD3_PVR;
    threads[0].stop("not powered on");
}

void core::describe_io() {
    if (io_described) return;
    io_described = true;
    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    auto &power = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(power.name, sizeof power.name, "Power");
    power.common_id = DBCID_ch_power;
    power.state = 1;
    auto &reset_button = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(reset_button.name, sizeof reset_button.name, "Reset");
    reset_button.common_id = DBCID_ch_reset;
    // The hard disk: a raw image of the drive (xbox360_hdd.cpp).
    pios.hard_disk.init(HID_DISC_DRIVE, true, true, true, false);
    pios.hard_disk.disc_drive.mechanism = DDM_generic_attach;
    pios.hard_disk.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        // A QCOW2 image the frontend opened (its reader), else a raw image mapped here.
        if (files.disc_rd.read_bytes)
            device.disc_drive.media_present =
                machine.attach_hard_disk_reader(files.disc_rd, files.disc_source, files.files.empty() ? "QCOW2" : files.files.front().name);
        else device.disc_drive.media_present = !files.files.empty() && machine.attach_hard_disk(files.files.front());
    };
    pios.hard_disk.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.detach_hard_disk();
        machine.pios.hard_disk.disc_drive.media_present = false;
    };
    // The DVD drive: a disc in it from power-on (xbox360_dvd.cpp). Its tray is not modelled yet.
    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_generic_attach;
    pios.optical_drive.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        device.disc_drive.media_present = !files.files.empty() && machine.insert_disc(files.files.front());
    };
    pios.optical_drive.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.eject_disc();
        machine.pios.optical_drive.disc_drive.media_present = false;
    };
    // The analogue outputs: the first audio engine's frames, 48 kHz 16-bit stereo (audio_frame).
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    pios.audio.audio_channel.sample_rate = 48000;
    pios.audio.audio_channel.left = pios.audio.audio_channel.right = 1;
    pios.audio.audio_channel.num = 2;
    pios.display.init(HID_DISPLAY, true, true, false, true);
    auto &display = pios.display.display;
    display.kind = jsm::CRT;
    display.enabled = true;
    display.fps = 3.2e9 * GPU::core::NTSC_FRAME_DEN / GPU::core::NTSC_FRAME_NUM; // the mode's, from finish_frame on
    display.cur_output_width = display.pixelometry.cols.visible = FIRST_WIDTH;
    display.cur_output_height = display.pixelometry.rows.visible = FIRST_HEIGHT;
    display.pixelometry.cols.max_visible = MAX_PICTURE_WIDTH;
    display.pixelometry.rows.max_visible = MAX_PICTURE_HEIGHT;
    display.pixelometry.outbuf_info = {MAX_PICTURE_WIDTH, MAX_PICTURE_HEIGHT};
    display.geometry.physical_aspect_ratio = {16, 9};
    display.cur_output_bpp = 32;
    for (u32 i = 0; i < 2; ++i) {
        display.allocate_output(i, static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT * 4);
        std::fill_n(static_cast<u32 *>(display.output[i]), static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT,
                    0xff000000u);
    }
}

// One host pause's time here in nanoseconds, for the spin hint's delay (0 where native code has none to make): the least
// of a few short runs.
static double host_pause_ns() {
#if defined(__x86_64__)
    double least = 1e9;
    for (int round = 0; round < 6; ++round) {
        constexpr int COUNT = 500;
        const auto from = std::chrono::steady_clock::now();
        for (int k = 0; k < COUNT; ++k) __builtin_ia32_pause();
        least = std::min(least, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - from).count() / COUNT);
    }
    return least;
#else
    return 0;
#endif
}

void core::reset() {
    free_stop();
    default_host_clock();
    // At power-on only core 0's thread 0 runs (CTRL[TE0] set); the others wait, suspended.
    // LPCR at power-on: TL set, the TLB loaded by software. Cell's power-on LPCR is zero, but on the
    // Xenon nothing writes TL or SDR1 (CB only sets RMI, read-modify-write, at CB+0x3490), and the
    // 4532 hypervisor reloads the TLB itself from its storage interrupts (HV+0x1100). Inferred.
    for (auto &c : cores) {
        c.reset();
        c.lpcr = PPC::LPCR_TL;
    }
    report_unmodelled("xbox360 threads", "LPCR[TL] set at power-on (the TLB loaded by software), as inferred from CB and the hypervisor");
    for (u32 t = 0; t < THREADS; ++t) {
        threads[t].reset();
        threads[t].regs.pir = t;
        threads[t].suspended = t != 0;
    }
    cores[0].ctrl = PPC::CTRL_TE0;
    ever_ran = {};
    ever_ran[0] = true;
    running = &threads[0];
    machine_cycles = 0;
    iic.reset();
    sata_dvd.reset();
    sata_hdd.reset();
    sata_delays = {};
    sata_lines = {};
    for (auto &e : ehci) e.reset();
    ehci_irq = {};
    for (u32 i = 0; i < ohci.size(); ++i) {
        ohci[i].port_count = i ? 5 : 4;
        ohci[i].frame_ticks = CLOCK_PERIOD;
        ohci[i].unsourced_descriptors =
            "root hub descriptor read: no source gives the 360's (power switching, over-current): the launch Xbox's values";
        ohci[i].reset();
    }
    ohci_irq = {};
    pci_reasserted = {};
    soc.reset();
    pci.reset();
    xenos_bridge.reset();
    pci_bridge.reset();
    {
        const audio_guard held(*this);
        audio.reset();
        audio_irq = false;
        audio_publish();
    }
    audio_io.store(0, std::memory_order_relaxed);
    xma_io.store(0, std::memory_order_relaxed);
    ethernet.reset();
    xma.reset();
    xmad.reset();
    xmad.run_jobs = [this](std::vector<std::function<void()>> &&jobs) { run_shared(std::move(jobs)); };
    xmad.settle_context = this;
    xmad.settle_ram = [](void *m, u32 physical, u32 bytes) { static_cast<core *>(m)->settle_kept(physical, bytes); };
    {
        const gpu_guard held(*this);
        xenos_gpu.reset();
    }
    apply_refresh();
    gpu_io.store(0, std::memory_order_relaxed);
    smc.reset();
    sfcx.reset(nand.size());
    post = 0;
    chain_done = false;
    fuse_control.clear();
    stop_reported = false;
    sram.fill(0);
    if (!firmware_ready) {
        threads[0].stop("no firmware: nand.bin, fuses.bin and key_1bl.bin are needed");
        return;
    }
    // The one kernel this core supports: another stops here, said (a 1888 flash had hung at frame 0).
    if (kernel_build != SUPPORTED_KERNEL) {
        threads[0].stop("the console's flash boots kernel 2.0.%u.0; only 2.0.%u.0 is supported: choose a firmware folder "
                        "holding a %u console's flash (nand.bin)", kernel_build, SUPPORTED_KERNEL, SUPPORTED_KERNEL);
        return;
    }
    // The options' settings into the flash at the first power-on; a reboot keeps the flash's own (the
    // console may have changed them, and the host's time zone query, localtime_r, faults inside
    // the EL1 host's run loop).
    if (!rebooting) apply_console_options();
    // Fresh zero pages each power-on, which the system maps as they are touched.
    if (ram_in_layer) {
        std::memset(ram, 0, RAM_SIZE);
        PPC::host_mmu::invalidate_all();
        PPC::host_mmu::invalidate_all_code();
    } else if (const std::lock_guard moved(xenos_gpu.cp.ram_moves); !take_ram_into_layer()) {
        ram_owned.reset(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
        ram = ram_owned.get();
    }
    if (!ram) {
        threads[0].stop("cannot allocate %llu MB of RAM", static_cast<unsigned long long>(RAM_SIZE >> 20));
        return;
    }
    // XBOX360_HW_WATCH=physical,bytes[,r|w|rw][,hits][,fFRAME] (xbox360_bus.h): parsed here, armed at
    // FRAME by the host memory layer (PPC::host_mmu::watch).
    if (const char *w = test_env("XBOX360_HW_WATCH"); w && *w && !hw_watch.bytes) {
        char *end{};
        hw_watch.physical = static_cast<u32>(std::strtoul(w, &end, 0));
        hw_watch.bytes = end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, &end, 0)) : 8u;
        while (end && *end == ',') {
            ++end;
            if (*end == 'r' || *end == 'w') {
                hw_watch.read = hw_watch.write = false;
                for (; *end == 'r' || *end == 'w'; ++end) (*end == 'r' ? hw_watch.read : hw_watch.write) = true;
            } else if (*end == 'f') {
                hw_watch.from_frame = std::strtoull(end + 1, &end, 0);
            } else {
                hw_watch.budget = std::strtoull(end, &end, 0);
            }
        }
        if (!EMUSYNE_HW_WATCH) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this build has no watch (build with -DEMUSYNE_HW_WATCH=1): nothing watched\n");
            hw_watch.bytes = 0;
        } else if (!hw_watch.bytes || (hw_watch.physical & 0xfff) + hw_watch.bytes > 0x1000 || hw_watch.physical + hw_watch.bytes > RAM_SIZE) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at %#x: one 4 KB page of RAM at most; nothing watched\n",
                         hw_watch.bytes, hw_watch.physical);
            hw_watch.bytes = 0;
        }
    }
    // XBOX360_TRACE=N prints thread XBOX360_TRACE_THREAD's (0 unless given) first N instructions,
    // or N from its XBOX360_TRACE_FROM'th on (through the interpreter: set XBOX360_NO_CI=1 to see
    // every one).
    for (auto &c : threads) c.trace = c.trace_from = 0;
    if (const char *trace = test_env("XBOX360_TRACE")) {
        const char *which = test_env("XBOX360_TRACE_THREAD");
        const char *from = test_env("XBOX360_TRACE_FROM");
        PPC::core &c = threads[which ? std::strtoul(which, nullptr, 0) % THREADS : 0];
        c.trace = std::strtoull(trace, nullptr, 0);
        c.trace_from = from ? std::strtoull(from, nullptr, 0) : 0;
    }
    trace_at = test_env("XBOX360_TRACE_AT") ? std::strtoull(test_env("XBOX360_TRACE_AT"), nullptr, 0) : 0;
    if (trace_at)
        for (auto &c : threads) c.trace_from = ~0ull;
    // XBOX360_PC_HITS=pc,pc,... (up to 32) prints each time any thread reaches one, 10,000 lines a
    // thread at most (through the interpreter: set XBOX360_NO_CI=1).
    for (auto &c : threads) {
        c.hit_count = c.hits_left = 0;
        c.hits_seen.clear();
        // XBOX360_PC_HITS_UNIQUE=1: each (pc, lr, r3) printed once per thread.
        c.hits_unique = test_env("XBOX360_PC_HITS_UNIQUE") != nullptr;
    }
    hits_from = 0;
    if (const char *hits = test_env("XBOX360_PC_HITS")) {
        for (const char *at = hits; *at && threads[0].hit_count < threads[0].hit_pcs.size();) {
            char *end = nullptr;
            const u64 pc = std::strtoull(at, &end, 0);
            if (end == at) break;
            for (auto &c : threads) {
                c.hit_pcs[c.hit_count++] = pc;
                c.hits_left = 10000;
            }
            // XBOX360_PC_HITS_FROM=cycles: the cached interpreter runs until then, and the hits count
            // from there (run_cpu arms them).
            if (const char *from = test_env("XBOX360_PC_HITS_FROM")) {
                hits_from = std::strtoull(from, nullptr, 0);
                for (auto &c : threads) c.hits_left = 0;
            }
            at = *end == ',' ? end + 1 : end;
        }
    }
    mmu_trace = test_env("XBOX360_MMU_TRACE") != nullptr;
    irq_latency = test_env("XBOX360_IRQ_LATENCY") != nullptr;
    sata_trace = test_env("XBOX360_SATA_TRACE") != nullptr;
    audio_trace = test_env("XBOX360_AUDIO_TRACE") != nullptr;
    if (const char *n = test_env("XBOX360_AUDIO_EVENTS")) audio_events.assign(std::max(1, std::atoi(n)), audio_event{});
    watch_physical = watch_length = watch_printed = 0;
    if (const char *w = test_env("XBOX360_WATCH"); w && *w) {
        char *end = nullptr;
        watch_physical = std::strtoull(w, &end, 0);
        watch_length = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 8;
    }
    census.clear();
    guest_patched = 0;
    host_calls_off = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "0");
    host_calls_verify = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "verify");
    pc_sample_from = test_env("XBOX360_PC_SAMPLE") ? std::strtoull(test_env("XBOX360_PC_SAMPLE"), nullptr, 0) : 0;
    hv_trace_from = test_env("XBOX360_HV_TRACE") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_HV_TRACE"), nullptr, 0)) : 0;
    stop_at = test_env("XBOX360_STOP_AT") ? std::strtoull(test_env("XBOX360_STOP_AT"), nullptr, 0) : 0;
    // XBOX360_NO_PARK=1: threads in the idle loop spin through their slices, as before parking.
    idle_parking = test_env("XBOX360_NO_PARK") == nullptr;
    // XBOX360_THREADED=1: the fixed clock's threads on host threads in quanta (run_parallel).
    // Real time runs them free (run_free) unless XBOX360_THREADED=0.
    {
        const char *threaded_env = test_env("XBOX360_THREADED");
        threads_allowed = threaded_env && std::strcmp(threaded_env, "0") != 0;
        free_allowed = !threaded_env || std::strcmp(threaded_env, "0") != 0;
    }
    // XBOX360_TIMING and XBOX360_STATE_HASH choose the clock over the "Timing" option (applied at
    // power-on after this): before 2026-12-04 the option won, so runs asked for the fixed clock ran
    // real time from frame 0.
    timing_forced = test_env("XBOX360_TIMING") || test_env("XBOX360_STATE_HASH");
    if (const char *timing = test_env("XBOX360_TIMING")) real_time = std::strcmp(timing, "fixed") != 0;
    if (test_env("XBOX360_STATE_HASH") && real_time) {
        std::fprintf(stderr, "[xbox360] XBOX360_STATE_HASH: the fixed clock (state hashes compare only on it)\n");
        real_time = false;
    }
    {
        set_wait_ticks();
        // XBOX360_POLL_PARK=0: no poll park; XBOX360_POLL_CHECK_US (100) how often a parked thread looks at
        // its word, XBOX360_POLL_MOST_US (2000) its longest park. Set before any code is built (native code's
        // store-conditionals carry the wake's call only with it).
        {
            const char *pp = test_env("XBOX360_POLL_PARK");
            poll_park_allowed = real_time && !(pp && *pp == '0');
            const char *wl = test_env("XBOX360_WAIT_LOOPS");
            wait_loops_on = real_time && !(wl && *wl == '0');
            wait_parked.store(0, std::memory_order_relaxed);
            for (auto &l : wait_lines) l.store(0, std::memory_order_relaxed);
            for (auto &k : wait_samples) k = {};
            wait_look_at = wait_pc = wait_delay = wait_parks = wait_ticks = wait_looks = {};
            wait_tries = {};
            wait_from_ask = {};
            wait_at_site = {};
            wait_quiet_until = {};
            wait_quiet_shift = {};
            for (auto &at : wait_parked_at) at.store(0, std::memory_order_relaxed);
            wait_touched.store(0, std::memory_order_relaxed);
            wait_round_at = 0;
            wait_counts.clear();
            wait_refusals.clear();
            // RAM is fresh: the loops' own calls went with it.
            wait_site_count.store(0, std::memory_order_relaxed);
            for (wait_site &k : wait_sites) {
                k.ea = 0, k.physical = k.displaced = 0;
                k.steps.store(0, std::memory_order_relaxed);
                for (auto *n : {&k.hits, &k.parks, &k.ticks, &k.ticks_then}) n->store(0, std::memory_order_relaxed);
                k.retired.store(false, std::memory_order_relaxed);
            }
            poll_parked.store(0, std::memory_order_relaxed);
            apply_poll_park();
            free_hold.store(false, std::memory_order_relaxed);
            held_threads.store(0, std::memory_order_relaxed);
            for (auto &w : poll_watch) w.store(~0ull, std::memory_order_relaxed);
            poll_yield_at = poll_yield_sp = poll_parks = poll_park_ticks = poll_changed = poll_timeouts = {};
            poll_physical = poll_initial = poll_limit = {};
            poll_bytes = poll_site_of = {};
            poll_parks_seen = poll_park_ticks_seen = {};
            poll_store_wakes.store(0, std::memory_order_relaxed);
            poll_count.store(0, std::memory_order_relaxed);
            const std::lock_guard held(poll_lock);
            poll_looked.clear();
        }
        halt_report = real_time;
        yield_last = yield_sleeps = yield_sleep_ticks = {};
        yield_run = delay_run = {};
        delay_polls = delay_began = {};
        delay_parked = {};
        yield_parked.store(0, std::memory_order_relaxed);
        // XBOX360_PARK_US=n: a park's limit (default 1000 us); 0, no parks (set_wait_ticks). Real time only:
        // the fixed clock's code is left as it is, so its state hashes are unchanged.
        park_events.store(0, std::memory_order_relaxed);
        parked.store(0, std::memory_order_relaxed);
        park_seen = park_sleeps = park_quick = park_timeouts = park_ticks = {};
        park_sites.store(0, std::memory_order_relaxed);
        barrier_count.store(0, std::memory_order_relaxed);
        {
            const std::lock_guard catching(catcher_lock);
            catcher = {};
        }
        for (auto *n : {&barriers_met, &barriers_alone, &barriers_waited, &barriers_late}) n->store(0, std::memory_order_relaxed);
        barrier_since.fill(0);
    }
    rt_waits = rt_wait_ticks = 0;
    rt_stats_every = test_env("XBOX360_RT_STATS") ? std::strtoull(test_env("XBOX360_RT_STATS"), nullptr, 0) : 0;
    rt_stats_counter = rt_stats_machine = rt_stats_wait = 0;
    if (const char *hitch = test_env("XBOX360_HITCH_MS")) hitch_ns = std::strtoull(hitch, nullptr, 0) * 1'000'000ull;
    hitch_counter = hitch_lines = hitch_at = hitch_switch = hitch_fronts = 0;
    hitch_by_front = false;
    switch_at.store(0, std::memory_order_relaxed), switch_gap.store(0, std::memory_order_relaxed);
    rt_suspended = false;
    if (real_time) real_time_start();
    quantum = test_env("XBOX360_QUANTUM") ? std::max<u64>(1024, std::strtoull(test_env("XBOX360_QUANTUM"), nullptr, 0)) : 65536;
    park_stats_every = test_env("XBOX360_PARK_STATS") ? std::strtoull(test_env("XBOX360_PARK_STATS"), nullptr, 0) : 0;
    park_stats = {};
    park_skipped = park_from = 0;
    state_period = test_env("XBOX360_STATE_HASH") ? std::strtoull(test_env("XBOX360_STATE_HASH"), nullptr, 0) : 0;
    state_next = state_period;
    slice_log_from = slice_log_to = 0;
    gpu_trace_from = gpu_trace_to = 0;
    sync_resolves = test_env("XBOX360_SYNC_RESOLVES") != nullptr;
    // XBOX360_SYNC_RESOLVES=N (N above 1): from frame N on only (past a game's loading).
    sync_resolves_from = sync_resolves ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SYNC_RESOLVES"), nullptr, 0)) : 0;
    if (sync_resolves_from <= 1) sync_resolves_from = 0;
    profile_stop();
    stall_stop();
    // XBOX360_LATE_LEAST=0 (a test switch): a late frame's turns not bounded by its least, as before 2026-12-23.
    late_least = !(test_env("XBOX360_LATE_LEAST") && test_env("XBOX360_LATE_LEAST")[0] == '0');
    stall_watch_ms = test_env("XBOX360_STALL_WATCH") ? std::strtoull(test_env("XBOX360_STALL_WATCH"), nullptr, 0) : 0;
    profile_from = profile_to = 0;
    profile_trigger.clear();
    tlb_census_from = tlb_census_to = 0;
    if (const char *e = test_env("XBOX360_TLB_CENSUS")) {
        char *end{};
        tlb_census_from = std::strtoull(e, &end, 0);
        tlb_census_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : tlb_census_from + 600;
    }
    if (const char *e = test_env("XBOX360_GUEST_PROFILE")) {
        char *end{};
        if (e[0] == '@') {
            // The file, then the window's length in frames: from and to set when it appears.
            const char *comma = std::strchr(e, ',');
            profile_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            const u64 length = comma ? std::strtoull(comma + 1, &end, 0) : 600;
            profile_from = ~0ull - 1;
            profile_to = ~0ull - 1;
            profile_count = length;
        } else {
            profile_from = std::strtoull(e, &end, 0);
            profile_to = end && *end == ',' ? std::strtoull(end + 1, &end, 0) : profile_from + 600;
        }
        profile_us = end && *end == ',' ? std::max<u64>(10, std::strtoull(end + 1, nullptr, 0)) : 100;
    }
    gpu_trace_trigger.clear();
    if (const char *e = test_env("XBOX360_GPU_TRACE_FRAMES")) {
        char *end{};
        if (e[0] == '@') {
            const char *comma = std::strchr(e, ',');
            gpu_trace_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            gpu_trace_count = comma ? std::strtoull(comma + 1, nullptr, 0) : 1;
            gpu_trace_from = gpu_trace_to = ~0ull - 1; // off till the file appears
        } else {
            gpu_trace_from = std::strtoull(e, &end, 0);
            gpu_trace_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : gpu_trace_from + 1;
        }
    }
    xenos_gpu.cp.tracing.store(!gpu_trace_to, std::memory_order_relaxed);
    // XBOX360_DUMP=path[,first frame[,frames]]: the draw packets dumped (xenos_dump.h) for xenos-replay.
    xenos_gpu.cp.frame.store(0, std::memory_order_relaxed);
    xenos_gpu.cp.dumper.reset();
    if (const char *e = test_env("XBOX360_DUMP")) {
        auto d = std::make_unique<XENOS::dump_writer>();
        std::string error;
        if (d->open(e, XENOS::REG::REGISTER_COUNT, error)) {
            std::fprintf(stderr, "[xbox360] dumping draws to %s\n", d->path.c_str());
            xenos_gpu.cp.dumper = std::move(d);
        } else {
            std::fprintf(stderr, "[xbox360] %s\n", error.c_str());
        }
    }
    if (const char *e = test_env("XBOX360_SLICE_LOG")) {
        char *end{};
        slice_log_from = std::strtoull(e, &end, 0);
        slice_log_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull;
    }
    ci.invalidate_all();
    ci.stats = {};
    ci_enabled = ram_in_layer && !test_env("XBOX360_NO_CI");
    ci.verify = test_env("XBOX360_CI_VERIFY") != nullptr;
    ci.key_stats = test_env("XBOX360_KEY_STATS") != nullptr;
    // The JIT (X360_PPC_JIT_DESIGN.md): on wherever the CI runs and the host gives a code pool;
    // XBOX360_NO_JIT=1 leaves the CI alone (to check one against the other).
    ci.jit = test_env("XBOX360_NO_JIT") == nullptr && !ci.verify;
    // XBOX360_JIT_CENSUS=1: native code counts what it runs (printed with the CI's counters).
    ci.census = test_env("XBOX360_JIT_CENSUS") != nullptr;
    ci.exit_census = test_env("XBOX360_EXIT_CENSUS") != nullptr;
    // XBOX360_GUEST_PROFILE: blocks keep PPC::core::profile_pc (from the start: native code is
    // built with the stores or without).
    ci.profile = test_env("XBOX360_GUEST_PROFILE") != nullptr;
    // XBOX360_JIT_NO_TRACES=1: native code a block at a time, as before traces (to bisect).
    ci.traces = test_env("XBOX360_JIT_NO_TRACES") == nullptr;
    // The spin hint's delay. On the console or r31,r31,r31 gives the thread's core up for 16 cycles (5 ns), and the spin
    // counts around it were chosen with that in every round; in native code it cost nothing, a round of
    // RtlEnterCriticalSection's counted spin took ~3 ns where the console's takes ~8, and the lock was seldom won before
    // the count ran out: then an event wait, the dispatcher's lock twice and an IPI for each miss (Rise of the Tomb
    // Raider's ridge: 79-85% of pictures at two refreshes; with the delay 93-94%, half the IPIs, the dispatcher spinlock's
    // waits a quarter). As many host pauses as come nearest SPIN_HINT_NS, one at least (one is 19 ns on Zen 2, ~43 on
    // Intel since Skylake, ~3 before); 64 made the main thread spin a tenth of its time away. XBOX360_SPIN_PAUSE=n: that
    // many (0: none, as before).
    {
        constexpr double SPIN_HINT_NS = 20;
        const double one = host_pause_ns();
        ci.spin_pause = one > 0 ? static_cast<u32>(std::clamp(std::lround(SPIN_HINT_NS / one), 1l, 64l)) : 0;
        if (const char *n = test_env("XBOX360_SPIN_PAUSE")) ci.spin_pause = static_cast<u32>(std::min<unsigned long>(std::strtoul(n, nullptr, 10), 64));
        static bool said = false;
        if (!said && one > 0) {
            said = true;
            std::fprintf(stderr, "[xbox360] spin hints: %u host pause%s each (one takes %.1f ns here)\n", ci.spin_pause, ci.spin_pause == 1 ? "" : "s", one);
        }
    }
    // Compiled where each block is built, on the running thread (for checking), or queued for the
    // workers (the default). XBOX360_JIT_SYNC=hot: where the default compiles (hot entries, traces),
    // but at once on the running thread (the bench's mode).
    ci.jit_sync = test_env("XBOX360_JIT_SYNC") != nullptr;
    ci.jit_sync_hot = ci.jit_sync && !std::strcmp(test_env("XBOX360_JIT_SYNC"), "hot");
    ci.wake_worker = [](void *opaque) { static_cast<core *>(opaque)->wake_compiler(); };
    ci.wake_opaque = this;
    for (auto &c : threads) c.census = test_env("XBOX360_CENSUS") ? &census : nullptr;
    xlat_enabled = test_env("XBOX360_NO_XLAT_CACHE") == nullptr;
    xlat = {};
    ++xlat_epoch;
    mapping_changes = 0;
    generation_causes = {};
    hid6_seen = 0;
    kernel_seen = kernel_runs = false;
    xenos_gpu.connect(ram, RAM_SIZE);
    xenos_gpu.machine = this;
    xenos_gpu.surface_written = [](void *m, u32 address, bool changed) { static_cast<core *>(m)->note_flip(address, changed, false); };
    xenos_gpu.cp.swap_machine = this;
    xenos_gpu.cp.swap_resolved = [](void *m, u32 begin, u32 end, u64 serial) { return static_cast<core *>(m)->swap_resolved(begin, end, serial); };
    xenos_gpu.cp.swap_compose = [](void *m) { static_cast<core *>(m)->swap_compose(); };
    swaps = {};
    xenos_gpu.graphics_interrupt = [](void *m, char *why, size_t why_size) {
        return static_cast<core *>(m)->graphics_interrupt(why, why_size);
    };
    xenos_gpu.ana_write = [](void *m, u32 reg, u32 value) {
        auto &smc = static_cast<core *>(m)->smc;
        smc.ana[reg] = value;
        smc.ana_written[reg] = true;
        report_unmodelled("xbox360 SMC", "ANA register written (through XDVO): kept, no video output modelled (register)", reg);
    };
    xenos_gpu.interrupt = [](void *m, u32 mask, char *why, size_t why_size) {
        return static_cast<core *>(m)->gpu_interrupt(mask, why, why_size);
    };
    // Marking pages kept revokes them from the CPUs' mappings (the VM's tables): from the command processor's host
    // thread, an errand (in_gpu_vcpu); unmarking only clears bits.
    xenos_gpu.kept_pages = [](void *m, u32 begin, u32 end, bool on) {
        auto &k = *static_cast<core *>(m);
        if (!on || !k.gpu_errands_now()) return k.mark_kept(begin, end, on);
        k.in_gpu_vcpu(+[](const u64 *a) {
            reinterpret_cast<core *>(a[0])->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[2]), true);
            return true;
        }, reinterpret_cast<u64>(&k), begin, end);
    };
    xenos_gpu.kept_page = [](void *m, u32 physical) { return static_cast<core *>(m)->kept_page(physical); };
    xenos_gpu.page_story = [](void *m, u32 physical, char *out, size_t size) { static_cast<core *>(m)->page_story(physical, out, size); };
    xenos_gpu.keep_pages = [](void *m, u32 begin, u32 end, u64 serial, std::vector<u32> *taken) {
        auto &k = *static_cast<core *>(m);
        if (!k.gpu_errands_now()) return k.mark_kept(begin, end, true, serial, taken);
        k.errand_taken.clear();
        k.in_gpu_vcpu(+[](const u64 *a) {
            auto *c = reinterpret_cast<core *>(a[0]);
            c->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[1] >> 32), true, a[2], a[3] ? &c->errand_taken : nullptr);
            return true;
        }, reinterpret_cast<u64>(&k), begin | (u64{end} << 32), serial, taken != nullptr);
        if (taken) taken->insert(taken->end(), k.errand_taken.begin(), k.errand_taken.end());
    };
    xenos_gpu.take_back = [](void *m, u32 begin, u32 end) { return static_cast<core *>(m)->take_back(begin, end); };
    xenos_gpu.cp.port.kept_bits = kept_bits.data();
    xenos_gpu.cp.port.kept_serials = kept_serials.data();
    XENOS::set_kept_bits(kept_bits.data());
    xenos_gpu.memory_written = [](void *m) {
        static_cast<core *>(m)->park_event_sources[0].fetch_add(1, std::memory_order_relaxed);
        static_cast<core *>(m)->note_event();
        static_cast<core *>(m)->wait_gpu_wrote();
    };
    boot_stand_in();
}

core::~core() {
    if (xenos_gpu.cp.stop_readers) xenos_gpu.cp.stop_readers();
    if (PPC::store_wake_ctx == this) {
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    // A sampler still running (the run ended inside its window): stopped here, on the host.
    if (profile_thread.joinable()) {
        profile_running.store(false, std::memory_order_release);
        profile_thread.join();
    }
    if (stall_thread.joinable()) {
        stall_running.store(false, std::memory_order_release);
        stall_thread.join();
    }
    stop_workers();
    if (ram_in_layer) {
        jsm::g_ram_write_log.detach();
        PPC::host_mmu::teardown();
    }
}

// The workers asked to return: std::threads joined here; at EL1 the host adapter joins its own
// (el1::stop_x360_workers, which calls this through g_cpu_workers.stop first).
void core::stop_workers() {
    if (!pool.started) return;
    place_host_thread(-1, CORES); // (this thread ran the first core)
    free_stop();
    pool.quit = true;
    pool.generation.fetch_add(1, std::memory_order_release);
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start)
        for (unsigned k = 1; k < (device_thread ? HOST_THREADS : THREADS); ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    else pool.kick.notify_all();
    for (auto &w : pool.workers) w.join();
    pool.workers.clear();
    // `quit` stays set: at EL1 nothing is joined here, and a worker that wakes later must still see
    // it. A new start clears it.
    pool.started = false;
}

// Threaded mode may run: allowed, every thread started (none suspended: the hypervisor's CTRL
// bring-up and anything that suspends a thread run in lockstep), and no debug switch that needs the
// fixed interleaving (traces, PC hits, state hashes, slice logs, watches, the MMU trace).
bool core::parallel_ready() const { return threads_allowed && threads_may_split(); }

bool core::threads_may_split() const {
    // At EL1 the workers must come from the host adapter: a thread started from inside the VM faults.
    // The adapter says so; RAM in the layer on a 16 KB-page host means EL1 too (process mode keeps RAM out of it there).
    if (ram_in_layer && !g_cpu_workers.start && (g_cpu_workers.resident || host_page_bytes() != 4096)) return false;
    if (hits_from || state_period || slice_log_to || trace_at || watch_length || mmu_trace) return false;
    for (const auto &c : threads)
        if (c.suspended || c.trace || c.hit_count) return false;
    return true;
}

// One quantum on host threads of their own: the machine's own thread runs thread 0, five workers
// threads 1-5, each `slice` instructions at once with the others (the plain interpreter in this
// phase), then all meet here again. At EL1 the workers are the host adapter's (helpers/
// cpu_workers.h: vCPUs of their own, asleep in WFI between quanta); elsewhere std::threads.
// Host threads' names (name_host_thread) in Microsoft's numbering: hardware threads 0-5, core n holding threads 2n and
// 2n+1. A host thread's own index (worker_loop's) is not a hardware thread's past core 0's.
static constexpr std::array<const char *, 3> CORE_NAMES{"Xenon core 0 (hardware threads 0-1)", "Xenon core 1 (hardware threads 2-3)",
                                                       "Xenon core 2 (hardware threads 4-5)"};
static constexpr std::array<const char *, 6> HW_THREAD_NAMES{"Xenon thread 0 (core 0)", "Xenon thread 1 (core 0)",
                                                            "Xenon thread 2 (core 1)", "Xenon thread 3 (core 1)",
                                                            "Xenon thread 4 (core 2)", "Xenon thread 5 (core 2)"};

int core::worker_loop(unsigned index) {
    if (index == DEVICE) {
        name_host_thread(gpu_thread ? "360 devices (clock, audio, disc)" : "360 devices and Xenos command processor");
        return device_loop();
    }
    if (index == GPUT && gpu_thread && g_cpu_workers.host_thread_setup && !(test_env("XBOX360_GPU_HOST") && test_env("XBOX360_GPU_HOST")[0] == '0')) {
        // The command processor on a host thread of its own, outside the VM (XBOX360_GPU_HOST=0: on this vCPU, as before).
        // Red Dead Redemption's town 21.2 pictures a second against 19.6 (four runs each, alternating, a quiet window), its
        // renderer calls direct and its waits a condition variable's; its capture costs the same either way. What edits the
        // VM's page tables (the RAM write log's re-arm, kept pages) is this vCPU's errand (in_gpu_vcpu), inside the VM: from
        // the host thread it corrupted memory. This vCPU waits for it, so the machine's workers end as before.
        name_host_thread("360 GPU vCPU (its command processor on the host)");
        gpu_host_done.store(false, std::memory_order_relaxed);
        gpu_on_host.store(true, std::memory_order_release);
        host_call(+[](void *self) {
            auto &m = *static_cast<core *>(self);
            m.gpu_host_thread = std::thread([&m] {
                g_cpu_workers.host_thread_setup();
                tls_gpu_host = true;
                name_host_thread("Xenos command processor");
                m.gpu_loop();
                m.gpu_host_done.store(true, std::memory_order_release);
                g_cpu_workers.wake(g_cpu_workers.host, GPUT);
            });
            return 0;
        }, this);
        // Its errands (in_gpu_vcpu) run here, inside the VM, between its sleeps.
        while (!gpu_host_done.load(std::memory_order_acquire)) {
            if (gpu_errand.posted.exchange(false, std::memory_order_acq_rel)) {
                gpu_errand.result = gpu_errand.fn(gpu_errand.args);
                {
                    const std::lock_guard held(free_bells[GPUT].lock);
                    gpu_errand.done.store(true, std::memory_order_release);
                }
                free_bells[GPUT].cv.notify_all();
                continue;
            }
            g_cpu_workers.sleep(g_cpu_workers.host);
        }
        host_call(+[](void *self) {
            static_cast<core *>(self)->gpu_host_thread.join();
            return 0;
        }, this);
        gpu_on_host.store(false, std::memory_order_release);
        return 0;
    }
    if (index == GPUT) {
        if (gpu_thread) name_host_thread("Xenos command processor");
        // Its timed waits are the held ring's polls and the millisecond's retry: late by the host timer's tens of
        // microseconds is no matter, and spinning to them kept its host thread at a whole core (Red Dead's town: ~10,000
        // polls a second, each wait's last 60 us spun). XBOX360_GPU_PRECISE_SLEEP=1: as before.
        const bool lax = gpu_thread && g_cpu_workers.lax_sleep && !test_env("XBOX360_GPU_PRECISE_SLEEP");
        if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, true);
        const int rc = gpu_thread ? gpu_loop() : 0;
        if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, false); // the vCPU's next role precise again
        return rc;
    }
    if (index == HELPER && helper_thread) name_host_thread("360 helper (shared jobs)");
    if (index == COMPILER && compile_thread) return compiler_loop();
    // The helper, or a host vCPU past what the machine asked for: returns at once.
    if (index >= HELPER) return index == HELPER && helper_thread ? helper_loop() : 0;
    u32 seen = 0;
    bool bound = false;
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        while (pool.generation.load(std::memory_order_acquire) == seen) {
            // Idle: the machine's shared work, then the JIT's queued compiles (X360_PPC_JIT_DESIGN.md
            // section 6.2).
            if (!pool.quit && (work_one() || ci.work_one())) continue;
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.generation.load(std::memory_order_acquire) != seen || ci.work_waiting() ||
                work.waiting.load(std::memory_order_acquire))
                continue;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else pool.kick.wait(k, std::memory_order_acquire);
        }
        seen = pool.generation.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (!bound) {
            // This host thread's own vCPU record in the host memory layer, for the cached interpreter.
            if (ram_in_layer) PPC::host_mmu::bind_thread(index);
            bound = true;
        }
        // Three cores: workers past the cores' only compile (the loop above, until the next start).
        if (free_running.load(std::memory_order_acquire) && core_mode && !runs_core(index)) {
            name_host_thread("PowerPC JIT compiles");
            continue;
        }
        if (free_running.load(std::memory_order_acquire) && core_mode) {
            free_inside.fetch_add(1, std::memory_order_acq_rel);
            core_loop(index, 0);
            if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
                else free_inside.notify_all();
            }
            continue;
        }
        if (free_running.load(std::memory_order_acquire)) {
            // Free running: this worker's own thread, chunk after chunk, asleep while it has
            // nothing to run, until free_stop.
            free_inside.fetch_add(1, std::memory_order_acq_rel);
            PPC::core &c = threads[index];
            tls_cpu = &c;
            name_host_thread(HW_THREAD_NAMES[index]);
            bool was_held = false;
            while (free_running.load(std::memory_order_acquire) && !pool.quit) {
                // The frontend's pause: nothing run (begin_hold); its timer armed again after.
                const bool held = free_hold.load(std::memory_order_acquire);
                if (held) hold_here(index);
                else if (was_held && dec_local && arm_running) arm_dec(c);
                was_held = held;
                microsleep_arm(index);
                if (!held && free_turn(c)) {
                    microsleep_after(index);
                    continue;
                }
                free_where[index].store(6, std::memory_order_relaxed);
                // (The JIT's compiles are the compile thread's where there is one: this thread's guest thread is deaf for
                // as long as one takes.)
                if (host_work_one(index, !compile_thread)) continue;
                free_where[index].store(3, std::memory_order_relaxed);
                free_wait(index, held ? 0 : look_again_at(index));
            }
            tls_cpu = nullptr;
            if (el1 && timer_at[index]) {
                host_clock.disarm();
                timer_at[index] = 0;
            }
            if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
                else free_inside.notify_all();
            }
            continue;
        }
        if (pool.runs[index]) {
            tls_cpu = &threads[index];
            if (ci_enabled) ci.run(threads[index], pool.slice);
            else threads[index].run(pool.slice);
            tls_cpu = nullptr;
        } else {
            // Its guest thread parked this quantum: compiles while another worker still runs.
            while (pool.remaining.load(std::memory_order_acquire) > 1 && ci.work_one()) {}
        }
        if (pool.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else pool.remaining.notify_one();
        }
    }
}

bool core::ensure_workers() {
    if (pool.started) return true;
    pool.quit = false;
    // The device thread too, where the host has a vCPU for it (at EL1) and XBOX360_DEVICE_THREAD
    // is not 0: then the guest threads' workers are 1-5 and it is DEVICE.
    {
        const char *device = test_env("XBOX360_DEVICE_THREAD");
        device_thread = !(device && device[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= THREADS);
        const char *timeline = test_env("XBOX360_DEVICE_TIMELINE");
        device_timeline = device_thread && !(timeline && timeline[0] == '0');
        const char *poll = test_env("XBOX360_DEVICE_POLL_US");
        device_poll_ticks = std::max<u64>(1, host_clock.counter_hz * (poll ? std::strtoull(poll, nullptr, 10) : 20) / 1'000'000);
    }
    {
        // On by default (XBOX360_HELPER=0 turns it off): at BioShock Infinite's title screen, with the
        // larger render pool, 12.2 -> 17.7 front-buffer resolves a second (2026-12-08).
        const char *helper = test_env("XBOX360_HELPER");
        helper_thread = device_thread && !(helper && helper[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= HELPER);
    }
    {
        const char *gpu = test_env("XBOX360_GPU_THREAD");
        const char *stops = test_env("XBOX360_CLOCK_STOPS");
        gpu_thread = device_timeline && helper_thread && !(gpu && gpu[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= GPUT);
        clock_runs_on = gpu_thread && real_time && !(stops && stops[0] == '1');
    }
    {
        const char *compiles = test_env("XBOX360_COMPILE_THREAD");
        compile_thread = gpu_thread && !(compiles && compiles[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= COMPILER);
    }
    const unsigned WORKERS = compile_thread ? COMPILER : gpu_thread ? GPUT : helper_thread ? HELPER : device_thread ? THREADS : THREADS - 1;
    if (g_cpu_workers.start) {
        g_cpu_workers.stop = [](void *arg) { static_cast<core *>(arg)->stop_workers(); };
        g_cpu_workers.stop_arg = this;
        if (!g_cpu_workers.start(g_cpu_workers.host, WORKERS,
                                 [](void *arg, unsigned index) { return static_cast<core *>(arg)->worker_loop(index); }, this))
            return false;
    } else {
        // At EL1 (the adapter says so, or RAM in the layer on a 16 KB-page host) a thread started from inside the VM faults.
        if (ram_in_layer && (g_cpu_workers.resident || host_page_bytes() != 4096)) return false;
        for (unsigned k = 1; k <= WORKERS; ++k) pool.workers.emplace_back([this, k] { worker_loop(k); });
    }
    pool.started = true;
    return true;
}

bool core::host_work_one(u32 worker, bool compiles) {
    const u64 from = host_clock.counter();
    const bool job = !helper_thread && work_one();
    if (!job && !(compiles && ci.work_one())) return false;
    // The ticks with the kind in the low bit (a shared job 1, a compile 0), so the longest says which it was.
    const u64 took = (host_clock.counter() - from) << 1 | (job ? 1 : 0);
    host_work_count[worker].fetch_add(1, std::memory_order_relaxed);
    host_work_ticks[worker].fetch_add(took >> 1, std::memory_order_relaxed);
    for (u64 was = host_work_longest[worker].load(std::memory_order_relaxed);
         took > was && !host_work_longest[worker].compare_exchange_weak(was, took, std::memory_order_relaxed);) {}
    return true;
}

bool core::work_one() {
    if (!work.waiting.load(std::memory_order_acquire)) return false;
    std::function<void()> job;
    {
        const std::lock_guard held(work.lock);
        if (work.jobs.empty()) return false;
        job = std::move(work.jobs.back());
        work.jobs.pop_back();
        work.waiting.fetch_sub(1, std::memory_order_acq_rel);
    }
    job();
    work.unfinished.fetch_sub(1, std::memory_order_acq_rel);
    return true;
}

void core::wake_workers() {
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start) {
        // The helper takes the shared jobs where there is one: the guest threads' hosts are left be.
        if (helper_thread) g_cpu_workers.wake(g_cpu_workers.host, HELPER);
        else
            for (unsigned k = 1; k < THREADS; ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    } else pool.kick.notify_all();
}

// On the command processor's host thread: `fn` run by its vCPU inside the VM, waited for (gpu_vm_errand). Anywhere
// else, run here.
bool core::gpu_errands_now() const {
    // XBOX360_GPU_ERRAND=0 (a test switch): run here even on the host thread, as before (it corrupts memory).
    static const bool errands = !(test_env("XBOX360_GPU_ERRAND") && test_env("XBOX360_GPU_ERRAND")[0] == '0');
    return errands && tls_gpu_host && gpu_on_host.load(std::memory_order_acquire);
}

bool core::in_gpu_vcpu(bool (*fn)(const u64 *args), u64 a0, u64 a1, u64 a2, u64 a3) {
    if (!gpu_errands_now()) {
        const u64 args[4]{a0, a1, a2, a3};
        return fn(args);
    }
    gpu_errand.fn = fn;
    gpu_errand.args[0] = a0, gpu_errand.args[1] = a1, gpu_errand.args[2] = a2, gpu_errand.args[3] = a3;
    gpu_errand.done.store(false, std::memory_order_relaxed);
    gpu_errand.posted.store(true, std::memory_order_release);
    g_cpu_workers.wake(g_cpu_workers.host, GPUT);
    std::unique_lock held(free_bells[GPUT].lock);
    free_bells[GPUT].cv.wait(held, [&] { return gpu_errand.done.load(std::memory_order_acquire); });
    return gpu_errand.result;
}

// The helper's loop: the shared jobs as they come, asleep between them, until the workers stop.
int core::helper_loop() {
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        if (pool.quit) return 0;
        if (work_one()) continue;
        const u32 k = pool.kick.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (work.waiting.load(std::memory_order_acquire)) continue;
        if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
        else pool.kick.wait(k, std::memory_order_acquire);
    }
}

// The compile thread's loop: the JIT's queued compiles as they come, asleep between them, until the workers stop.
int core::compiler_loop() {
    name_host_thread("PowerPC JIT compiles");
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        if (pool.quit) return 0;
        // The dropped blocks the timeline's thread left to this one (free_collect): here alone, in front of the compiles.
        if (ci.collect_waiting()) {
            ci.collect_asked_now();
            continue;
        }
        if (ci.work_one()) continue;
        const u32 k = pool.kick.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (el1) {
            // (Said before the queue is looked at once more, a full barrier between, as wake_compiler queues before it asks.)
            compiler_asleep.store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!ci.work_waiting() && !ci.collect_waiting()) g_cpu_workers.sleep(g_cpu_workers.host);
            compiler_asleep.store(false, std::memory_order_relaxed);
        } else if (!ci.work_waiting() && !ci.collect_waiting()) pool.kick.wait(k, std::memory_order_acquire);
    }
}

void core::submit_shared(std::function<void()> &&job) {
    {
        const std::lock_guard held(work.lock);
        work.unfinished.fetch_add(1, std::memory_order_acq_rel);
        work.jobs.push_back(std::move(job));
        work.waiting.fetch_add(1, std::memory_order_release);
    }
    wake_workers();
}

void core::run_shared(std::vector<std::function<void()>> &&jobs) {
    if (!pool.started || threaded) {
        for (auto &job : jobs) job();
        return;
    }
    {
        const std::lock_guard held(work.lock);
        work.unfinished.fetch_add(static_cast<u32>(jobs.size()), std::memory_order_acq_rel);
        for (auto &job : jobs) work.jobs.push_back(std::move(job));
        work.waiting.fetch_add(static_cast<u32>(jobs.size()), std::memory_order_release);
    }
    wake_workers();
    while (work.unfinished.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
}

void core::wake_compiler() {
    if (!pool.started) return;
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start) {
        // The compile thread where there is one, if it sleeps (a wake takes the host some 13 us, half of what a trace takes to
        // compile; awake, it goes on until the queue is empty). Free running on six hosts, it alone (the guest threads' take
        // none); on three, a worker without a core of its own beside it for each 8 it is behind.
        const bool free = free_running.load(std::memory_order_acquire);
        if (compile_thread) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (compiler_asleep.load(std::memory_order_relaxed) && compiler_asleep.exchange(false, std::memory_order_acq_rel))
                g_cpu_workers.wake(g_cpu_workers.host, COMPILER);
            if (free && !core_mode) return;
            if (const u32 behind = ci.queue_length(); !behind || behind % 8) return;
        }
        // One worker, in turn (a wake before its sleep ends that sleep at once).
        for (u32 tries = 0; tries < THREADS; ++tries) {
            const u32 next = pool.next_wake.fetch_add(1, std::memory_order_relaxed) % (THREADS - 1) + 1;
            if (free && core_mode && runs_core(next)) continue;
            g_cpu_workers.wake(g_cpu_workers.host, next);
            break;
        }
    } else if (compile_thread) pool.kick.notify_all(); // (one alone might be the helper's)
    else pool.kick.notify_one();
}

void core::run_parallel(u64 slice, const std::array<bool, 6> &runs) {
    constexpr unsigned WORKERS = THREADS - 1;
    const bool el1 = g_cpu_workers.start != nullptr;
    if (!ensure_workers()) {
        threads[0].stop("threaded mode: the host could not start the CPU workers");
        return;
    }
    pool.runs = runs;
    pool.slice = slice;
    pool.remaining.store(WORKERS, std::memory_order_release);
    threaded = true;
    ci.shared = true;
    pool.generation.fetch_add(1, std::memory_order_release);
    pool.kick.fetch_add(1, std::memory_order_release);
    if (el1)
        for (unsigned k = 1; k <= WORKERS; ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    else pool.kick.notify_all();
    if (runs[0]) {
        tls_cpu = &threads[0];
        if (ci_enabled) ci.run(threads[0], slice);
        else threads[0].run(slice);
        tls_cpu = nullptr;
    }
    while (pool.remaining.load(std::memory_order_acquire)) {
        if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
        else pool.remaining.wait(pool.remaining.load(std::memory_order_acquire), std::memory_order_acquire);
    }
    threaded = false;
    // No thread is inside a block now: the ones dropped during the quantum go.
    ci.shared = false;
    ci.collect();
}

// The kernel's idle loop: two priority hints (or r1,r1,r1 and or r31,r31,r31), the processor
// block's byte +8 loaded into r3, compared with 0, and back while it is 0. An interrupt's DPC
// request or another processor sets the byte. The same five words in each kernel seen, at 1888's
// 0x8005F2AC (0x8005F2A8 sets EE) and 17559's 0x8007588C; a thread is parked only where RAM holds
// them at its loop's top.
static constexpr std::array<u64, 2> IDLE_TOPS{0x8005f2ac, 0x8007588c};
static constexpr std::array<u32, 5> IDLE_WORDS{0x7c210b78, 0x7ffffb78, 0x886d0008, 0x28030000, 0x41e2fff0};
static constexpr u64 IDLE_BYTES = 4 * IDLE_WORDS.size();
// The top of the idle loop `pc` is in, or 0.
static constexpr u64 idle_top_of(u64 pc) {
    for (const u64 top : IDLE_TOPS)
        if (pc >= top && pc < top + IDLE_BYTES) return top;
    return 0;
}

// Free running (xbox360_bus.h): real time, every thread started, nothing that needs the fixed
// interleaving, and not turned off (XBOX360_THREADED=0).
bool core::free_ready() const { return real_time && free_allowed && threads_may_split(); }

void core::jitter(u32 t) {
    u64 &x = jitter_state[t];
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= jitter_permille) return;
    ++jitter_pauses[t];
    host_clock.spin_until(host_clock.counter() + (x >> 20) % jitter_max_ticks);
}

// The cycles published first, then whether it is idle: the credit's publication clears the mark
// before it publishes the cycles, so this can miss a credit for an instant (the next look has it)
// but never counts one twice.
u64 core::rt_tally(u32 t, u64 now) {
    const u64 cycles = perf_cycles[t].load(std::memory_order_acquire);
    const u64 since = std::atomic_ref<u64>(tally_idle_since[t]).load(std::memory_order_acquire);
    if (!since || now <= since) return cycles;
    return cycles + mc_per_tick.floor(now - since);
}

// A page's translation the TLB does not hold (a memory dump's): the hypervisor's own miss handler
// run for it on a scratch thread, a copy of `with`'s registers and its core's settings with an empty
// TLB, RAM read as real mode's (the address's view and key bits dropped), its stores dropped, until
// it commits a TLB entry (the page's real address and size: true) or returns to the guest without
// one (no mapping: false).
bool core::probe_page(const PPC::core &with, u64 ea, u64 &real, u32 &shift) {
    static PPC::core *probe = new PPC::core;
    PPC::core &p = *probe;
    p.own_shared.reset();
    for (u32 i = 0; i < 7; ++i) p.own_shared.hid[i] = with.shared->hid[i];
    p.own_shared.lpcr = with.shared->lpcr;
    p.own_shared.lpidr = with.shared->lpidr;
    p.own_shared.hrmor = with.shared->hrmor;
    p.own_shared.ctrl = with.shared->ctrl;
    p.shared = &p.own_shared;
    p.regs = with.regs;
    p.second_thread = with.second_thread;
    p.own_time = false;
    p.stopped = p.suspended = false;
    p.trace = 0;
    p.hit_count = 0;
    p.census = nullptr;
    p.mem = {};
    p.mem.ctx = this;
    p.mem.read = [](void *ctx, u64 a, u32 size) -> u64 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        u64 v = 0;
        for (u32 i = 0; i < size && at + i < RAM_SIZE; ++i) v = (v << 8) | m.ram[at + i];
        return v;
    };
    p.mem.write = [](void *, u64, u32, u64) {};
    p.mem.fetch = [](void *ctx, u64 a) -> u32 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        return at + 4 <= RAM_SIZE ? u32{m.ram[at]} << 24 | u32{m.ram[at + 1]} << 16 | u32{m.ram[at + 2]} << 8 | m.ram[at + 3] : 0;
    };
    p.mem.mapping_changed = [](void *, const PPC::mapping_change &) {};
    p.mem.time_base = [](void *, PPC::core &) -> u64 { return 0; };
    p.mem.dec_written = [](void *, PPC::core &) {};
    p.mem.code_invalidated = [](void *, u64) {};
    p.mem.external_check = [](void *, PPC::core &) {};
    p.mem.ctrl_written = [](void *, PPC::core &, u32) {};
    p.mem.store_conditional = [](void *, PPC::core &, u64, u32, u64, u64, bool &stored) {
        stored = true;
        return true;
    };
    p.mem.host_call = [](void *, PPC::core &, u32, u64 &) { return false; };
    PPC::core::segment seg;
    if (!p.segment_lookup(ea, false, seg)) return false;
    p.regs.dar = ea;
    p.regs.dsisr = PPC::DSISR_NOT_FOUND;
    p.tlb_miss_hint(seg.vsid, ea, seg.shift);
    p.interrupt(PPC::VEC_DSI, p.regs.pc, 0);
    for (u32 n = 0; n < 4096 && !p.stopped; ++n) {
        p.run(1);
        if (p.own_shared.tlb_valid_count) {
            for (const PPC::tlb_entry &e : p.own_shared.tlb)
                if (e.valid()) {
                    shift = e.shift;
                    real = e.rpn & 0x3fffffff000ull & ~((u64{1} << e.shift) - 1);
                    return true;
                }
            return false;
        }
        if (!(p.regs.msr & PPC::MSR_HV)) return false; // back to the guest: its own page fault
    }
    return false;
}

void core::smt_mark(u32 t, bool running, u64 now) {
    smt_running[t] = running;
    smt_core &k = smt[t / 2];
    const std::lock_guard held(k.lock);
    if (k.both_since && now > k.both_since) k.both_ticks += now - k.both_since;
    k.running[t & 1] = running;
    k.both_since = k.running[0] && k.running[1] ? now : 0;
}

u64 core::smt_both(u32 core_index, u64 now) {
    smt_core &k = smt[core_index];
    const std::lock_guard held(k.lock);
    return k.both_ticks + (k.both_since && now > k.both_since ? now - k.both_since : 0);
}

// The on-screen stats (perf_report): the game's pictures, a flip or a resolve into the buffer on
// screen; free running with the cycle tally, each thread's cycles (rt_tally: asleep credited at
// 3.2 GHz) and its capacity, 3.2 GHz of wall time less 1.6 GHz of its core's time with both its
// threads running.
bool core::get_perf(perf_report &out) {
    out = {};
    out.picture_counts = 2;
    out.pictures[0] = perf_flips.load(std::memory_order_relaxed);
    out.pictures[1] = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    out.frame_seq = shown_seq.load(std::memory_order_acquire);
    for (u32 i = 0; i < perf_report::FRAME_RING; ++i) out.frame_ms[i] = std::bit_cast<float>(shown_ms[i].load(std::memory_order_relaxed));
    if (host_clock.counter_hz) {
        const auto part = [&](const char *name, u64 ns) { out.host_part[out.host_parts++] = {name, ns}; };
        const auto ns_of = [&](u64 ticks) { return static_cast<u64>(static_cast<double>(ticks) / static_cast<double>(host_clock.counter_hz) * 1e9); };
        static constexpr const char *THREAD[THREADS] = {"t0", "t1", "t2", "t3", "t4", "t5"};
        for (u32 t = 0; t < THREADS; ++t) part(THREAD[t], ns_of(perf_run_ticks[t].load(std::memory_order_relaxed)));
        const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), waits = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
        part("commands", ns_of(ring - std::min(ring, waits)));
        const auto &port = xenos_gpu.cp.renderer;
        u64 busy = 0, jobs = 0, queue = 0;
        if (port.times) port.times(port.context, busy, jobs, queue), part("render", busy);
        // (Counted only where asked for, XBOX360_RENDER_TIMES: else 0, which would read as an idle GPU.)
        if (const u64 gpu = port.gpu_busy ? port.gpu_busy(port.context) : 0) part("GPU", gpu);
    }
    if (!PPC::jit::cycle_tally || !free_running.load(std::memory_order_acquire) || !host_clock.counter_hz) return true;
    const u64 now = host_clock.counter(), hz = host_clock.counter_hz;
    const auto cycles_in = [&](u64 ticks, u64 rate) {
        return static_cast<u64>(static_cast<unsigned __int128>(ticks) * rate / hz);
    };
    const u64 whole = cycles_in(now, 3'200'000'000ull);
    out.threads = THREADS;
    for (u32 t = 0; t < THREADS; ++t) {
        out.thread[t].cycles = rt_tally(t, now);
        out.thread[t].capacity = whole - cycles_in(smt_both(t / 2, now), 1'600'000'000ull);
    }
    return true;
}

// A watchpoint's hit, on the vCPU's thread outside the VM, before the access: its guest pc (a native
// code site's, else the interpreter's instruction on this thread) and the doubleword there.
void core::hw_watch_hit(void *opaque, unsigned vcpu, u64 pc, u64 address, bool write) {
    auto &m = *static_cast<core *>(opaque);
    auto &w = m.hw_watch;
    u64 guest = 0;
    const bool native = m.ci.guest_pc_at(pc, guest);
    const PPC::core *c = tls_cpu;
    if (!native && c) guest = c->cia;
    const std::lock_guard held(w.lock);
    if (w.off) return;
    u64 physical = ~0ull;
    if (u32 at{}; PPC::host_mmu::watched_physical(address, at, w.unplaced)) physical = at;
    // XBOX360_HW_WATCH_GUARDED=1: only writes to the page while a resolve kept on the GPU holds it (its mappings
    // revoked: none should get there but the release itself), the rest let by unprinted and outside the budget.
    static const bool guarded_only = test_env("XBOX360_HW_WATCH_GUARDED") != nullptr;
    if (guarded_only) {
        static u64 free_writes = 0;
        if (!write || physical == ~0ull || !m.kept_page(static_cast<u32>(physical))) {
            ++free_writes;
            return;
        }
        static u32 lines = 0;
        if (lines++ < 200)
            std::fprintf(stderr, "[hw watch] WHILE GUARDED: frame %llu, %.2f ms: vcpu %u thread %d, guest pc %08llx (%s), host pc %#llx, at %08llx by the view %#llx; "
                                 "%llu writes let by before\n", static_cast<unsigned long long>(m.frames), 1e3 * static_cast<double>(m.host_clock.counter()) / static_cast<double>(m.host_clock.counter_hz), vcpu, c ? static_cast<int>(c->regs.pir) : -1,
                         static_cast<unsigned long long>(guest), native ? "native code" : c ? "interpreter" : "no guest thread", static_cast<unsigned long long>(pc),
                         static_cast<unsigned long long>(physical), static_cast<unsigned long long>(address), static_cast<unsigned long long>(free_writes));
    }
    // No guest thread on this vCPU (the emulator's own work): counted apart, outside the budget.
    if (!native && !c) {
        ++w.own;
        return;
    }
    u8 before[8]{};
    if (physical != ~0ull && m.ram) std::memcpy(before, m.ram + (physical & ~7ull), 8);
    ++w.hits;
    const bool first = !w.by_pc.count(guest);
    auto &counts = w.by_pc[guest];
    ++counts[write ? 1 : 0];
    // A guest pc's first hit: its code around it, read through the hitting thread's own translation
    // (the thread stopped at the access: its state as it ran), and its registers.
    if (first && c && w.by_pc.size() <= 64) {
        std::fprintf(stderr, "[hw watch] guest pc %08llx's code (thread %u, msr %016llx):\n", static_cast<unsigned long long>(guest),
                     static_cast<unsigned>(c->regs.pir), static_cast<unsigned long long>(c->regs.msr));
        for (u64 ea = guest - 4 * 40; ea <= guest + 4 * 12; ea += 4) {
            const translation tr = m.translate(ea, access::fetch);
            if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                std::fprintf(stderr, "[hw watch]   %08llx (does not translate)\n", static_cast<unsigned long long>(ea));
                continue;
            }
            const u8 *b = m.ram + tr.physical;
            const u32 op = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
            char text[80];
            PPC::disassemble(op, ea, text, sizeof text);
            std::fprintf(stderr, "[hw watch]   %s%08llx %08x %s\n", ea == guest ? ">" : " ", static_cast<unsigned long long>(ea), op, text);
        }
    }
    // Each pc's first 8 hits; XBOX360_HW_WATCH_ALL=1: every hit, with the guest's software thread (the
    // KTHREAD its processor control region names at PCR+0x100, r13 the PCR) and its LR (as last
    // stored: native code may hold a newer one in a host register).
    static const bool every = test_env("XBOX360_HW_WATCH_ALL") != nullptr;
    u32 kthread = 0;
    if (every && c) {
        const translation tr = m.translate(static_cast<u32>(c->regs.gpr[13]) + 0x100u, access::read);
        if (tr.what == translation::kind::ram && tr.physical + 4 <= RAM_SIZE) {
            const u8 *b = m.ram + tr.physical;
            kthread = u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
        }
    }
    // With every hit: each guest thread's first hit from each caller (its LR), its back chain (from r1
    // as last stored: native code's frames above it hold).
    static std::set<std::pair<u32, u32>> chained;
    const bool chain = every && c && kthread && chained.emplace(kthread, static_cast<u32>(c->regs.lr)).second && chained.size() <= 64;
    if (counts[0] + counts[1] <= 8 || every)
        std::fprintf(stderr,
                     "[hw watch] vcpu %u thread %d %s at guest pc %08llx (%s, host pc %#llx): physical %08llx, its doubleword before "
                     "%02x%02x%02x%02x %02x%02x%02x%02x; kthread %08x lr %08llx\n",
                     vcpu, c ? static_cast<int>(c->regs.pir) : -1, write ? "write" : "read", static_cast<unsigned long long>(guest),
                     native ? "native code" : "interpreter", static_cast<unsigned long long>(pc), static_cast<unsigned long long>(physical),
                     before[0], before[1], before[2], before[3], before[4], before[5], before[6], before[7], kthread,
                     c ? static_cast<unsigned long long>(c->regs.lr) : 0ull);
    if (chain) m.print_back_chain(c->regs.gpr[1]);
    if (w.hits >= w.budget) {
        w.off = true;
        PPC::host_mmu::unwatch();
        std::fprintf(stderr, "[hw watch] %llu hits: the watchpoints cleared\n", static_cast<unsigned long long>(w.hits));
    }
}

void core::hw_watch_report() {
    const std::lock_guard held(hw_watch.lock);
    if (!hw_watch.bytes) return;
    std::vector<std::pair<u64, std::array<u64, 2>>> rows(hw_watch.by_pc.begin(), hw_watch.by_pc.end());
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second[0] + a.second[1] > b.second[0] + b.second[1]; });
    std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %llu hits by %zu guest pcs (%llu with no guest thread; %llu views found no watchpoint)%s\n",
                 static_cast<unsigned long long>(hw_watch.hits), rows.size(), static_cast<unsigned long long>(hw_watch.own),
                 static_cast<unsigned long long>(hw_watch.unplaced), hw_watch.off ? ", cleared at the budget" : "");
    for (size_t k = 0; k < rows.size() && k < 60; ++k)
        std::fprintf(stderr, "[xbox360]   pc %08llx: %llu reads, %llu writes\n", static_cast<unsigned long long>(rows[k].first),
                     static_cast<unsigned long long>(rows[k].second[0]), static_cast<unsigned long long>(rows[k].second[1]));
}

void core::microsleep_arm(u32 t) {
    if (spin_census && !core_mode) {
        std::atomic_ref<u8>(threads[t].spin_yield).store(1, std::memory_order_relaxed);
        return;
    }
    if (!microsleep_ticks || core_mode) return;
    if (const u64 now = host_clock.counter(); now - microsleep_armed_at[t] >= host_clock.counter_hz / 1000) {
        microsleep_armed_at[t] = now;
        std::atomic_ref<u8>(threads[t].spin_yield).store(1, std::memory_order_relaxed);
    }
}

void core::microsleep_after(u32 t) {
    if (spin_census && !core_mode) {
        if (std::atomic_ref<u8>(threads[t].spin_yield).load(std::memory_order_relaxed) != 2) return;
        std::atomic_ref<u8>(threads[t].spin_yield).store(0, std::memory_order_relaxed);
        if (frames >= profile_from && frames < profile_to) ++spin_hits[t][threads[t].regs.pc];
        return;
    }
    if (!microsleep_ticks || core_mode || std::atomic_ref<u8>(threads[t].spin_yield).load(std::memory_order_relaxed) != 2) return;
    std::atomic_ref<u8>(threads[t].spin_yield).store(0, std::memory_order_relaxed);
    ++microsleeps[t];
    free_where[t].store(3, std::memory_order_relaxed);
    free_wait(t, host_clock.counter() + microsleep_ticks);
}

bool core::free_turn(PPC::core &c) {
    if (g_jit_guards.count_turns) __atomic_add_fetch(&g_jit_guards.turns[c.regs.pir], 1, __ATOMIC_RELAXED);
    free_parked[c.regs.pir] = false;
    if (c.stopped || std::atomic_ref<bool>(c.suspended).load(std::memory_order_acquire)) {
        if (park_until[c.regs.pir]) park_drop(c.regs.pir);
        if (PPC::jit::cycle_tally && !tally_idle_since[c.regs.pir]) {
            const u64 now = host_clock.counter();
            std::atomic_ref<u64>(tally_idle_since[c.regs.pir]).store(now, std::memory_order_release);
            if (smt_running[c.regs.pir]) smt_mark(c.regs.pir, false, now);
        }
        return false;
    }
    bool parked;
    free_where[c.regs.pir].store(1, std::memory_order_relaxed);
    if (dec_local) c.check_live_dec();
    const u32 t = c.regs.pir;
    // Three cores: a thread parked (park) is passed by until an event or its limit, unless its
    // decrementer or an interrupt is pending for it.
    if (park_until[t]) {
        u64 now = host_clock.counter();
        // A waiting loop's park (wait_begin): its own bytes say whether the loop goes on, not the machine's events.
        const bool waiting = (wait_parked.load(std::memory_order_seq_cst) >> t) & 1;
        // A yield's park (native_call::yield_now with three host threads): its limit, the decrementer or an interrupt end
        // it, not the machine's events.
        const bool timed = (yield_parked.load(std::memory_order_seq_cst) >> t) & 1;
        const bool event = !waiting && !timed && park_events.load(std::memory_order_seq_cst) != park_seen[t];
        const bool pending = std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) ||
                             ((c.regs.msr & PPC::MSR_EE) && iic.version[t].load(std::memory_order_acquire) != iic_seen[t]);
        // A poll park (poll_call): its word changed, or its next look is due before its limit (then it waits again, and the core's
        // timer is set for that look).
        const bool polling = !waiting && ((poll_parked.load(std::memory_order_seq_cst) >> t) & 1);
        const bool touched = waiting && ((wait_touched.load(std::memory_order_seq_cst) >> t) & 1);
        const bool changed = waiting ? touched || !wait_holds(t) : polling && poll_word(t) != poll_initial[t];
        const bool moved = waiting && c.regs.pc != wait_pc[t]; // (the thread started again elsewhere while it slept)
        if ((polling || waiting) && !event && !pending && !changed && !moved && now >= park_until[t] && now < poll_limit[t]) {
            park_until[t] = std::min(poll_limit[t], now + poll_check);
            if (core_mode) core_arm(worker_of(t), false);
        }
        // A read that waits for the GPU (pass_turn): on when its batch is done, or after 50 ms by the read itself.
        if (take_wait[t] && !pending && now >= park_until[t]) {
            const auto &r = xenos_gpu.cp.renderer;
            if (r.wait_finished && !r.wait_finished(r.context, take_wait[t], 0) && now - take_since[t] < host_clock.counter_hz / 20) {
                park_until[t] = now + take_look.load(std::memory_order_relaxed);
                core_arm(worker_of(t), false);
            }
        }
        if (!event && !pending && !changed && !moved && now < park_until[t]) {
            if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
                std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
                if (smt_running[t]) smt_mark(t, false, now);
            }
            return false;
        }
        this->parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
        if (waiting) {
            wait_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            poll_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            const u64 ticks = now - park_began[t];
            ++wait_parks[t];
            wait_ticks[t] += ticks;
            if (wait_at_site[t]) wait_sites[wait_at_site[t] - 1].ticks.fetch_add(ticks, std::memory_order_relaxed);
            // Looked at again soon. After an interrupt the same loop most likely goes on, once its handler is through (looks at
            // 30, 90, 210, 450 and 930 us). After a change the thread has work, or spins for a lock it may now get: longer.
            wait_from_ask[t] = false;
            // A store-conditional to one of its words that left the bytes as they were (a lock taken again): the thread spins
            // for real a while, as the console's would, before its loop's call parks it again.
            if (touched) wait_quiet_until[t] = now + host_clock.counter_hz / 10'000;
            if (wait_at_site[t]) wait_tries[t] = 0, wait_look_at[t] = 0; // (its loop's own call asks at its next round)
            else if (changed) wait_look_soon(t, now, 4, 100);
            else wait_look_soon(t, now, 5, pending ? 30 : 20);
            const std::lock_guard held(wait_lock);
            wait_count &n = wait_counts[wait_loops[t].at];
            ++n.parks;
            n.ticks += ticks;
            n.longest = std::max(n.longest, ticks);
            ++(changed ? n.changed : pending ? n.interrupted : moved ? n.other : n.limit);
        } else if (polling) {
            poll_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            poll_watch[t].store(~0ull, std::memory_order_relaxed);
            ++poll_parks[t];
            poll_park_ticks[t] += now - park_began[t];
            poll_site &site = poll_sites[poll_site_of[t]];
            site.parks.fetch_add(1, std::memory_order_relaxed);
            site.ticks.fetch_add(now - park_began[t], std::memory_order_relaxed);
            if (changed) {
                ++poll_changed[t];
                site.by_change.fetch_add(1, std::memory_order_relaxed);
            } else if (event || pending) site.by_event.fetch_add(1, std::memory_order_relaxed);
            else {
                ++poll_timeouts[t];
                site.by_limit.fetch_add(1, std::memory_order_relaxed);
            }
            if (now - park_began[t] > site.longest.load(std::memory_order_relaxed)) site.longest.store(now - park_began[t], std::memory_order_relaxed);
        } else if (timed) {
            yield_parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
            (take_wait[t] ? take_park_ticks : yield_sleep_ticks)[t] += now - park_began[t];
            take_wait[t] = 0;
        } else {
            ++park_sleeps[t];
            park_ticks[t] += now - park_began[t];
            if (!event && !pending) ++park_timeouts[t];
        }
        park_until[t] = 0;
        park_seen[t] = park_events.load(std::memory_order_seq_cst);
    }
    // Rule 5, a thread's own interrupts its own: nothing new at the controller for it since it
    // found nothing deliverable there (or EE clear), no decrementer pending, and away from the idle
    // loop: the turn needs no machine lock. A change it misses here rings its bell and comes at the
    // next turn, as before.
    const bool idle_pc = idle_parking && idle_top_of(c.regs.pc);
    const bool quiet = !std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) && !idle_pc &&
                       (!(c.regs.msr & PPC::MSR_EE) || (iic_none[t] && iic.version[t].load(std::memory_order_acquire) == iic_seen[t]));
    if (quiet && !lock_every_turn) parked = false;
    else {
        // The controller's state is behind its own lock, the decrementer's flag is atomic, the
        // translation for the idle loop's byte takes the TLB's sequence lock as any load's does, and
        // the rest is the thread's own registers: no machine lock (XBOX360_LOCK_EVERY_TURN=1: taken).
        std::optional<machine_guard> guard;
        if (lock_every_turn) guard.emplace(*this);
        free_where[t].store(7, std::memory_order_relaxed);
        const u32 version = iic.version[t].load(std::memory_order_acquire);
        take_external(c, true);
        free_where[t].store(8, std::memory_order_relaxed);
        parked = idle_parked(c);
        iic_seen[t] = version;
        iic_none[t] = iic.deliverable(t) == IIC::VECTOR_NONE;
    }
    if (parked) {
        ++park_stats[t].parked;
        free_parked[t] = true;
        if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
            const u64 now = host_clock.counter();
            std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
            if (smt_running[t]) smt_mark(t, false, now);
        }
        return false;
    }
    // Asked for (wait_round), or its time come: whether the loop it stands in is one it can only wait in.
    if (wait_loops_on && (wait_ask[t].load(std::memory_order_relaxed) || (wait_look_at[t] && host_clock.counter() >= wait_look_at[t])) && wait_begin(c)) {
        ++park_stats[t].parked;
        return false;
    }
    ++park_stats[t].ran;
    free_seq[t].fetch_add(1, std::memory_order_acq_rel);
    free_where[t].store(2, std::memory_order_relaxed);
    // XBOX360_DEC_ARM_RUNNING=1: the timer armed for a running thread too, its expiry ending the
    // chunk (a kick: the chain's budget, or free running's guard pages); thread 0's for whichever
    // comes first, its decrementer or the timeline's next event (nothing else would end its chunk
    // for the timeline).
    if (dec_local && arm_running) {
        // A timer that has fired is armed again where its deadline still stands (it came a little
        // before the decrementer or the timeline counted it): chunks end only at timers and kicks.
        const u64 armed_at = core_mode ? core_timer_at[worker_of(t)] : timer_at[t];
        arm_dec(c, armed_at && host_clock.counter() >= armed_at);
        // Its next look at whether it only waits, where that comes first (core_arm counts it in).
        if (const u64 look = wait_look_at[t]; look && !core_mode && look != timer_at[t] && (!timer_at[t] || look < timer_at[t])) {
            host_clock.arm(look);
            timer_at[t] = look;
            dec_armed[t] = ~0ull;
        }
    }
    if (jitter_permille) jitter(t);
    const u64 run_from = host_clock.counter();
    // The time it had nothing to run, at the wall clock's rate (the cycle tally).
    // The real-time stats read the time since it went idle as asleep too (rt_tally): cleared before
    // the credit is published, so they can miss it for an instant but never count it twice.
    if (PPC::jit::cycle_tally && tally_idle_since[t]) {
        c.cycles += mc_per_tick.floor(run_from - tally_idle_since[t]);
        std::atomic_ref<u64>(tally_idle_since[t]).store(0, std::memory_order_release);
        perf_cycles[t].store(c.cycles, std::memory_order_release);
    }
    if (PPC::jit::cycle_tally && !smt_running[t]) smt_mark(t, true, run_from);
    if (hw_watch.bytes && g_host_debug.current_vcpu && g_host_debug.set_watch_vcpus && frames >= hw_watch.from_frame) [[unlikely]] {
        if (!hw_watch.active.load(std::memory_order_acquire)) {
            const std::lock_guard held(hw_watch.lock);
            if (!hw_watch.active.load(std::memory_order_relaxed)) {
                // The host memory layer arms each view of the bytes as it maps it (watch.inc).
                const bool armed = PPC::host_mmu::watch(hw_watch.physical, hw_watch.bytes, hw_watch.read, hw_watch.write);
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %s at frame %llu\n", armed ? "armed" : "the host memory layer refused it",
                             static_cast<unsigned long long>(frames));
                if (!armed) hw_watch.off = true;
                hw_watch.active.store(true, std::memory_order_release);
            }
        }
        const unsigned v = g_host_debug.current_vcpu();
        const u64 bit = v < 64 ? u64{1} << v : 0;
        if (bit && !(hw_watch.vcpus.load(std::memory_order_relaxed) & bit))
            g_host_debug.set_watch_vcpus(hw_watch.vcpus.fetch_or(bit, std::memory_order_acq_rel) | bit);
    }
    if (ci_enabled) ci.run(c, FREE_CHUNK);
    else c.run(FREE_CHUNK);
    {
        // Its sleeps inside the run (parks) are not running time: credited as cycles instead.
        const u64 ran = host_clock.counter() - run_from, asleep = std::min(std::exchange(slept_in_run[t], 0), ran);
        perf_run_ticks[t].fetch_add(ran - asleep, std::memory_order_relaxed);
    }
    perf_cycles[t].store(c.cycles, std::memory_order_relaxed);
    free_seq[t].fetch_add(1, std::memory_order_release);
    // A stop is the machine thread's to report: at once, not at its next event.
    if (c.stopped && t) free_wake(0);
    return true;
}

// XBOX360_FREE_DEBUG: once a second each thread's state; every 5 s the busy threads' commonest PCs
// (sampled at each of the timeline's steps), the first time one is hot its code disassembled
// (and XBOX360_FREE_DUMP=address's, for thread 3).
void core::free_debug(u64 end) {
    static std::array<std::unordered_map<u32, u32>, THREADS> hist;
    static u64 last_hist, last_state;
    static std::array<bool, THREADS> dumped{};
    for (u32 t = 1; t < THREADS; ++t)
        if (const u32 pc = static_cast<u32>(threads[t].regs.pc); pc < 0x8005f2a0 || pc > 0x8005f2c0) ++hist[t][pc & ~0xfu]; // the 1888 idle loop left out
    const u64 now = host_clock.counter();
    const auto dump = [&](u32 t, u32 from, u32 to) {
        for (u32 ea = from; ea < to; ea += 4) {
            const translation tr = translate(ea, access::fetch);
            if (tr.what != translation::kind::ram) break;
            const u8 *w = ram + tr.physical;
            const u32 op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
            char text[80];
            PPC::disassemble(op, ea, text, sizeof text);
            std::fprintf(stderr, "[free]   t%u %08x %08x %s\n", t, ea, op, text);
        }
    };
    if (now - last_hist > 5 * host_clock.counter_hz) {
        last_hist = now;
        for (u32 t = 1; t < THREADS; ++t) {
            std::vector<std::pair<u32, u32>> v(hist[t].begin(), hist[t].end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::fprintf(stderr, "[free] pcs t%u:", t);
            for (size_t i = 0; i < v.size() && i < 10; ++i) std::fprintf(stderr, " %08x:%u", v[i].first, v[i].second);
            std::fprintf(stderr, "\n");
            if (!dumped[t] && !v.empty() && v[0].second > 1000) {
                dumped[t] = true;
                // Translated as thread t's (read while it runs: a debug view).
                PPC::core *was = tls_cpu;
                tls_cpu = &threads[t];
                dump(t, v[0].first - 0x20, v[0].first + 0x30);
                if (const char *at = test_env("XBOX360_FREE_DUMP"); at && t == 3) {
                    const u32 from = static_cast<u32>(std::strtoull(at, nullptr, 0));
                    dump(t, from, from + 0xa0);
                }
                tls_cpu = was;
            }
            hist[t].clear();
        }
    }
    if (now - last_state > host_clock.counter_hz) {
        last_state = now;
        std::fprintf(stderr, "[free] mc %llu end %llu clock %llu |", static_cast<unsigned long long>(machine_cycles),
                     static_cast<unsigned long long>(end), static_cast<unsigned long long>(rt_machine_at(now)));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u pc %08llx i%llu s%d d%d seq %u r%u sl%u;", t, static_cast<unsigned long long>(threads[t].regs.pc),
                         static_cast<unsigned long long>(threads[t].cycles), static_cast<int>(threads[t].suspended),
                         static_cast<int>(threads[t].dec_pending), free_seq[t].load(), free_bells[t].rung.load(), free_bells[t].sleeping.load());
        std::fprintf(stderr, " inside %u kicks %llu\n", free_inside.load(), static_cast<unsigned long long>(free_kicks.load()));
    }
}

void core::free_watchdog() {
    const u64 now = host_clock.counter(), steps = free_steps.load(std::memory_order_relaxed);
    u64 at = free_watch_at.load(std::memory_order_relaxed);
    if (now - at < 2 * host_clock.counter_hz || !free_watch_at.compare_exchange_strong(at, now)) return;
    if (free_watch_steps.exchange(steps) != steps) return;
    std::fprintf(stderr, "[free] watchdog: the timeline stopped at %llu steps; lock owner %d;", (unsigned long long)steps, mutex_owner.load());
    for (u32 t = 0; t < THREADS; ++t)
        std::fprintf(stderr, " t%u where %u pc %08llx lr %08llx seq %u;", t, free_where[t].load(), (unsigned long long)threads[t].regs.pc,
                     (unsigned long long)threads[t].regs.lr, free_seq[t].load());
    std::fprintf(stderr, " lock next %u serving %u; t0 until %llu now %llu rung %u sleeping %u mc %llu\n", machine_mutex.next.load(), machine_mutex.serving.load(),
                 (unsigned long long)free_until0.load(), (unsigned long long)now, free_bells[0].rung.load(), free_bells[0].sleeping.load(),
                 (unsigned long long)machine_cycles);
}

u64 core::dec_counter(PPC::core &c) {
    if (c.dec_deadline == ~0ull) return ~0ull;
    const u64 now = host_clock.counter(), tb = c.read_tb();
    if (c.dec_deadline <= tb) return now;
    // A time base tick is 64 machine cycles at 3.2 GHz.
    const u64 ticks = c.dec_deadline - tb;
    if (ticks >> 57) return now + static_cast<u64>(static_cast<unsigned __int128>(ticks) * 64 * host_clock.counter_hz / 3'200'000'000ull);
    return now + tick_per_mc.floor(ticks * 64);
}

// The calling thread's own vCPU timer, for its decrementer (free running at EL1): its handler
// arms the event pages, so native code leaves at its next block entry and the chunk loop takes it.
void core::arm_dec(PPC::core &c, bool fired) {
    if (core_mode) {
        core_arm(worker_of(c.regs.pir), fired);
        return;
    }
    // Thread 0's one timer is for its decrementer or the timeline's next event, whichever comes
    // first: a decrementer written mid-chunk (mtdec, often its longest count, 43 s) must not put
    // the timeline's off, or thread 0's chunk, which only a timer or a kick ends, runs on that long.
    if (c.regs.pir == 0 && !device_timeline) {
        if (const u64 at = std::min(dec_counter(c), timeline_due ? timeline_due : ~u64{0}); at != ~0ull && (at != timer_at[0] || fired)) {
            host_clock.arm(at);
            timer_at[0] = at;
            dec_armed[0] = ~0ull;
        }
        return;
    }
    u64 &armed = dec_armed[c.regs.pir];
    if (c.dec_deadline == armed && !fired) return;
    armed = c.dec_deadline;
    timer_at[c.regs.pir] = 0;
    if (const u64 at = dec_counter(c); at != ~0ull) {
        host_clock.arm(at);
        timer_at[c.regs.pir] = at;
    }
}

u64 core::live_time_base(PPC::core &c) {
    const u64 timeline = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const u64 tb = std::atomic_ref<u64>(c.shared->tb).load(std::memory_order_acquire);
    // The machine cycles now: at native mftb's rate where it computes the time base itself
    // (jit::live_tb), so the two never disagree; else rt_machine_at's.
    const u64 counter = host_clock.counter();
    u64 now = rt_machine_at(counter);
    if (const u64 rate = PPC::jit::live_tb.mc_per_tick_q32; rate && PPC::jit::live_tb.anchor) {
        now = rt_anchor_machine;
        if (counter > rt_anchor_counter) now += static_cast<u64>((static_cast<unsigned __int128>(counter - rt_anchor_counter) * rate) >> 32);
    }
    u64 live = tb + (now > timeline ? (now >> 6) - (timeline >> 6) : 0);
    // The timeline's step between the two loads can make it read ahead or behind by that step:
    // never below what this thread read before.
    if (live < c.tb_seen) live = c.tb_seen;
    c.tb_seen = live;
    return live;
}

void core::free_wake(u32 t) {
    free_bell &b = free_bells[t];
    b.rung.store(1, std::memory_order_seq_cst);
    // The command processor's thread on the host (gpu_on_host): its condition variable.
    if (t == GPUT && gpu_on_host.load(std::memory_order_acquire)) {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
        return;
    }
    const bool asleep = b.sleeping.load(std::memory_order_seq_cst);
    if (t < THREADS) late_wake[t].store(host_clock.counter() << 1 | (asleep ? 1 : 0), std::memory_order_relaxed);
    if (core_mode && t < THREADS) {
        const u32 w = worker_of(t);
        if (asleep) {
            g_cpu_workers.wake(g_cpu_workers.host, w);
            return;
        }
        // Its core's host thread is the caller's: the other thread's chain (if it is in one) leaves
        // soon, for this one's turn. Another host thread's: kicked, whichever of the two it runs.
        if (tls_core == static_cast<int>(w)) {
            if (tls_cpu && tls_cpu != &threads[t]) ci.leave_soon();
        } else if (g_cpu_workers.kick && !kicks_off) {
            ++free_kicks;
            // Whichever of the two runs leaves at its next guard store by its word, with no interrupt sent; a chain of the
            // CI's at its chunk's end.
            if (ci.asks_by_word()) {
                PPC::jit::ask_leave(threads[t]);
                if (shares_core(t)) PPC::jit::ask_leave(threads[t ^ 1]);
            } else g_cpu_workers.kick(g_cpu_workers.host, w);
        }
        return;
    }
    if (!asleep) {
        // Running: stopped at its next native block entry (its kick handler arms its event pages),
        // unless the caller is that thread (it looks between its chunks). Without kicks it takes
        // the interrupt at its chunk's end.
        if (t < THREADS && g_cpu_workers.kick && !kicks_off && tls_cpu != &threads[t]) {
            ++free_kicks;
            if (ci.asks_by_word()) PPC::jit::ask_leave(threads[t]);
            else g_cpu_workers.kick(g_cpu_workers.host, t);
        }
        return;
    }
    if (g_cpu_workers.start) g_cpu_workers.wake(g_cpu_workers.host, t);
    else {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
    }
}

void core::free_wait(u32 t, u64 until) {
    free_bell &b = free_bells[t];
    // A ring since the thread's state was last looked at: look again first.
    if (b.rung.exchange(0, std::memory_order_acq_rel)) return;
    const auto done = [&] {
        return b.rung.load(std::memory_order_seq_cst) || !free_running.load(std::memory_order_acquire) || pool.quit ||
               (until && host_clock.counter() >= until) ||
               (t && t < THREADS &&
                ((!compile_thread && ci.work_waiting()) || (!helper_thread && work.waiting.load(std::memory_order_acquire))));
    };
    static const bool watch = test_env("XBOX360_FREE_DEBUG") != nullptr;
    if (watch && !until && t && t < THREADS) until = host_clock.counter() + host_clock.counter_hz;
    // Its own decrementer's expiry ends the sleep too (rule 5).
    if (dec_local && t < THREADS && !free_hold.load(std::memory_order_relaxed)) {
        if (const u64 d = dec_counter(threads[t]); d != ~0ull && (!until || d < until)) until = d;
    }
    if (!t) {
        free_until0.store(until, std::memory_order_relaxed);
        free_where[0].store(3, std::memory_order_relaxed);
    }
    // The command processor's thread on the host (gpu_on_host): a condition variable, its deadline in the VM's counter
    // (host_clock.counter() converts it there) waited for as so long from now; no WFI, no vCPU timer.
    if (t == GPUT && gpu_on_host.load(std::memory_order_acquire)) {
        std::unique_lock held(b.lock);
        b.sleeping.store(1, std::memory_order_seq_cst);
        while (!done()) {
            if (!until) {
                b.cv.wait_for(held, std::chrono::milliseconds(1));
                continue;
            }
            const u64 now = host_clock.counter();
            if (now >= until) break;
            const auto ns = static_cast<i64>(static_cast<double>(until - now) * 1e9 / static_cast<double>(host_clock.counter_hz));
            b.cv.wait_for(held, std::chrono::nanoseconds(std::max<i64>(ns, 1000)));
        }
        b.sleeping.store(0, std::memory_order_relaxed);
        b.rung.exchange(0, std::memory_order_seq_cst); // (as below)
        return;
    }
    if (g_cpu_workers.start) {
        // A vCPU's WFI: a wake (free_wake, a queued compile's) ends it, and the service timer
        // where there is a deadline. Writing the timer traps to the hypervisor: armed only where
        // the deadline is new, and left armed past an early wake (its expiry, later, while the
        // thread runs, wakes it for nothing: the thread looks at its decrementer between chunks).
        // XBOX360_TIMER_CHURN=1: armed for every wait and disarmed after it, as before.
        static const bool churn = test_env("XBOX360_TIMER_CHURN") != nullptr;
        if (until && (churn || until != timer_at[t])) {
            host_clock.arm(until);
            timer_at[t] = until;
            dec_armed[t] = ~0ull;
        }
        b.sleeping.store(1, std::memory_order_seq_cst);
        if (t < THREADS) late_slept[t].store(host_clock.counter(), std::memory_order_relaxed);
        while (!done()) {
            g_cpu_workers.sleep(g_cpu_workers.host);
            if (t < THREADS) late_wfi[t].fetch_add(1, std::memory_order_relaxed);
        }
        b.sleeping.store(0, std::memory_order_relaxed);
        if (until && churn) {
            host_clock.disarm();
            timer_at[t] = 0;
            dec_armed[t] = ~0ull;
        }
        if (watch && t && t < THREADS) free_watchdog();
    } else {
        // Process mode: a condition variable, a worker's sleep at most a millisecond (a queued
        // compile does not ring it).
        std::unique_lock held(b.lock);
        b.sleeping.store(1, std::memory_order_seq_cst);
        if (until)
            b.cv.wait_until(held, std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(until)), done);
        else b.cv.wait_for(held, std::chrono::milliseconds(1), done);
        b.sleeping.store(0, std::memory_order_relaxed);
    }
    // A full barrier: what the ringer wrote before it rang is seen by whoever looks after this.
    b.rung.exchange(0, std::memory_order_seq_cst);
}

void core::free_stop() {
    if (!free_running.exchange(false, std::memory_order_acq_rel)) return;
    if (microsleep_ticks && std::any_of(microsleeps.begin(), microsleeps.end(), [](u64 n) { return n != 0; })) {
        std::fprintf(stderr, "[xbox360] microsleeps (XBOX360_MICROSLEEP_US) by thread:");
        for (u32 t = 0; t < THREADS; ++t) std::fprintf(stderr, " %llu", static_cast<unsigned long long>(microsleeps[t]));
        std::fprintf(stderr, "\n");
    }
    // A picture still being drawn by a worker: finished (or taken here) before the threads stop.
    while (scan_busy.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    if (device_thread) free_wake(DEVICE);
    if (gpu_thread) free_wake(GPUT);
    // The audio's millisecond still queued: done here (its job, when a thread runs it, finds it done).
    audio_work();
    // A guest the VM left mid-run (g_guest_abandoned): its threads inside never come back, and may hold
    // the machine's locks, so it is not waited for, and what takes those locks below is skipped (its
    // close had waited here for ever, 2026-12-12).
    const auto abandoned = [] { return g_guest_abandoned && g_guest_abandoned(); };
    if (g_cpu_workers.start)
        while (free_inside.load(std::memory_order_acquire) && !abandoned()) g_cpu_workers.sleep(g_cpu_workers.host);
    else if (g_guest_abandoned)
        while (free_inside.load(std::memory_order_acquire) && !abandoned()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    else
        for (u32 n; (n = free_inside.load(std::memory_order_acquire));) free_inside.wait(n, std::memory_order_acquire);
    if (abandoned()) {
        std::fprintf(stderr, "[xbox360] free running stopped with the guest left mid-run (%s): %u threads not waited for, the rest of "
                             "the stop skipped\n", g_guest_abandoned(), free_inside.load(std::memory_order_relaxed));
        threaded = false;
        ci.shared = false;
        ci.free_running = false;
        return;
    }
    // The shared jobs still queued or running (a held hard disk transfer: advance_machine), done while the machine's lock is
    // one: below, `threaded` off, a guard takes none, and what follows a stop may be the drive's own end.
    while (work.unfinished.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    // A write pointer posted after the device thread's last turn: its ring run here.
    if (device_thread && xenos_gpu.cp.has_posted()) {
        char why[200];
        const gpu_guard held(*this);
        if (!xenos_gpu.cp.run_posted(why, sizeof why)) {
            const machine_guard guard(*this);
            cpu().stop("%s", why);
        }
    }
    if (g_cpu_workers.start && (timer_at[0] || core_timer_at[0])) {
        host_clock.disarm();
        timer_at[0] = 0;
        core_timer_at[0] = 0;
    }
    if (dec_local) {
        g_jit_guards.timer_events = false;
        for (auto &c : threads) {
            c.stop_live_dec();
            c.mem.dec_written = nullptr;
            c.irq_pending = c.irq_priority = nullptr;
            c.irq_counts = nullptr;
        }
        dec_local = false;
    }
    for (auto &c : threads) c.mem.time_base = nullptr;
    threaded = false;
    ci.shared = false;
    // Free running's native code keeps no budget: none of it may run on the fixed clock (as free
    // running's start dropped the fixed clock's). Dropped when the fixed clock next runs (run_cpu),
    // so the census's counts survive a stop at the end.
    free_code_left = ci.free_layouts();
    ci.free_running = false;
    ci.collect();
    free_dead = 0;
    iic.hold_ipis = true;
    if (ci.exit_census) ci.print_exit_census(); // (also at the end: the periodic block is the cycle tally's)
    std::fprintf(stderr, "[xbox360] free running stopped at %llu machine cycles (%llu kicks); the audio's milliseconds: %llu by idle threads, %llu by thread 0\n",
                 static_cast<unsigned long long>(machine_cycles), static_cast<unsigned long long>(free_kicks.load()),
                 static_cast<unsigned long long>(audio_by_pool.load()), static_cast<unsigned long long>(audio_by_thread0.load()));
    if (const u64 n = ipi_writes.load()) std::fprintf(stderr, "[xbox360] IPIs written: %llu, %.0f host ticks each\n",
                                                      static_cast<unsigned long long>(n), static_cast<double>(ipi_ticks.load()) / static_cast<double>(n));
    hw_watch_report();
    std::fprintf(stderr, "[xbox360] clock interrupts: %llu milliseconds passed, %llu of their interrupts made up after a late step, %llu still owed\n",
                 static_cast<unsigned long long>(smc.elapsed_ms), static_cast<unsigned long long>(smc.clock_made_up),
                 static_cast<unsigned long long>(smc.clock_owed));
    if (smc.replies_behind || !smc.replies.empty())
        std::fprintf(stderr, "[xbox360] SMC replies that waited behind another: %llu; not taken yet: %zu\n",
                     static_cast<unsigned long long>(smc.replies_behind), smc.replies.size());
    for (const auto &[what, l] : {std::pair{"milliseconds", late_ms}, std::pair{"vertical blanks", late_blank},
                                  std::pair{"thread, awake for a millisecond", late_rise}, std::pair{"waits for the machine's lock", late_lock}})
        if (l.count)
            std::fprintf(stderr, "[xbox360] the clock's %s: %llu, %.3f ms late on average, %llu over 1 ms, %llu over 5 ms, the worst %.2f ms (frame %llu)\n", what,
                         static_cast<unsigned long long>(l.count), l.total / 3.2e6 / l.count, static_cast<unsigned long long>(l.over_1ms),
                         static_cast<unsigned long long>(l.over_5ms), l.worst / 3.2e6, static_cast<unsigned long long>(l.worst_frame));
    std::fprintf(stderr, "[xbox360] vertical blanks raised with the last one not acknowledged yet: %llu; interrupts taken in the middle of a wait for the GPU: %llu; "
                         "display events sent while another thread held the machine's lock: %llu\n",
                 static_cast<unsigned long long>(xenos_gpu.vblanks_unseen), static_cast<unsigned long long>(gave_way.load()), static_cast<unsigned long long>(blanks_ahead));
    if (const u64 n = turns_passed.load())
        std::fprintf(stderr, "[xbox360] waits for the GPU's copies that gave the core's turn to its other thread: %llu, ms parked by thread %.0f %.0f %.0f %.0f %.0f %.0f\n",
                     static_cast<unsigned long long>(n), take_park_ticks[0] * 1e3 / host_clock.counter_hz, take_park_ticks[1] * 1e3 / host_clock.counter_hz,
                     take_park_ticks[2] * 1e3 / host_clock.counter_hz, take_park_ticks[3] * 1e3 / host_clock.counter_hz, take_park_ticks[4] * 1e3 / host_clock.counter_hz,
                     take_park_ticks[5] * 1e3 / host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] those over 1 ms, by the lock's holder: threads 0-5 %llu %llu %llu %llu %llu %llu, others %llu; waits for the GPU's copies: %.0f ms for their pages, %.0f for the GPU's lock, %.0f in the release\n",
                 (unsigned long long)late_lock_owner[0], (unsigned long long)late_lock_owner[1], (unsigned long long)late_lock_owner[2], (unsigned long long)late_lock_owner[3],
                 (unsigned long long)late_lock_owner[4], (unsigned long long)late_lock_owner[5], (unsigned long long)late_lock_owner[6], 1e3 * pause_stages[0] / host_clock.counter_hz,
                 1e3 * pause_stages[1] / host_clock.counter_hz, 1e3 * pause_stages[2] / host_clock.counter_hz);
    for (u32 t = 0; t < THREADS; ++t)
        if (const lateness &l = pauses[t]; l.count)
            std::fprintf(stderr, "[xbox360] thread %u waited for the GPU's copies %llu times, %.1f ms in all, %llu over 1 ms, %llu over 5 ms, the longest %.1f ms (frame %llu)\n", t,
                         static_cast<unsigned long long>(l.count), l.total / 3.2e6, static_cast<unsigned long long>(l.over_1ms),
                         static_cast<unsigned long long>(l.over_5ms), l.worst / 3.2e6, static_cast<unsigned long long>(l.worst_frame));
    for (const auto &[offset, by] : register_waits)
        for (u32 t = 0; t < THREADS; ++t)
            if (const register_wait &w = by[t]; w.over_1ms)
                std::fprintf(stderr, "[xbox360] thread %u waited for the GPU's lock to %s +0x%x %llu times, %.1f ms in all, %llu over 1 ms, the longest %.1f ms\n", t,
                             offset & 1 ? "write" : "read", offset & ~1u, static_cast<unsigned long long>(w.count), 1e3 * w.ticks / host_clock.counter_hz,
                             static_cast<unsigned long long>(w.over_1ms), 1e3 * w.worst / host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] flips within 0.2 ms of the vertical blank %llu, later but before their soft deadline %llu, after it %llu (the latest by %.2f ms)\n",
                 static_cast<unsigned long long>(flips_by[0].load()), static_cast<unsigned long long>(flips_by[1].load()), static_cast<unsigned long long>(flips_by[2].load()),
                 flip_latest.load() / 3.2e6);
    if (catcher.by_soft + catcher.late)
        std::fprintf(stderr, "[xbox360] flips by their field's soft deadline %llu (%llu after another for the same field), later and seen at once %llu "
                             "(%llu from the vertical blank's handler), left to the next field %llu, off the blank on a variable refresh display %llu; "
                             "the soft deadline %.0f ms after scanout starts, returned to it %llu times\n",
                     static_cast<unsigned long long>(catcher.by_soft), static_cast<unsigned long long>(catcher.superseded),
                     static_cast<unsigned long long>(catcher.late), static_cast<unsigned long long>(catcher.handler_late),
                     static_cast<unsigned long long>(catcher.next_field), static_cast<unsigned long long>(catcher.followed),
                     static_cast<double>(catcher.buffer) / flip_catcher::MILLISECOND, static_cast<unsigned long long>(catcher.resets));
    std::fprintf(stderr, "[xbox360] pictures held and shown at their flip %llu, composed at it %llu, changed without one (a fade: taken as a flip) %llu; "
                         "no flip in the field and the surface in RAM: %llu; changes left to the next field, theirs having its picture: %llu\n",
                 static_cast<unsigned long long>(shown_held.load()), static_cast<unsigned long long>(shown_composed.load()), static_cast<unsigned long long>(shown_changed.load()),
                 static_cast<unsigned long long>(shown_from_ram.load()), static_cast<unsigned long long>(left_to_flip.load()));
    std::fprintf(stderr, "[xbox360] textures copied for the renderer: %llu (%.0f MB); shapes with bytes no texel comes from: %zu, their texels' bytes hashed %llu times\n",
                 static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().textures_copied), xenos_gpu.cp.texture_counts().texture_bytes_copied / 1048576.0,
                 xenos_gpu.cp.texture_counts().texel_maps.size(), static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().ranges_hashed));
    std::fprintf(stderr, "[xbox360] known textures looked up %llu times, unchanged since the last %llu\n",
                 static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().known_asked), static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().known_stood));
    if (xenos_gpu.vblanks_merged) std::fprintf(stderr, "[xbox360] vertical blanks that fell together with a later one: %llu\n", static_cast<unsigned long long>(xenos_gpu.vblanks_merged));
    if (xenos_gpu.cp.keep_resolves)
    {
        const auto &k = xenos_gpu.cp.kept_release_causes;
        std::fprintf(stderr, "[xbox360] resolves kept on the GPU: %llu accesses reached them (CPU or device), %llu releases into RAM (%.1f MB; "
                             "%llu trapped, %llu draws, %llu memory exports, %llu budget, %llu CP writes, %llu polls); %u pages kept now; "
                             "%llu textures put together from the copies and RAM\n",
                     static_cast<unsigned long long>(kept_traps.load()), static_cast<unsigned long long>(xenos_gpu.cp.kept_releases.load()),
                     xenos_gpu.cp.kept_release_bytes.load() / 1048576.0, static_cast<unsigned long long>(k[0].load()),
                     static_cast<unsigned long long>(k[1].load()), static_cast<unsigned long long>(k[2].load()), static_cast<unsigned long long>(k[3].load()),
                     static_cast<unsigned long long>(k[4].load()), static_cast<unsigned long long>(k[5].load()), kept_count.load(),
                     static_cast<unsigned long long>(XENOS::textures_gathered.load()));
        if (xenos_gpu.cp.exports_kept) {
            std::fprintf(stderr, "[xbox360] memory exports kept on the GPU, for draws that sample them: %llu, %llu of them into a copy that held their old "
                                 "bytes; %llu put into RAM after all\n",
                         static_cast<unsigned long long>(xenos_gpu.cp.exports_kept), static_cast<unsigned long long>(xenos_gpu.cp.exports_in_place),
                         static_cast<unsigned long long>(xenos_gpu.cp.exports_released));
        }
        std::fprintf(stderr, "[xbox360] kept pages taken back alone: %llu; %llu accesses ran on from the last one's, %llu pages taken ahead for them; "
                             "the most accesses in a frame %u (frame %llu)\n",
                     static_cast<unsigned long long>(pages_taken_back.load()), static_cast<unsigned long long>(takes_run_on.load()),
                     static_cast<unsigned long long>(pages_ahead.load()), traps_most.load(), static_cast<unsigned long long>(traps_most_frame.load()));
        std::fprintf(stderr, "[xbox360] kept pages wanted alone and given up, the whole copies released: %llu of more than 256 pages, %llu a copy ending "
                             "inside a page, after 50 ms: %llu not recorded, %llu not converted, %llu in flight\n",
                     static_cast<unsigned long long>(take_refusals[0].load()), static_cast<unsigned long long>(take_refusals[1].load()),
                     static_cast<unsigned long long>(take_refusals[2].load()), static_cast<unsigned long long>(take_refusals[3].load()),
                     static_cast<unsigned long long>(take_refusals[4].load()));
    }
    {
        char cp_state[400];
        xenos_gpu.cp.describe(cp_state, sizeof cp_state);
        std::fprintf(stderr, "[xbox360] the GPU's command processor: %s\n", cp_state);
        xenos_gpu.cp.print_int_events();
        for (u32 e = 0; e < 2; ++e) {
            const AUDIO::engine &a = audio.engines[e];
            std::fprintf(stderr,
                         "[xbox360] audio engine %u: ring %08x control %08x index %u last valid %u remaining %u of %u%s, at %llu; "
                         "held %u times for an unanswered interrupt; played its last valid descriptor out %u times\n",
                         e, a.list, a.control, a.index, a.last_valid, a.remaining, a.length, a.waiting ? " waiting" : "",
                         static_cast<unsigned long long>(a.at), a.holds, a.dry);
        }
        // The XMA decoder's running contexts and their first ten words (xbox360_xma.h), and its counts:
        // a hang waiting on decoded audio shows its context here.
        if (u32 array; xma.peek(0x0, array) && ram) {
            u32 running = 0;
            for (u32 word = 0; word < xmad.running.size(); ++word) running += static_cast<u32>(__builtin_popcount(xmad.running[word]));
            std::fprintf(stderr, "[xbox360] XMA decoder: %u contexts running (array %08x); %llu frames, %llu broken, %llu subframes written\n",
                         running, array, static_cast<unsigned long long>(xmad.frames), static_cast<unsigned long long>(xmad.broken),
                         static_cast<unsigned long long>(xmad.subframes));
            if (xmad.left)
                std::fprintf(stderr, "[xbox360] XMA kicks left to decode beside the CPU: %llu contexts; the job served %llu, a lock or clear first %llu\n",
                             static_cast<unsigned long long>(xmad.left), static_cast<unsigned long long>(xmad.left_to_job),
                             static_cast<unsigned long long>(xmad.left_to_cpu));
            for (u32 index = 0; index < XBOX360::xma_decoder::CONTEXTS; ++index) {
                if (!(xmad.running[index / 32] >> (index % 32) & 1)) continue;
                const u64 at = u64(array) + u64(index) * XBOX360::xma_decoder::CONTEXT_BYTES;
                if (at + 64 > RAM_SIZE) continue;
                std::fprintf(stderr, "[xbox360]   context %3u:", index);
                for (u32 i = 0; i < 10; ++i) {
                    const u8 *p = ram + at + 4 * i;
                    std::fprintf(stderr, " %08x", (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]);
                }
                std::fprintf(stderr, "\n");
            }
        }
        // XBOX360_RAM_DUMP_AT_END=path: RAM as free running left it (a hang's code and data).
        if (const char *path = test_env("XBOX360_RAM_DUMP_AT_END"); path && ram)
            if (FILE *f = std::fopen(path, "wb")) {
                const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                std::fclose(f);
                std::fprintf(stderr, "[xbox360] RAM written to %s (%zu bytes)\n", path, written);
            }
        // XBOX360_VMEM_DUMP_AT_END=path: the guest's 32-bit virtual memory (the heap, the images and the
        // kernel's views of RAM) as a sparse file at each page's virtual address, through a thread's translation with data relocation on (the title's address space),
        // and path.map: each run of mapped pages (first and last address). To read a game's objects.
        // The pages are found here, through the thread's translation; the files are the host's to write, outside the VM
        // (a stream's seeks and writes from inside it are served by the host's adapter, and not every host serves them all).
        if (const char *path = test_env("XBOX360_VMEM_DUMP_AT_END"); path && ram) {
            PPC::core *with = nullptr;
            for (u32 t = 1; t < THREADS && !with; ++t)
                if (threads[t].regs.msr & PPC::MSR_DR) with = &threads[t];
            if (!with && (threads[0].regs.msr & PPC::MSR_DR)) with = &threads[0];
            // Pages that follow one another in both address spaces, as one piece.
            struct vmem_piece {
                u64 ea, physical, pages;
            };
            struct vmem_dump {
                const char *path;
                std::string map_path;
                const u8 *ram;
                std::vector<vmem_piece> pieces;
                bool written;
            } dump{path, std::string(path) + ".map", ram, {}, false};
            u64 pages = 0, probed = 0;
            if (with) {
                PPC::core *const saved = tls_cpu;
                tls_cpu = with;
                for (u64 ea = 0; ea < 0x100000000ull; ea += 0x1000) {
                    const translation tr = translate(ea, access::read);
                    u64 physical = tr.physical;
                    bool mapped = tr.what == translation::kind::ram && tr.physical + 0x1000 <= RAM_SIZE;
                    // A page the TLB does not hold: the hypervisor's own miss handler asked (probe_page).
                    if (!mapped && tr.what == translation::kind::fault && tr.fault == translation::cause::not_found) {
                        u64 real = 0;
                        u32 shift = 0;
                        if (probe_page(*with, ea, real, shift)) {
                            ++probed;
                            physical = (real & 0x1fffffffull) + (ea & ((u64{1} << shift) - 1) & ~0xfffull);
                            mapped = physical + 0x1000 <= RAM_SIZE;
                        }
                    }
                    if (!mapped) continue;
                    physical &= ~0xfffull;
                    ++pages;
                    if (!dump.pieces.empty()) {
                        vmem_piece &last = dump.pieces.back();
                        if (last.ea + (last.pages << 12) == ea && last.physical + (last.pages << 12) == physical) {
                            ++last.pages;
                            continue;
                        }
                    }
                    dump.pieces.push_back({ea, physical, 1});
                }
                tls_cpu = saved;
                host_call(+[](void *context) {
                    auto &d = *static_cast<vmem_dump *>(context);
                    FILE *out = std::fopen(d.path, "wb");
                    FILE *map = out ? std::fopen(d.map_path.c_str(), "w") : nullptr;
                    bool good = out && map;
                    // Each page at its address in the file; the map's runs by virtual address alone.
                    u64 from = 0, end = 0;
                    bool listing = false;
                    for (const vmem_piece &p : d.pieces) {
                        if (!good) break;
#if defined(_WIN32)
                        good = !_fseeki64(out, static_cast<long long>(p.ea), SEEK_SET);
#else
                        good = !fseeko(out, static_cast<off_t>(p.ea), SEEK_SET);
#endif
                        good = good && std::fwrite(d.ram + p.physical, 0x1000, p.pages, out) == p.pages;
                        if (listing && p.ea != end)
                            std::fprintf(map, "%08llx %08llx\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(end - 1));
                        if (!listing || p.ea != end) from = p.ea;
                        end = p.ea + (p.pages << 12);
                        listing = true;
                    }
                    if (good && listing)
                        std::fprintf(map, "%08llx %08llx\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(end - 1));
                    if (map) good = !std::fclose(map) && good;
                    if (out) good = !std::fclose(out) && good;
                    d.written = good;
                    return 0;
                }, &dump);
            }
            if (dump.written)
                std::fprintf(stderr, "[xbox360] virtual memory written to %s (%llu pages, %llu of them by the hypervisor's miss handler, "
                             "through thread %u's translation; runs in %s)\n", path, static_cast<unsigned long long>(pages),
                             static_cast<unsigned long long>(probed), static_cast<unsigned>(with->regs.pir), dump.map_path.c_str());
            else
                std::fprintf(stderr, "[xbox360] XBOX360_VMEM_DUMP_AT_END: %s\n", with ? "cannot write the file" : "no thread with data relocation on");
        }
        for (u32 n = 0; n < 2; ++n)
            if (const sata_hold &h = sata_holds[n]; h.moves.load())
                std::fprintf(stderr, "[xbox360] SATA %s transfers held their guest thread: %llu moves, %.1f ms in all, worst %.2f ms, "
                                     "%llu over 1 ms, %llu over 5 ms\n",
                             n ? sata_hdd.name : sata_dvd.name, static_cast<unsigned long long>(h.moves.load()), h.ns.load() / 1e6,
                             h.worst_ns.load() / 1e6, static_cast<unsigned long long>(h.over_1ms.load()),
                             static_cast<unsigned long long>(h.over_5ms.load()));
        for (u32 n = 0; n < 2; ++n)
            if (const sata_line &l = sata_lines[n]; l.raised)
                std::fprintf(stderr, "[xbox360] SATA %s interrupts: %llu, %.0f us after their rise (worst %.0f us), put off %llu times for the "
                                     "driver's thread, cause read away before %llu\n",
                             n ? sata_hdd.name : sata_dvd.name, static_cast<unsigned long long>(l.raised), l.cycles / 3200.0 / l.raised, l.worst / 3200.0,
                             static_cast<unsigned long long>(l.put_off), static_cast<unsigned long long>(l.taken_back));
        for (const SATA::port *p : {&sata_dvd, &sata_hdd})
            std::fprintf(stderr, "[xbox360] SATA %s: status %02x error %02x command count %02x, interrupt %d (seen %d, nIEN %d); "
                                 "bus master command %02x status %02x\n",
                         p->name, p->drive.status, p->drive.error, p->drive.sec_count, p->drive.irq, p->irq_seen, (p->drive.devctl >> 1) & 1,
                         p->dma.command, p->dma.status);
        print_disk_census();
        print_generation_causes(nullptr, 0);
        for (u32 slot = 0; slot < pci_reasserted.size(); ++slot)
            if (pci_reasserted[slot])
                std::fprintf(stderr, "[xbox360] PCI routing slot %u's line raised again while high: %llu times\n", slot,
                             static_cast<unsigned long long>(pci_reasserted[slot]));
        // The audio controller's last events (XBOX360_AUDIO_EVENTS), oldest first.
        const u64 n = audio_events.size(), from = audio_event_count > n ? audio_event_count - n : 0;
        for (u64 i = from; i < audio_event_count; ++i) {
            const audio_event &e = audio_events[i % n];
            std::fprintf(stderr, "[xbox360 audio event] %llu t%u %c +%02x %08x: control %08x %08x position %08x %08x; line %s%s; thread 4 pending %08x priority %02x\n",
                         static_cast<unsigned long long>(e.at), e.thread, e.kind, e.offset, e.value, e.control[0], e.control[1], e.position[0],
                         e.position[1], e.line & 1 ? "high" : "low", e.line & 2 ? " (raised)" : "", e.pending, e.priority);
        }
    }
    // XBOX360_END_DUMP=address:bytes[,...] (as thread 0 translates, a fetch where a read does not:
    // code pages; *address: at the word there; paddress: the physical address, RAM's, as the
    // hypervisor's real-mode code is reached): each word and its disassembly, for reading a stuck
    // driver's code and data.
    if (const char *list = test_env("XBOX360_END_DUMP")) {
        PPC::core *const was = tls_cpu;
        tls_cpu = &threads[0];
        bool physical = false;
        const auto word_at = [&](u64 ea, u32 &op) {
            if (physical) {
                if (ea + 4 > RAM_SIZE) return false;
                const u8 *w = ram + ea;
                op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
                return true;
            }
            translation tr = translate(ea, access::read);
            if (tr.what != translation::kind::ram) tr = translate(ea, access::fetch);
            if (tr.what != translation::kind::ram) return false;
            const u8 *w = ram + tr.physical;
            op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
            return true;
        };
        for (const char *p = list; *p;) {
            // tN:address: as thread N translates, each word's physical address printed too.
            u32 as = 0;
            const bool as_thread = p[0] == 't' && p[1] >= '0' && p[1] <= '5' && p[2] == ':';
            if (as_thread) {
                as = static_cast<u32>(p[1] - '0');
                p += 3;
            }
            tls_cpu = &threads[as];
            physical = *p == 'p';
            const bool indirect = !physical && *p == '*';
            char *end{};
            u64 from = std::strtoull(p + (indirect || physical), &end, 0);
            const u64 bytes = *end == ':' ? std::strtoull(end + 1, &end, 0) : 0x40;
            if (u32 v{}; indirect) from = word_at(from, v) ? v : 0;
            for (u64 ea = from & ~3ull; ea < from + bytes; ea += 4) {
                u32 op{};
                if (!word_at(ea, op)) {
                    std::fprintf(stderr, "[xbox360 end] %08llx does not translate\n", static_cast<unsigned long long>(ea));
                    break;
                }
                char text[80];
                PPC::disassemble(op, ea, text, sizeof text);
                if (as_thread) {
                    translation tr = translate(ea, access::read);
                    std::fprintf(stderr, "[xbox360 end] t%u %08llx (physical %llx) %08x %s\n", as, static_cast<unsigned long long>(ea),
                                 static_cast<unsigned long long>(tr.what == translation::kind::ram ? tr.physical : ~0ull), op, text);
                } else std::fprintf(stderr, "[xbox360 end] %08llx %08x %s\n", static_cast<unsigned long long>(ea), op, text);
            }
            if (*end != ',') break;
            p = end + 1;
        }
        tls_cpu = was;
    }
    // Each thread as the run left it, with its interrupt controller block: a run that ends stuck
    // (every thread idle) shows whether an interrupt is still pending for one, and why it is not taken.
    for (u32 t = 0; t < THREADS; ++t) {
        const PPC::core &c = threads[t];
        const IIC::thread_block &b = iic.blocks[t];
        std::fprintf(stderr,
                     "[xbox360] thread %u: pc %016llx lr %016llx msr %016llx (EE %d)%s%s; interrupts pending %08x fresh %08x, "
                     "in service %u, task priority %llx, deliverable %02x\n",
                     t, static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                     static_cast<unsigned long long>(c.regs.msr), (c.regs.msr & PPC::MSR_EE) ? 1 : 0, c.suspended ? " suspended" : "",
                     idle_top_of(c.regs.pc) ? " in the idle loop" : "", b.pending, b.fresh, b.in_service_count,
                     static_cast<unsigned long long>(IIC::priority(b)), iic.deliverable(t));
        // One that is not idle: its registers, its code about pc and lr, and its stack's back chain.
        if (!idle_top_of(c.regs.pc) && !c.suspended) {
            for (u32 r = 0; r < 32; r += 8)
                std::fprintf(stderr, "[xbox360]   r%-2u %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", r,
                             static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
            PPC::core *const was = tls_cpu;
            tls_cpu = &threads[t];
            for (const u64 at : {c.regs.pc, c.regs.lr}) {
                for (u64 ea = (at & ~3ull) - 0xc0; ea < (at & ~3ull) + 0x80; ea += 4) {
                    const translation tr = translate(ea, access::fetch);
                    if (tr.what != translation::kind::ram) break;
                    const u8 *w = ram + tr.physical;
                    const u32 op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
                    char text[80];
                    PPC::disassemble(op, ea, text, sizeof text);
                    std::fprintf(stderr, "[xbox360]   %s%08llx %08x %s\n", ea == at ? ">" : " ", static_cast<unsigned long long>(ea), op, text);
                }
                std::fprintf(stderr, "[xbox360]   --\n");
            }
            // Every GPR (a busy thread's loop reads its objects through them), then CTR, and the back chain.
            for (u32 r = 0; r < 32; r += 8)
                std::fprintf(stderr, "[xbox360]   r%-2u %08llx %08llx %08llx %08llx %08llx %08llx %08llx %08llx\n", r,
                             static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
            std::fprintf(stderr, "[xbox360]   ctr %llx; back chain:\n", static_cast<unsigned long long>(c.regs.ctr));
            print_back_chain(c.regs.gpr[1]);
            print_stack_code_words(c.regs.gpr[1]);
            tls_cpu = was;
        }
    }
    if (const u64 met = barriers_met.load(std::memory_order_relaxed), alone = barriers_alone.load(std::memory_order_relaxed); met + alone)
        std::fprintf(stderr, "[xbox360] spin barriers cleared: %llu with the core's other thread in the loop, %llu without it; %llu waited for it, "
                             "%llu in vain\n",
                     static_cast<unsigned long long>(met), static_cast<unsigned long long>(alone),
                     static_cast<unsigned long long>(barriers_waited.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(barriers_late.load(std::memory_order_relaxed)));
    if (test_env("XBOX360_THREADS_AT_END")) print_guest_threads();
    if (machine_lock::profile) {
        std::vector<machine_lock::hold> top;
        for (const auto &h : machine_lock::holds)
            if (h.pc) top.push_back(h);
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.ticks > b.ticks; });
        u64 freq;
        freq = emu_rdtsc_hz();
        std::fprintf(stderr, "[xbox360] the machine's lock held, by where it was taken (ms in all, times, us each):");
        std::fprintf(stderr, "\n");
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            Dl_info info{};
            const bool named = dladdr(reinterpret_cast<void *>(top[i].pc), &info) && info.dli_sname;
            std::fprintf(stderr, "[xbox360]   %s+%llu: %.0f ms, %llu times, %.1f us each\n", named ? info.dli_sname : "?",
                         named ? static_cast<unsigned long long>(top[i].pc - reinterpret_cast<u64>(info.dli_saddr)) : 0ull,
                         1e3 * static_cast<double>(top[i].ticks) / static_cast<double>(freq), static_cast<unsigned long long>(top[i].count),
                         1e6 * static_cast<double>(top[i].ticks) / static_cast<double>(freq) / static_cast<double>(top[i].count));
        }
    }
    if (test_env("XBOX360_IO_HIST")) {
        std::vector<std::pair<u64, u64>> top;
        for (const auto &[at, n] : io_hist()) top.push_back({n, at});
        std::sort(top.rbegin(), top.rend());
        // The time held under the machine's lock by address (bit 61), in ms.
        {
            std::vector<std::pair<u64, u64>> timed;
            for (const auto &[n, at] : top)
                if ((at >> 61) & 1) timed.push_back({n, at});
            std::sort(timed.rbegin(), timed.rend());
            u64 freq;
            freq = emu_rdtsc_hz();
            std::fprintf(stderr, "[xbox360] the machine's lock held by device accesses, by address (ms):");
            for (size_t i = 0; i < timed.size() && i < 16; ++i)
                std::fprintf(stderr, " %s%011llx %.1f", (timed[i].second & 1) ? "w" : "r",
                             static_cast<unsigned long long>(timed[i].second & ~1ull & ~(1ull << 61)), 1e3 * static_cast<double>(timed[i].first) / static_cast<double>(freq));
            std::fprintf(stderr, "\n");
        }
        // The busiest exact addresses, with how they were reached.
        {
            std::vector<std::pair<u64, u64>> exact;
            for (const auto &[physical, ways] : io_hist_eas()) {
                u64 n = 0;
                for (const auto &[text, count] : ways) n += count;
                exact.push_back({n, physical});
            }
            std::sort(exact.rbegin(), exact.rend());
            for (size_t i = 0; i < exact.size() && i < 8; ++i) {
                std::fprintf(stderr, "[xbox360]   %011llx %llu:", static_cast<unsigned long long>(exact[i].second), static_cast<unsigned long long>(exact[i].first));
                std::vector<std::pair<u64, std::string>> ways;
                for (const auto &[text, count] : io_hist_eas()[exact[i].second]) ways.push_back({count, text});
                std::sort(ways.rbegin(), ways.rend());
                for (size_t j = 0; j < ways.size() && j < 8; ++j) std::fprintf(stderr, " [%s] %llu", ways[j].second.c_str(), static_cast<unsigned long long>(ways[j].first));
                std::fprintf(stderr, "\n");
            }
        }
        // All of them, then those that took the machine's lock (marked with bit 60).
        for (const bool locked : {false, true}) {
            std::fprintf(stderr, "[xbox360] device accesses by address%s:", locked ? ", under the machine's lock" : "");
            size_t shown = 0;
            for (size_t i = 0; i < top.size() && shown < 16; ++i) {
                if (((top[i].second >> 60) & 1) != locked || ((top[i].second >> 61) & 1)) continue;
                ++shown;
                std::fprintf(stderr, " %s%011llx %llu", (top[i].second & 1) ? "w" : "r",
                             static_cast<unsigned long long>(top[i].second & ~1ull & ~(1ull << 60)), static_cast<unsigned long long>(top[i].first));
            }
            std::fprintf(stderr, "\n");
        }
    }
    // Each thread's host time running its chunks, its chunks, and the turns it was found parked;
    // free running with the cycle tally, the cycles it emulated (instructions, each device access at
    // its cost, time asleep at the wall clock's rate) a second of wall clock, against the Xenon's 3.2.
    const double hz = static_cast<double>(host_clock.counter_hz);
    const double wall = free_counter_from ? static_cast<double>(host_clock.counter() - free_counter_from) / hz : 0.0;
    for (u32 t = 0; t < THREADS; ++t) {
        const double ran = static_cast<double>(perf_run_ticks[t].load()) / hz;
        const double cycles = free_counter_from ? static_cast<double>(threads[t].cycles - free_cycles_from[t]) : 0.0;
        std::fprintf(stderr, "[xbox360]   thread %u ran %.1f s in %llu chunks, parked at %llu turns", t, ran,
                     static_cast<unsigned long long>(park_stats[t].ran), static_cast<unsigned long long>(park_stats[t].parked));
        if (PPC::jit::cycle_tally && free_counter_from && ran > 0 && wall > 0)
            std::fprintf(stderr, "; %.2fG cycles emulated (asleep at the wall clock's rate): %.2f GHz of %.1f s wall, 3.2 keeping up",
                         cycles / 1e9, cycles / wall / 1e9, wall);
        std::fprintf(stderr, "\n");
    }
    wait_report();
    if (ci_enabled) ci.print_stats();
    print_host_calls();
}

// The blocks the cached interpreter dropped are freed once every thread inside a block when they
// were counted has left it (its free_seq moved on); the machine thread is outside one here.
void core::free_collect() {
    // With a compile thread the freeing is that thread's, and this one never waits for the interpreter's lock: at a game's
    // start the freeing of its loader's blocks took the timeline's thread 7 to 40 ms, and vertical blanks went out up to
    // 33 ms late. Counted again only once the compile thread has done the last.
    const bool elsewhere = compile_thread && device_timeline;
    if (elsewhere && ci.collect_asked.load(std::memory_order_acquire)) return;
    if (free_dead) {
        // The device thread collects while thread 0 runs too: its blocks are checked then.
        for (u32 t = device_timeline ? 0 : 1; t < THREADS; ++t) {
            const u32 seq = free_seq[t].load(std::memory_order_acquire);
            if ((seq & 1) && seq == free_dead_seq[t]) return;
        }
        if (elsewhere) {
            ci.collect_asked.store(free_dead, std::memory_order_release);
            free_dead = 0;
            wake_compiler();
            return;
        }
        ci.collect_first(free_dead);
        free_dead = 0;
    }
    const size_t n = elsewhere ? ci.dropped_soon() : ci.dropped();
    if (!n) return;
    for (u32 t = 0; t < THREADS; ++t) free_dead_seq[t] = free_seq[t].load(std::memory_order_acquire);
    free_dead = n;
}

// A frame's `budget` of machine time, free running: thread 0's chunks on this thread, and after each
// the timeline brought to the host clock's time, event by event; with thread 0 parked, a sleep
// until its bell or the next event.
void core::run_free(u64 budget) {
    if (!free_running.load(std::memory_order_acquire)) {
        if (!ensure_workers()) {
            threads[0].stop("free running: the host could not start the CPU workers");
            return;
        }
        threaded = true;
        ci.shared = true;
        ci.free_running = true;
        iic.hold_ipis = false;
        {
            const char *poll = test_env("XBOX360_IDLE_POLL_US");
            idle_poll_ticks = poll ? std::max<u64>(1, host_clock.counter_hz * std::strtoull(poll, nullptr, 10) / 1'000'000) : 0;
            {
                const char *us = test_env("XBOX360_MICROSLEEP_US");
                microsleep_ticks = us ? host_clock.counter_hz * std::strtoull(us, nullptr, 10) / 1'000'000 : 0;
                microsleep_armed_at.fill(0);
                microsleeps.fill(0);
                spin_census = test_env("XBOX360_SPIN_CENSUS") != nullptr;
            }
            kicks_off = test_env("XBOX360_NO_KICKS") != nullptr;
            if (const char *j = test_env("XBOX360_JITTER")) {
                char *end{};
                jitter_permille = static_cast<u32>(std::strtoul(j, &end, 10));
                const u64 us = *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000;
                const u64 seed = *end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1;
                jitter_max_ticks = std::max<u64>(1, host_clock.counter_hz * us / 1'000'000);
                for (u32 t = 0; t < HOST_THREADS; ++t) jitter_state[t] = (seed + t) * 0x9E3779B97F4A7C15ull | 1;
                std::fprintf(stderr, "[xbox360] jitter: %u in 1000 turns paused up to %llu us (seed %llu)\n", jitter_permille,
                             static_cast<unsigned long long>(us), static_cast<unsigned long long>(seed));
            }
        }
        iic.new_round();
        for (auto &b : free_bells) b.rung.store(0, std::memory_order_relaxed);
        // The time base live: the timeline's ticks plus the host clock's time since its last step
        // (a guest's short mftb delay would otherwise wait for the timeline's next event). Native
        // code built so far reads the shared TB itself: dropped.
        PPC::jit::live_time_base = true;
        // Native mftb computes it itself where the host clock is the VM's counter (cntvct_el0), from
        // the real-time anchor (its two fields together, as its ldp reads them), the timeline and
        // the counter's rate in 32.32 fixed point, which live_time_base uses too
        // (XBOX360_JIT_MFTB_CALL=1: the call to read_tb, as before).
        if (host_clock.counter_is_cntvct && host_clock.counter_hz && &rt_anchor_machine == &rt_anchor_counter + 1 &&
            !test_env("XBOX360_JIT_MFTB_CALL"))
            PPC::jit::live_tb = {&rt_anchor_counter, &machine_cycles,
                                 static_cast<u64>((static_cast<unsigned __int128>(3'200'000'000ull) << 32) / host_clock.counter_hz)};
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
        for (auto &c : threads) {
            c.tb_seen = 0;
            c.mem.time_base = [](void *ctx, PPC::core &c) { return static_cast<core *>(ctx)->live_time_base(c); };
        }
        // Each thread's own decrementer and timer (rule 5): at EL1, where each vCPU has its timer;
        // the default (XBOX360_LOCAL_DEC=0: the timeline's, as before). A running thread's timer is
        // armed too, its expiry taking the chain's budget (XBOX360_DEC_ARM_RUNNING=0: taken between
        // chunks). Measured level with the timeline's to the 1888 dashboard (60 and 70 s against 70
        // and 70, both at real time) once the machine lock left the threads' turns and the scan-out
        // left the machine thread; slower before that (X360_PPC_JIT_DESIGN.md, rule 5).
        {
            const char *local = test_env("XBOX360_LOCAL_DEC");
            dec_local = g_cpu_workers.start != nullptr && !(local && local[0] == '0');
            const char *running = test_env("XBOX360_DEC_ARM_RUNNING");
            arm_running = !(running && running[0] == '0');
        }
        // XBOX360_NATIVE_IRQ=0 (a test switch): external interrupts let through by native code are taken by C. So too where each
        // is to be seen (their latencies, the MMU trace), or where the machine's lock is wanted at every turn.
        if (const char *native = test_env("XBOX360_NATIVE_IRQ"); dec_local && !lock_every_turn && !irq_latency && !mmu_trace && !(native && native[0] == '0'))
            for (u32 t = 0; t < THREADS; ++t) {
                static_assert(sizeof(std::atomic<u64>) == sizeof(u64) && offsetof(IIC::thread_block, fresh) == offsetof(IIC::thread_block, pending) + 4);
                threads[t].irq_pending = reinterpret_cast<const u64 *>(&iic.blocks[t].pending);
                threads[t].irq_priority = &iic.blocks[t].task_priority;
                threads[t].irq_counts = reinterpret_cast<u64 *>(&irq_taken[t][0]);
            }
        if (dec_local) {
            dec_armed.fill(~0ull);
            for (auto &c : threads) {
                c.start_live_dec();
                if (arm_running)
                    c.mem.dec_written = [](void *ctx, PPC::core &c) { static_cast<core *>(ctx)->arm_dec(c); };
            }
            // A running thread's expiry takes its chain's budget (jit_guards::kick_budget, as a
            // kick's): no page table edited (a sleeping one's wait ends by itself).
            g_jit_guards.timer_events = arm_running;
        }
        // XBOX360_HW_WATCH: the hit handler set here, inside the VM, the host's watchpoints known; the
        // watch itself armed at its start frame (free_turn).
        if (hw_watch.bytes && !hw_watch.active.load(std::memory_order_acquire) && !hw_watch.off) {
            if (!g_host_debug.set_watchpoint || !g_host_debug.watchpoints || !g_host_debug.watchpoints()) {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this host gives no hardware watchpoints (EL1 under HVF only): nothing watched\n");
                hw_watch.bytes = 0;
            } else {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at physical %08x, %s%s, %llu hits; %u watchpoints\n", hw_watch.bytes,
                             hw_watch.physical, hw_watch.read ? "reads" : "", hw_watch.write ? (hw_watch.read ? " and writes" : "writes") : "",
                             static_cast<unsigned long long>(hw_watch.budget), g_host_debug.watchpoints());
                g_host_debug.set_watch_handler(&core::hw_watch_hit, this);
                // Only vCPUs a guest thread runs on arm them (free_turn adds each): the device
                // thread's own reads of the same RAM are not the guest's.
                if (g_host_debug.set_watch_vcpus) g_host_debug.set_watch_vcpus(0);
            }
        }
        const char *cores_from = "by XBOX360_HOST_CORES"; // (for the log: who chose)
        {
            // A Xenon core's two threads on one host thread (core_loop): three host cores, the default (the owner,
            // 2026-12-16: "we should default to 3. We're on a power budget"). XBOX360_HOST_CORES=6: a host thread each, the
            // default where the host says so (cpu_workers::thread_each: a Steam Deck. Far Cry 3 there 28-30 pictures a second
            // with six and 23-28 with three, at the same 15 W; Dragon's Dogma 30 with both, at 0 to 0.8 W more with six).
            const char *cores = test_env("XBOX360_HOST_CORES");
            const unsigned long asked = cores ? std::strtoul(cores, nullptr, 10) : g_cpu_workers.thread_each ? 6 : 0;
            if (!cores) cores_from = g_cpu_workers.thread_each ? "the default on a Steam Deck" : "the default";
            core_mode = false;
            if (asked != 6) {
                if (dec_local && arm_running && device_timeline && g_cpu_workers.start) core_mode = true;
                else if (asked == 3)
                    std::fprintf(stderr, "[xbox360] XBOX360_HOST_CORES=3 needs each vCPU's own timer (EL1, XBOX360_LOCAL_DEC and "
                                         "XBOX360_DEC_ARM_RUNNING on) and the device thread's timeline: six host threads as before\n");
            }
            if (!core_mode && asked != 6) cores_from = "no timer of its own for each vCPU, or no device thread, for three";
            core_split = core_mode && asked == 4 ? 1 : 0;
            // The slice: 25 us on macOS (100 until 2026-12-25), 100 elsewhere. At 100, Skyrim's rendezvous of its threads at
            // its first load was missed now and then and the game stood still (2 of 25 runs at 100, none of 18 and of three
            // 29-disc sweeps at 25); the shorter turns cost 0.2-0.8% of one host core more there (X360_SWEEP.md, 2026-12-24
            // night). Every number is the Mac's (HVF): a turn's end costs more under WHP and KVM, so the other hosts keep
            // 100 until 25 has been measured on them.
#if defined(__APPLE__)
            constexpr u64 slice_us = 25;
#else
            constexpr u64 slice_us = 100;
#endif
            const char *slice = test_env("XBOX360_CORE_SLICE_US");
            core_slice_ticks = host_clock.counter_hz * (slice ? std::strtoull(slice, nullptr, 10) : slice_us) / 1'000'000;
            core_timer_at = core_slice_end = {};
            // Every thread taken as runnable until its first turn: a core's first turn ended only at its slice. Taken
            // as idle, that turn had no end but a kick or its timer, and where free running began inside a rendezvous
            // (the kernel's time-base barrier between POST 66 and 69, each thread spinning on its byte of a word the
            // others set theirs in), a core's first thread spun for its partner, which could not run, until its
            // decrementer, up to 43 s: no picture by 15 s (a build whose timing had moved hung 1 boot in 3 so).
            core_runnable.fill(true);
            core_spun = {};
            park_until = park_began = take_wait = {};
            wait_look_at = {};
            for (auto &ask : wait_ask) ask.store(0, std::memory_order_relaxed);
            if (const u32 were = wait_parked.exchange(0, std::memory_order_seq_cst)) poll_parked.fetch_and(~were, std::memory_order_seq_cst);
        }
        for (u32 t = 0; t < THREADS; ++t) free_cycles_from[t] = threads[t].cycles;
        free_counter_from = host_clock.counter();
        free_running.store(true, std::memory_order_release);
        pool.generation.fetch_add(1, std::memory_order_release);
        pool.kick.fetch_add(1, std::memory_order_release);
        if (g_cpu_workers.start)
            for (unsigned k = 1; k < (device_thread ? HOST_THREADS : THREADS); ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
        else pool.kick.notify_all();
        std::fprintf(stderr, "[xbox360] free running from %llu machine cycles: six threads on %s (%s)%s\n",
                     static_cast<unsigned long long>(machine_cycles),
                     core_split ? "four host threads, core 0's two each on one of its own" : core_mode ? "three host threads, a core's two on each" : "host threads of their own",
                     cores_from,
                     device_timeline ? ", the timeline and the GPU on a device thread" : device_thread ? ", the GPU on a device thread" : "");
    }
    PPC::core &c0 = threads[0];
    tls_cpu = &c0;
    frame_running.store(true, std::memory_order_release); // (the clock's limit past a frame's end is off: CLOCK_PAST)
    const u64 end = run_to ? run_to : machine_cycles + budget;
    static const bool debug = test_env("XBOX360_FREE_DEBUG") != nullptr;
    bool ok = true;
    if (device_timeline) {
        // The device thread advances the machine to the frame's end, and rings thread 0 there:
        // until then this host thread runs thread 0, asleep while it has nothing to run.
        // XBOX360_TEST_LATE_FRAMES=from,to,ms (a test switch): each frame from `from` to `to` begins that late, its thread held
        // here first (as a cold shader compile or a picture written can hold it), so the timeline is at the frame's end before
        // the frame's first turn.
        if (static const char *late = test_env("XBOX360_TEST_LATE_FRAMES"); late) {
            static const u64 from = std::strtoull(late, nullptr, 0), to = std::strchr(late, ',') ? std::strtoull(std::strchr(late, ',') + 1, nullptr, 0) : from,
                             ms = std::strrchr(late, ',') ? std::strtoull(std::strrchr(late, ',') + 1, nullptr, 0) : 0;
            if (frames >= from && frames <= to)
                for (const u64 until = host_clock.counter() + host_clock.counter_hz * ms / 1000; host_clock.counter() < until;) emu_cpu_relax();
        }
        free_end.store(end, std::memory_order_release);
        free_wake(DEVICE);
        if (core_mode) {
            core_loop(0, end);
            tls_cpu = &c0;
        }
        while (!core_mode && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < end && !stopped_thread()) {
            free_steps.fetch_add(1, std::memory_order_relaxed);
            microsleep_arm(0);
            if (free_turn(c0)) {
                microsleep_after(0);
                continue;
            }
            const u64 now = host_clock.counter();
            free_wait(0, look_again_at(0));
            ++rt_waits;
            rt_wait_ticks += host_clock.counter() - now;
        }
        ok = false;
    }
    while (ok && machine_cycles < end && !stopped_thread()) {
        free_steps.fetch_add(1, std::memory_order_relaxed);
        if (!free_turn(c0)) {
            u64 event;
            {
                const machine_guard guard(*this);
                event = std::min(next_event(), end);
            }
            const u64 now = host_clock.counter();
            u64 until = rt_counter_at(event);
            if (const u64 look = look_again_at(0)) until = std::min(until, look);
            if (until > now) {
                free_wait(0, until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
        free_where[0].store(4, std::memory_order_relaxed);
        {
            const machine_guard guard(*this);
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                ok = advance_machine(step);
            }
            if (dec_local && arm_running) timeline_due = rt_counter_at(std::min(next_event(), end));
        }
        // The GPU's steps the timeline owes, the machine's lock let go; the audio's millisecond
        // where no idle thread took it within 2 ms.
        free_where[0].store(10, std::memory_order_relaxed);
        if (device_thread) {
            // The device thread's: woken where the timeline owes the GPU a step.
            if (gpu_tick_owed.load(std::memory_order_acquire) ||
                std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= xenos_gpu.display_due)
                free_wake(DEVICE);
        } else if (ok) ok = gpu_steps();
        free_where[0].store(11, std::memory_order_relaxed);
        if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at > host_clock.counter_hz / 500) audio_work(true);
        free_where[0].store(5, std::memory_order_relaxed);
        free_collect();
        if (debug) free_debug(end);
    }
    tls_cpu = nullptr;
    if (real_time) frame_left.store(std::max(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), rt_machine_at(host_clock.counter())), std::memory_order_release);
    frame_running.store(false, std::memory_order_release);
    if (const u64 clock = rt_machine_at(host_clock.counter()); clock > machine_cycles)
        perf_late_cycles.store(clock - machine_cycles, std::memory_order_relaxed);
    else perf_late_cycles.store(0, std::memory_order_relaxed);
    if (stopped_thread()) free_stop();
    else if (pause_asked.load(std::memory_order_acquire)) begin_hold();
}

// The host memory layer takes RAM when it can: on EL1, where the adapter prepared its windows
// (el1::prepare_x360_memory), or in a process with 4 KB pages. It refuses elsewhere (16 KB pages
// in process), and RAM is an allocation of the machine's own.
bool core::take_ram_into_layer() {
    if (test_env("XBOX360_NO_HOST_LAYER")) return false;
    PPC::host_mmu::client c{};
    c.host_dispatch = true;
    c.opaque = this;
    c.fallback = [](void *, u8) -> void * { return PPC::ci::engine::miss_p(); };
    // A window fault: the cached interpreter's (a RAM page it maps, or an exit at the instruction).
    c.fault = [](void *opaque, u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc, u64 *) {
        return static_cast<core *>(opaque)->ci.window_fault(linear, write, outside, gprs, simd, pc);
    };
    // The layer copies the RAM it is given; fresh RAM is zero.
    std::unique_ptr<u8[], free_deleter> zero(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
    u8 *layer_ram{};
    if (!zero || !PPC::host_mmu::setup(c, zero.get(), static_cast<u32>(RAM_SIZE), &layer_ram)) return false;
    ram = layer_ram;
    ram_in_layer = true;
    // The RAM write log (helpers/ram_write_log.h): pages the GPU's command processor read from (its
    // textures) armed read-only where the guest writes them, so a later read knows unchanged memory
    // without hashing it again. Stores from inside the VM are caught by the layer; the renderer's
    // own (host-thread) stores are noted. XBOX360_RAM_WRITE_LOG=0: off.
    const char *log_setting = test_env("XBOX360_RAM_WRITE_LOG");
    if (!(log_setting && log_setting[0] == '0') && !jsm::g_ram_write_log.active()) {
        jsm::g_ram_write_log.attach(ram, RAM_SIZE,
            {this,
             [](void *, uint64_t *bits, size_t pages, bool *all) {
                 // Another thread's stores to an armed page are folded in as written, page by page.
                 (void)PPC::host_mmu::write_log_take_foreign();
                 *all = false;
                 return PPC::host_mmu::write_log_fetch(bits, pages);
             },
             // Its re-arm edits the VM's page tables: from the command processor's host thread, by its vCPU (in_gpu_vcpu).
             [](void *self, const uint64_t *bits, size_t pages) {
                 return static_cast<core *>(self)->in_gpu_vcpu(+[](const u64 *a) {
                     return PPC::host_mmu::write_log_reprotect(reinterpret_cast<const uint64_t *>(a[0]), static_cast<size_t>(a[1]));
                 }, reinterpret_cast<u64>(bits), pages);
             },
             true}); // armed marks: a page trusted only while armed (in effect on every vCPU) and unwritten
    }
    return true;
}

void core::print_census() const {
    std::vector<std::pair<u64, const PPC::op_entry *>> rows;
    u64 total = 0;
    for (const auto &[e, n] : census) {
        rows.push_back({n, e});
        total += n;
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::fprintf(stderr, "[xbox360 census] %llu instructions, %zu kinds\n", static_cast<unsigned long long>(total),
                 rows.size());
    u64 running = 0;
    for (const auto &[n, e] : rows) {
        running += n;
        std::fprintf(stderr, "[xbox360 census] %-10s %12llu %6.2f%% %6.2f%%\n", e->name, static_cast<unsigned long long>(n),
                     100.0 * static_cast<double>(n) / static_cast<double>(total),
                     100.0 * static_cast<double>(running) / static_cast<double>(total));
    }
}

// The interrupt controller's line to a thread: with MSR[EE] set and a vector above its priority
// pending, the External interrupt. In the reference mode this is asked at each slice's start and
// after each instruction that leaves EE set; the interrupt's handler acknowledges it at the IIC.
void core::take_external(PPC::core &c, bool slice_start) {
    if (!(c.regs.msr & PPC::MSR_EE)) return;
    if (iic.deliverable(c.regs.pir) == IIC::VECTOR_NONE) {
        // The Decrementer, below the External interrupt in priority (Book III 6.7). The 1888 kernel
        // ends each processor's system time slice with it (0x8005FC9C). Taken at slices' starts
        // only (DEC moves between rounds, so at most a slice late); after an instruction that sets
        // EE it waits for the next slice start.
        if (slice_start && std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire)) {
            report_unmodelled("xbox360 threads", "the decrementer interrupt: taken at the next slice's start after DEC passes zero (up to a slice late)");
            if (c.regs.pir < THREADS) irq_taken[c.regs.pir][32].fetch_add(1, std::memory_order_relaxed);
            c.take_decrementer_interrupt();
        }
        return;
    }
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: external interrupt (vector %02x) at %016llx, MSR %016llx, r1 %016llx\n",
                     c.regs.pir, iic.deliverable(c.regs.pir), static_cast<unsigned long long>(c.regs.pc),
                     static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.gpr[1]));
    if (c.regs.pir < THREADS)
        if (const u8 v = iic.deliverable(c.regs.pir); v != IIC::VECTOR_NONE) irq_taken[c.regs.pir][(v >> 2) & 31].fetch_add(1, std::memory_order_relaxed);
    if (irq_latency && c.regs.pir < THREADS)
        if (const u64 raised = irq_raised[c.regs.pir].exchange(0, std::memory_order_relaxed)) {
            const double us = 1e6 * static_cast<double>(host_clock.counter() - std::min(host_clock.counter(), raised >> 1)) /
                              static_cast<double>(host_clock.counter_hz);
            static constexpr double edges[7] = {5, 10, 25, 50, 100, 250, 1000};
            u32 b = 0;
            while (b < 7 && us >= edges[b]) ++b;
            irq_hist[(raised & 1) * 8 + b].fetch_add(1, std::memory_order_relaxed);
        }
    c.take_external_interrupt();
}

void core::setup_ci() {
    PPC::ci::machine m{};
    m.opaque = this;
    // The kernel's idle loop stays the CI's free running: its cells charge the budget, so a chunk
    // spinning there ends within FREE_CHUNK and the next turn parks the thread (idle_parked).
    m.charged = [](void *opaque, u64 ea) {
        return static_cast<core *>(opaque)->idle_parking && idle_top_of(ea);
    };
    // The registers native code may do itself (jit::io_spec), free running: each thread's task
    // priority at the interrupt controller (+0x08 of its block, doublewords: the kernel's IRQL, read
    // and written millions of times a second), and the audio engines' positions (+0x4, words: the
    // audio driver polls them). Found by the access's translation now; forgotten at any change.
    m.native_io = [](void *opaque, PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s) {
        auto *self = static_cast<core *>(opaque);
        // (The pages are looked up a second time for the note. Where the core's other thread wrote the TLB meanwhile, the note may
        // name a place the cell was not made for: made again. A write after the second look finds the note: mapping_changed.)
        for (u32 tries = 0; tries < 4; ++tries) {
            const u32 *const step = &c.shared->tlb_sync.sequence, was = __atomic_load_n(step, __ATOMIC_ACQUIRE);
            s = {};
            if (!self->native_register(c, ea, size, store, s)) return false;
            for (u32 r = 0; r < s.count; ++r) self->note_spec_page(c, s.ea + u64{r} * s.ea_stride);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (__atomic_load_n(step, __ATOMIC_ACQUIRE) == was) return true;
        }
        return false;
    };
    m.code_page = [](void *opaque, PPC::core &, u64 ea, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        physical = static_cast<u32>(t.physical);
        return true;
    };
    m.ram = [](void *opaque) -> const u8 * { return static_cast<core *>(opaque)->ram; };
    // The regime: what decides an effective address's code. Every translation change is a new
    // generation (they are rare: about 265 in the 4532 boot); the thread's own SLB is in it by its
    // number; and the MSR bits the blocks depend on.
    m.key = [](void *opaque, const PPC::core &c) -> u64 {
        const u64 msr = c.regs.msr;
        const u64 bits = ((msr & PPC::MSR_SF) ? 16 : 0) | ((msr & PPC::MSR_HV) ? 8 : 0) | ((msr & PPC::MSR_PR) ? 4 : 0) |
                         ((msr & PPC::MSR_IR) ? 2 : 0) | ((msr & PPC::MSR_DR) ? 1 : 0);
        return (static_cast<core *>(opaque)->mapping_changes << 16) | (static_cast<u64>(c.regs.pir) << 8) | bits;
    };
    // The calling host thread's own context, aperture and window (its vCPU record in the layer): with
    // the threads on host threads of their own, a machine-wide copy would be another's.
    m.select = [](void *opaque, u64 key) -> u8 * {
        // (follows_mappings counts on it: a trace built translated would run at the same addresses in real mode.)
        if (!(key & 16) && !(key & 2) && static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed))
            report_unmodelled("xbox360 memory", "32-bit code with instruction translation off after the boot: traces built translated are not told apart from its own");
        return PPC::host_mmu::select_context(key) ? PPC::host_mmu::aperture() : nullptr;
    };
    m.publish = [](void *opaque, u32 ea, u32 physical, void *p) {
        return PPC::host_mmu::publish_if(PPC::host_mmu::HOT_BANK, ea, physical, p, [](void *o, u32 linear, u32 at) {
            auto *self = static_cast<core *>(o);
            const u64 pc = self->cpu().regs.pc; // (what is published is the block at the PC)
            return static_cast<u32>(pc) != linear || self->translation_stands(pc, access::fetch, at);
        }, opaque) != nullptr;
    };
    m.window = [](void *) -> u8 * { return PPC::host_mmu::window(); };
    // Translated 32-bit code, the kernel up (code_mapping_changed): titles' and the kernel's. The hypervisor's is 64-bit, much of it
    // in real mode, at addresses the same as others' in their low 32 bits: its traces check.
    m.follows_mappings = [](void *opaque, const PPC::core &c, bool sf) {
        const auto *self = static_cast<const core *>(opaque);
        return !sf && (c.regs.msr & PPC::MSR_IR) && !(c.regs.msr & PPC::MSR_SF) && self->ram_in_layer && self->kernel_runs.load(std::memory_order_relaxed);
    };
    // Key folding (ppc_ci.cpp folds) is exact while real mode's HRMOR is in RAM's hashed or
    // encrypted view, where every key is the same RAM (classify), and no TLB entry of VSID 0 could
    // take an address below 256 MB elsewhere (translate; CB and CD map real mode so, and once the kernel runs none does:
    // kernel_runs), as a keyed one never is. Folding regardless hung CD at POST 61. XBOX360_NO_KEY_FOLD=1: none folds
    // (keyed PCs single-stepped, as before).
    if (!test_env("XBOX360_NO_KEY_FOLD"))
        m.fold_keys = [](void *opaque, const PPC::core &c) {
            const u64 view = (c.shared->hrmor >> 40) & 3;
            const bool in_view = view == 1 || view == 3,
                       no_vsid0 = c.shared->tlb_vsid0 == 0 ||
                                  (static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed) && real_mode_tlb() != REAL_MODE_TLB_CHECK);
            // Counted for chains entered in real mode (the profile's "real mode's chains"); asked at
            // every entry since 2026-12-12 (ppc_ci.cpp engine::run).
            if (~c.regs.msr & (PPC::MSR_IR | PPC::MSR_DR))
                fold_gate_counts[in_view && no_vsid0 ? 0 : !in_view ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
            return in_view && no_vsid0;
        };
    m.keys_settled = [](void *opaque) { return static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed); };
    m.mode_facts = [](void *opaque, u64 key, PPC::jit::mode_entry &entry) {
        const auto *self = static_cast<core *>(opaque);
        PPC::host_mmu::context_facts facts;
        if (key >> 16 != self->mapping_changes || !PPC::host_mmu::current_context_facts(key, facts)) return false;
        entry.moved = facts.moved, entry.changes = key >> 16, entry.changes_at = &self->mapping_changes;
        entry.context = facts.context, entry.record = facts.record, entry.last_use = facts.last_use;
        static_assert(sizeof entry.mirrors == sizeof facts.mirrors);
        std::memcpy(entry.mirrors, facts.mirrors, sizeof facts.mirrors);
        return true;
    };
    // Plain RAM only, and a write only where it would not be reported (a read-only real-mode entry
    // is written with a report, which the interpreter's path makes).
    m.code_page_first = [](void *opaque, u32 page) { static_cast<core *>(opaque)->scan_code_page(page); };
    m.data_page = [](void *opaque, PPC::core &, u64 ea, bool write, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, write ? access::write : access::read);
        if (t.what != translation::kind::ram || (t.physical | 0xfff) >= RAM_SIZE || (write && !t.writable)) return false;
        // A page a resolve kept on the GPU holds newer bytes of: not mapped; the interpreter takes
        // the access, which puts them into RAM first (bytes_at), outside the CI's lock.
        if (self->kept_page(static_cast<u32>(t.physical))) return false;
        physical = static_cast<u32>(t.physical);
        self->map_epoch[self->cpu().regs.pir] = t.epoch;
        return true;
    };
    // A storage interrupt native code's access raises, taken at the site (core::data_fault): the fault handler delivers it and
    // the chain goes on at the guest's handler, not by leaving native code to run the instruction again in the interpreter, whose
    // throw of it cost ~12 VM exits for the unwinder each. XBOX360_FAULT_DIRECT=0: the interpreter's, as before. Tomb Raider's
    // stall at frame ~2,775, which a fast fault opens, is its streamer's, with reads answered at once: its title gets the
    // drive's own pace (disc_drive_timing).
    if (!(test_env("XBOX360_FAULT_DIRECT") && test_env("XBOX360_FAULT_DIRECT")[0] == '0'))
        m.data_fault = [](void *opaque, PPC::core &c, u64 ea, bool write) { return static_cast<core *>(opaque)->data_fault(c, ea, write); };
    m.data_would_fault = [](void *opaque, PPC::core &, u64 ea, bool write) {
        return static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read).what == translation::kind::fault;
    };
    m.device = [](void *opaque, PPC::core &, u64 ea, bool write) {
        const translation t = static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read);
        // XBOX360_DEMOTE_TRACE=1: what the access reached, for the CI's line after it.
        static const bool trace = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
        if (trace && t.what == translation::kind::other)
            std::fprintf(stderr, "[demote] %016llx reaches physical %016llx\n", static_cast<unsigned long long>(ea), static_cast<unsigned long long>(t.physical));
        return t.what == translation::kind::other;
    };
    // Not a page marked kept since data_page looked (mark_kept marks it, then revokes its mappings): mapped after that
    // revoke, the CPU's stores went past the trap, and the resolve's release put its older bytes over them.
    m.map = [](void *opaque, u32 linear, u32 physical, bool write) {
        struct asked {
            core *self;
            u32 linear;
            bool write;
        } what{static_cast<core *>(opaque), linear, write};
        return PPC::host_mmu::map_page_if(linear, physical, write, [](void *o, u32 at) {
            const auto &[self, ea, store] = *static_cast<asked *>(o);
            return !self->kept_page(at) && (self->map_epoch[self->cpu().regs.pir] == self->xlat_epoch.load(std::memory_order_acquire) ||
                                            self->translation_stands(ea, store ? access::write : access::read, at));
        }, &what);
    };
    m.invalidate_code = [](void *, u32 page) { PPC::host_mmu::invalidate_code(page); };
    m.io_read = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 &value) {
        translation t{};
        return static_cast<core *>(opaque)->load_checked(ea, size, access::read, value, t);
    };
    m.io_write = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 value) {
        translation t{};
        return static_cast<core *>(opaque)->write_checked(ea, size, value, t);
    };
    ci.m = m;
}

PPC::core *core::stopped_thread() {
    for (auto &c : threads)
        if (c.stopped) return &c;
    return nullptr;
}

const char *core::stopped_why() {
    if (!std::atomic_ref<bool>(stop_reported).load(std::memory_order_acquire)) return nullptr;
    const PPC::core *c = stopped_thread();
    return c ? c->stop_reason : nullptr;
}

// The threads take turns, SLICE instructions each, in a fixed order, so every run is the same. The
// hardware runs them side by side, so a round of slices is SLICE cycles of machine time for all of
// them: the time base and decrementers advance once per round.
static constexpr u64 SLICE = 1024;

static u64 state_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (u64 v : c.regs.gpr) mix(v);
    for (u64 v : c.regs.fpr) mix(v);
    mix(c.regs.pc), mix(c.regs.lr), mix(c.regs.ctr), mix(c.regs.msr), mix(c.regs.cr_value());
    mix(c.regs.xer), mix(c.regs.dec), mix(c.regs.srr0), mix(c.regs.srr1), mix(c.dec_pending);
    return h;
}
// The vector registers and the floating-point status, apart (a NaN's bits may differ between the tiers).
static u64 vector_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (const auto &v : c.regs.vr)
        for (u32 w : v.w) mix(w);
    mix(c.regs.fpscr), mix(c.regs.vscr);
    return h;
}
// Memory's, a megabyte at a time: four lanes of 8 bytes, so that 512 MB takes a moment.
static u32 memory_hash(const u8 *p, size_t bytes) {
    u64 h[4] = {1, 2, 3, 4};
    for (size_t at = 0; at + 32 <= bytes; at += 32)
        for (u32 k = 0; k < 4; ++k) {
            u64 v;
            std::memcpy(&v, p + at + 8 * k, 8);
            h[k] = (h[k] ^ v) * 0x9e3779b97f4a7c15ull;
            h[k] ^= h[k] >> 32;
        }
    const u64 all = ((h[0] * 31 + h[1]) * 31 + h[2]) * 31 + h[3];
    return static_cast<u32>(all ^ (all >> 32));
}

void core::log_state(const PPC::core &c, const char *what) const {
    std::fprintf(stderr, "[xbox360 state] %s %llu t%u pc %016llx msr %016llx lr %016llx dec %08x%s %016llx i%llu\n", what,
                 static_cast<unsigned long long>(machine_cycles), c.regs.pir, static_cast<unsigned long long>(c.regs.pc),
                 static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.lr), c.regs.dec,
                 c.dec_pending ? "*" : "", static_cast<unsigned long long>(state_hash(c)),
                 static_cast<unsigned long long>(c.cycles));
    // XBOX360_SLICE_REGS=1: each logged state's registers too, to find which one two runs differ in.
    static const bool regs = test_env("XBOX360_SLICE_REGS") != nullptr;
    if (!regs) return;
    std::fprintf(stderr, "[xbox360 regs] t%u cr %08x xer %08llx ctr %016llx srr0 %016llx srr1 %016llx", c.regs.pir,
                 static_cast<u32>(c.regs.cr_value()), static_cast<unsigned long long>(c.regs.xer),
                 static_cast<unsigned long long>(c.regs.ctr), static_cast<unsigned long long>(c.regs.srr0),
                 static_cast<unsigned long long>(c.regs.srr1));
    for (u32 i = 0; i < 32; ++i) std::fprintf(stderr, " r%u %llx", i, static_cast<unsigned long long>(c.regs.gpr[i]));
    for (u32 i = 0; i < 32; ++i)
        if (c.regs.fpr[i]) std::fprintf(stderr, " f%u %llx", i, static_cast<unsigned long long>(c.regs.fpr[i]));
    std::fprintf(stderr, "\n");
}


// A thread spinning in the idle loop with nothing to wake it: interrupts on, the byte clear, no
// external interrupt deliverable to it and no decrementer pending. It is set at the loop's top with
// the loop's own state (r3 0, CR0 equal), which the loop would leave as it is, and runs no slice
// until something changes. The loop would see another thread's store at its next slice start, as
// the check does.
bool core::idle_parked(PPC::core &c) {
    const u64 top = idle_parking && !(c.regs.pc & 3) ? idle_top_of(c.regs.pc) : 0;
    if (!top) return false;
    if (!(c.regs.msr & PPC::MSR_EE) || std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) ||
        iic.deliverable(c.regs.pir) != IIC::VECTOR_NONE)
        return false;
    if (!ram) return false;
    for (u32 i = 0; i < IDLE_WORDS.size(); ++i) {
        const u8 *w = ram + (top - 0x80000000u) + 4 * i;
        if ((u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3]) != IDLE_WORDS[i]) return false;
    }
    // Translated as thread c's (free running, its host thread already names it: tls_cpu).
    PPC::core *was = running;
    if (!tls_cpu) running = &c;
    // The byte's address as the load forms it: 32 bits wide outside 64-bit mode.
    const u64 ea = c.regs.gpr[13] + 8;
    const translation t = translate(c.mode64() ? ea : ea & 0xffffffffu, access::read);
    running = was;
    if (t.what != translation::kind::ram || t.physical >= RAM_SIZE || ram[t.physical]) return false;
    c.regs.pc = top;
    c.regs.gpr[3] = 0;
    c.regs.crf[0] = static_cast<u8>(2 | (c.regs.xer >> 31)); // EQ, and SO from XER
    return true;
}

// The machine time of the next thing that can change a parked thread's lot: the next millisecond
// (the devices, the display, the SMC's clock), the next poll of a held command ring, the earliest
// decrementer to pass zero, and the debug switches' points.
u64 core::next_event() const {
    u64 next = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
    // Free running with a device thread, it polls a held ring on its own timer (device_turn).
    if (xenos_gpu.cp.held() && !(device_thread && free_running.load(std::memory_order_acquire)))
        next = std::min(next, (machine_cycles / GPU::core::WAIT_POLL + 1) * GPU::core::WAIT_POLL);
    if (const u64 due = xenos_gpu.display_due.load(std::memory_order_relaxed); due > machine_cycles) next = std::min(next, due);
    if (!dec_local)
        for (const auto &c : threads)
            if (!c.suspended) next = std::min(next, ((machine_cycles >> 6) + c.regs.dec + 1) << 6);
    for (u64 at : {stop_at, hits_from, state_period ? state_next : 0, trace_at, slice_log_from, slice_log_to})
        if (at > machine_cycles) next = std::min(next, at);
    for (const sata_delay &d : sata_delays)
        if (d.due > machine_cycles && !d.released) next = std::min(next, d.due);
    for (const sata_line &l : sata_lines)
        if (l.due > machine_cycles) next = std::min(next, l.due);
    return next;
}

namespace {
// The host's clock in a process: the steady clock in nanoseconds, and a sleep. At EL1 the resident
// board gives its own (xbox360_set_host_timer: the VM's counter, its service timer and WFI).
u64 process_counter() { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); }
void process_wait_until(u64 counter) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(counter)));
}
void no_timer(u64) {}
void no_disarm() {}
} // namespace

// The process's clock where no board gave one: flips read it in fixed timing too.
void core::default_host_clock() {
    if (host_clock.counter) return;
    host_clock.counter = &process_counter;
    host_clock.counter_hz = static_cast<u64>(std::chrono::steady_clock::period::den / std::chrono::steady_clock::period::num);
    host_clock.wait_until = &process_wait_until;
    host_clock.arm = &no_timer;
    host_clock.disarm = &no_disarm;
    host_clock_rates();
}

void core::real_time_start() {
    default_host_clock();
    // XBOX360_SLOW_MOTION=n (a test): the machine's clock at 1/n of the host's, all its devices with it, so the emulator has n
    // times as long for each picture: what a game does at the speed the console gives it, whatever this host's.
    static const u64 slow = test_env("XBOX360_SLOW_MOTION") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SLOW_MOTION"), nullptr, 10)) : 1;
    static u64 slowed = 0; // (the rate it set: a resident board gives its own clock after the first start)
    if (slow > 1 && host_clock.counter_hz != slowed) {
        host_clock.counter_hz *= slow;
        slowed = host_clock.counter_hz;
        host_clock_rates(); // (the conversions' ratios are the rate's: set with the clock, 80d2cd03e)
        std::fprintf(stderr, "[xbox360] XBOX360_SLOW_MOTION: the machine's clock at 1/%llu of the host's\n", static_cast<unsigned long long>(slow));
    }
    rt_unanchored = true;
    rt_suspended = false;
    set_wait_ticks();
}

void core::set_wait_ticks() {
    const u64 hz = host_clock.counter_hz;
    const auto us = [&](const char *name, u64 fallback) {
        const char *v = test_env(name);
        return v ? std::strtoull(v, nullptr, 10) : fallback;
    };
    // XBOX360_PARK_US: the GPU wait's park's limit (1000; 0, no parks); XBOX360_POLL_CHECK_US (100) how often a
    // poll-parked thread looks at its word, XBOX360_POLL_MOST_US (2000) its longest park; a yield's return to its loop
    // within 200 us.
    // XBOX360_YIELD_US: a zero-length delay's wait (native_call::delay_yield). On macOS 200 us by default, with three
    // host threads only (yield_by_default: six host threads there are as they were); elsewhere none unless it is set;
    // XBOX360_YIELD_US=0 turns it off anywhere. The owner's condition as for the yield's below: no game slower. On an M4
    // over the 29 discs (X360_SWEEP.md, s16): BioShock 2 1.41 -> 1.15 cores, Dishonored 1.03 -> 0.87, Mass Effect 2
    // 1.36 -> 1.15, BioShock Infinite 1.31 -> 1.20, Mass Effect and Ridge Racer 6 4% less, no game that parks more
    // than 3% up, no 5 s step lower in any.
#if defined(__APPLE__)
    constexpr u64 yield_default_us = 200;
#else
    constexpr u64 yield_default_us = 0;
#endif
    yield_by_default = !test_env("XBOX360_YIELD_US") && yield_default_us != 0;
    yield_ticks = real_time ? hz * us("XBOX360_YIELD_US", yield_default_us) / 1'000'000 : 0;
    {
        const char *l = test_env("XBOX360_YIELD_LAX");
        yield_lax = !(l && l[0] == '0');
        const char *p = test_env("XBOX360_PARK_LAX");
        park_lax = !(p && p[0] == '0');
    }
    // XBOX360_YIELD_SPIN_US: how long a row of zero-length delays spins before its first park with three host threads (50).
    delay_spin = hz * us("XBOX360_YIELD_SPIN_US", 50) / 1'000'000;
    // The yield sleep's wait (native_call::yield_now). On macOS 200 us by default, with three host threads only
    // (yield_now_by_default: the patch is written where core_mode holds); elsewhere none unless XBOX360_YIELD_NOW_US is
    // set; XBOX360_YIELD_NOW_US=0 turns it off anywhere. The owner's condition for the Mac's default, 2026-12-25: that
    // no game is slower. On an M4 over the 29 discs (X360_SWEEP.md, s14): Fable II 1.21 -> 0.88 cores at its menu and
    // 1.67 -> 1.14 in play, Metal Gear Solid V 1.64 -> 1.31, their rates the same or higher; Halo 3, Dead Space 2 and
    // two more park now and then at the same rates; the other 23 never park. Other hosts, and six host threads, keep
    // their own question.
#if defined(__APPLE__)
    constexpr u64 yield_now_default_us = 200;
#else
    constexpr u64 yield_now_default_us = 0;
#endif
    yield_now_by_default = !test_env("XBOX360_YIELD_NOW_US") && yield_now_default_us != 0;
    yield_now_ticks = real_time ? hz * us("XBOX360_YIELD_NOW_US", yield_now_default_us) / 1'000'000 : 0;
    park_most = real_time ? hz * us("XBOX360_PARK_US", 1000) / 1'000'000 : 0;
    poll_check = hz * std::max<u64>(1, us("XBOX360_POLL_CHECK_US", 100)) / 1'000'000;
    poll_most = hz * std::max<u64>(1, us("XBOX360_POLL_MOST_US", 2000)) / 1'000'000;
    poll_recent = hz / 5000;
}

u64 core::rt_machine_at(u64 counter) const {
    if (counter <= rt_anchor_counter) return rt_anchor_machine;
    return rt_anchor_machine + mc_per_tick.floor(counter - rt_anchor_counter);
}

u64 core::rt_counter_at(u64 m) const {
    if (m <= rt_anchor_machine) return rt_anchor_counter;
    return rt_anchor_counter + tick_per_mc.ceil(m - rt_anchor_machine);
}

// A reboot the SMC was asked for (82h 04): the machine powered on again, as at the start, with the
// flash as this run wrote it (the image file is not written), the hard drive and the disc as they
// are. A system update writes the flash, then asks for this.
void core::reboot() {
    std::fprintf(stderr, "[xbox360] reboot (SMC 82h 04) at %llu machine cycles: powered on again with the flash as written this run\n",
                 static_cast<unsigned long long>(machine_cycles));
    // XBOX360_FLASH_DUMP=path: the flash as this run left it, written there first (with its spare
    // bytes where the image had them), to inspect what the system wrote (tools/x360_nand.py).
    if (const char *path = test_env("XBOX360_FLASH_DUMP"); path && *path) {
        const std::vector<u8> &image = nand_physical.empty() ? nand : nand_physical;
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(image.data(), 1, image.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360] flash written to %s (%zu bytes)\n", path, image.size());
        }
    }
    rebooting = true;
    reset();
    rebooting = false;
}

// The frontend runs the machine again after a pause (or a menu): its next frame anchors the
// real-time clock again, so the time it stood still is not caught up. The play, not the pause:
// the GUI sends pause() just before it stops its emulation thread, which may still start one more
// frame (it would take the mark, and the real pause after it would count); play() comes while the
// thread is stopped, so its mark is for the gap just ended. Only a flag here (the frontend's thread).
void core::play() {
    pause_asked.store(false, std::memory_order_release);
    rt_resumed.store(true, std::memory_order_release);
}

// From the frontend's thread: the machine held now (threads 1-5; thread 0 and the device thread stop at the
// frame's end), and again at a frame's end while the pause lasts (run_free).
void core::pause() {
    pause_asked.store(true, std::memory_order_release);
    begin_hold();
}

void core::begin_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_running.load(std::memory_order_acquire) || free_hold.load(std::memory_order_relaxed)) return;
    // Three cores: thread 0's core runs only inside frames, which stop with the pause (its two threads held so); the other two
    // cores hold their threads at their next turn (core_hold).
    held_threads.store(!core_mode ? 0u : shares_core(0) ? 3u : 1u, std::memory_order_relaxed);
    hold_began = std::chrono::steady_clock::now();
    hold_frame = std::atomic_ref<u64>(frames).load(std::memory_order_relaxed);
    free_hold.store(true, std::memory_order_seq_cst);
    // A running thread kicked out of its chain (it looks at the hold between chunks), a sleeping one rung.
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    std::fprintf(stderr, "[xbox360] paused at frame %llu (%llu machine cycles): the six threads held\n",
                 static_cast<unsigned long long>(hold_frame),
                 static_cast<unsigned long long>(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_relaxed)));
}

// Each thread's time base against the machine's (the shared one, at the timeline's time): ahead by what it read past the
// machine's time (a live read between the timeline's steps: well under a millisecond). At a pause's end, before any
// thread runs: a thread far ahead had read the time on through the pause.
void core::log_time_bases(const char *when) {
    char line[256];
    int used = std::snprintf(line, sizeof line, "[xbox360] %s: the threads' time bases ahead of the machine's:", when);
    for (u32 t = 0; t < THREADS && used > 0 && used < static_cast<int>(sizeof line); ++t) {
        const u64 shared = std::atomic_ref<u64>(threads[t].shared->tb).load(std::memory_order_relaxed);
        const double ahead_ms = static_cast<double>(static_cast<i64>(threads[t].tb_seen - shared)) * 64.0 / 3.2e6;
        used += std::snprintf(line + used, sizeof line - used, " t%u %.2f ms", t, ahead_ms);
    }
    std::fprintf(stderr, "%s\n", line);
}

void core::end_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_hold.load(std::memory_order_relaxed)) return;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - hold_began).count();
    const u32 held = held_threads.load(std::memory_order_acquire);
    log_time_bases("play");
    free_hold.store(false, std::memory_order_seq_cst);
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    // The pause is not a gap between pictures.
    const u64 paused = static_cast<u64>(seconds * static_cast<double>(host_clock.counter_hz));
    if (hitch_counter) hitch_counter += paused, hitch_at += paused;
    if (hitch_switch) hitch_switch += paused;
    if (switch_at.load(std::memory_order_relaxed)) switch_at.fetch_add(paused, std::memory_order_relaxed);
    hitch_still = 0;
    std::fprintf(stderr, "[xbox360] play after %.1f s paused at frame %llu\n", seconds, static_cast<unsigned long long>(hold_frame));
    for (u32 t = 1; t < THREADS; ++t) {
        if (held >> t & 1) continue;
        PPC::core &c = threads[t];
        std::fprintf(stderr, "[xbox360] paused: thread %u was never held (where %u, pc %08llx, suspended %d, asleep %d)\n", t,
                     free_where[t].load(std::memory_order_relaxed), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                     std::atomic_ref<bool>(c.suspended).load(std::memory_order_relaxed) ? 1 : 0,
                     free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0);
    }
}

// A thread that sees the hold: noted once, its timer disarmed (its decrementer counts time base ticks, which stand
// still with the machine); armed again when the hold ends (the worker loop, on this thread's own vCPU).
void core::hold_here(u32 t) {
    if (held_threads.load(std::memory_order_relaxed) >> t & 1) return;
    held_threads.fetch_or(1u << t, std::memory_order_acq_rel);
    free_where[t].store(12, std::memory_order_relaxed);
    if (g_cpu_workers.start && timer_at[t]) {
        host_clock.disarm();
        timer_at[t] = 0;
    }
    dec_armed[t] = ~0ull;
}

void core::run_cpu(u64 budget) {
    if (smc.reboot_asked.load(std::memory_order_acquire)) reboot();
    if (real_time && rt_unanchored) {
        rt_anchor_counter = host_clock.counter();
        rt_anchor_machine = machine_cycles;
        rt_unanchored = rt_suspended = false;
        rt_resumed.store(false, std::memory_order_relaxed);
    }
    if (real_time && rt_suspended) {
        // Back from the frontend's pause (it called play): the clock starts again from where the
        // machine stood when it stopped, as the Xbox's resume does. Any other gap between frames (a
        // slow frame, a host hitch) is time the machine catches up.
        if (rt_resumed.exchange(false, std::memory_order_acq_rel)) {
            rt_anchor_machine = std::max(machine_cycles, rt_machine_at(rt_suspend_counter));
            rt_anchor_counter = host_clock.counter();
            std::fprintf(stderr, "[xbox360] play: the clock started again at %llu machine cycles (the machine at %llu: %.2f ms ahead)\n",
                         static_cast<unsigned long long>(rt_anchor_machine), static_cast<unsigned long long>(machine_cycles),
                         static_cast<double>(rt_anchor_machine - machine_cycles) / 3.2e6);
        }
        rt_suspended = false;
    }
    // Held for the frontend's pause: ended by the first frame after its play (one before it runs held), the clock started
    // again first. A thread woken before that read the time base on the old anchor, the pause's length ahead, and each
    // thread's is never let go back (tb_seen): its time stood still for as long as the pause had been (a boot animation
    // paused 16 s then took the GPU for hung, its time not moving).
    if (free_hold.load(std::memory_order_acquire) && !pause_asked.load(std::memory_order_acquire)) end_hold();
    if (real_time && !stopped_thread() && (free_running.load(std::memory_order_acquire) || free_ready())) {
        run_free(budget);
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        // XBOX360_TEST_PAUSE=frame,ms,lock ms (a test switch): after that frame a pause as a frontend makes one (pause(), its
        // thread away for `ms`, play()), with the machine's lock held from its start for `lock ms` and the timeline's thread
        // rung into it, as when an inspector reads memory while the machine is paused: no display event may go out in it, and
        // the vertical blanks must come again at once after it.
        if (static const char *test = test_env("XBOX360_TEST_PAUSE"); test) {
            static const u64 at = std::strtoull(test, nullptr, 0), ms = std::strchr(test, ',') ? std::strtoull(std::strchr(test, ',') + 1, nullptr, 0) : 0,
                             lock_ms = std::strrchr(test, ',') != std::strchr(test, ',') ? std::strtoull(std::strrchr(test, ',') + 1, nullptr, 0) : 0;
            static bool done = false;
            if (!done && frames >= at && !stopped_thread()) {
                done = true;
                pause();
                const u64 from = host_clock.counter(), hz = host_clock.counter_hz;
                {
                    const machine_guard held(*this);
                    free_wake(DEVICE);
                    while (host_clock.counter() - from < hz * lock_ms / 1000) emu_cpu_relax();
                }
                while (host_clock.counter() - from < hz * ms / 1000) emu_cpu_relax();
                play();
            }
        }
        if (PPC::core *c = stopped_thread(); c && !stop_reported) {
            running = c;
            report_stop();
        }
        return;
    }
    if (free_code_left) {
        free_code_left = false;
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
    }
    while (budget && !stopped_thread()) {
        // A round of turns: IPIs sent in the last become deliverable (IIC::thread_block::fresh).
        iic.new_round();
        if (hits_from && machine_cycles >= hits_from) {
            ci_enabled = false;
            for (auto &c : threads) c.hits_left = 10000;
            hits_from = 0;
            std::fprintf(stderr, "[xbox360] PC hits armed at %llu cycles; the plain interpreter from here\n",
                         static_cast<unsigned long long>(machine_cycles));
        }
        // The JIT's async compiles need the workers in either mode (in the reference mode they do
        // nothing else): started at the first slice.
        if (ci_enabled && ci.jit && !ci.jit_sync && !pool.started && !ensure_workers()) ci.jit_sync = true;
        const bool parallel = parallel_ready();
        u64 slice = std::min(budget, parallel ? quantum : SLICE);
        // Every thread parked in the idle loop: on to the next event at once, no thread running.
        bool all_parked = idle_parking;
        for (auto &c : threads)
            if (all_parked && !c.suspended) all_parked = idle_parked(c);
        if (all_parked) {
            slice = std::min(budget, std::max<u64>(next_event() - machine_cycles, 1));
            park_skipped += slice;
        }
        // XBOX360_STATE_PCS=from,to (cycles; a debugging aid): each slice between them, where each thread is and what it has taken.
        static const std::pair<u64, u64> told = [] {
            const char *v = test_env("XBOX360_STATE_PCS");
            char *end = nullptr;
            const u64 from = v ? std::strtoull(v, &end, 0) : ~0ull;
            return std::pair<u64, u64>{from, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull};
        }();
        PPC::tell_interrupts = PPC::ci::tell_chains = machine_cycles >= told.first && machine_cycles < told.second && test_env("XBOX360_STATE_CHAINS");
        if (machine_cycles >= told.first && machine_cycles < told.second) {
            std::fprintf(stderr, "[xbox360 pcs] %llu%s", static_cast<unsigned long long>(machine_cycles), all_parked ? " parked" : "");
            for (const auto &c : threads)
                std::fprintf(stderr, " %llx:%llx:%llx:%llx", static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr), static_cast<unsigned long long>(c.interrupts_taken),
                             static_cast<unsigned long long>(state_hash(c) & 0xffff));
            std::fprintf(stderr, "\n");
        }
        if (state_period && machine_cycles >= state_next) {
            u64 h = 0;
            for (const auto &c : threads) h = h * 31 + state_hash(c);
            std::fprintf(stderr, "[xbox360 state] hash %llu %016llx\n", static_cast<unsigned long long>(machine_cycles),
                         static_cast<unsigned long long>(h));
            // XBOX360_STATE_HASH_RAM=1: each thread's registers and vectors, and each megabyte of memory, by itself: what two
            // runs (two tiers) first differ in.
            static const bool with_memory = test_env("XBOX360_STATE_HASH_RAM") != nullptr;
            if (with_memory) {
                std::string line;
                char text[40];
                for (const auto &c : threads)
                    std::snprintf(text, sizeof text, " %016llx/%016llx", static_cast<unsigned long long>(state_hash(c)),
                                  static_cast<unsigned long long>(vector_hash(c))),
                        line += text;
                line += " ram";
                for (size_t at = 0; at < RAM_SIZE; at += 1u << 20) std::snprintf(text, sizeof text, " %08x", memory_hash(ram + at, 1u << 20)), line += text;
                std::fprintf(stderr, "[xbox360 state] parts %llu%s\n", static_cast<unsigned long long>(machine_cycles), line.c_str());
            }
            // XBOX360_STATE_HASH_DUMP=n,path: RAM as it stands at the nth hash (XBOX360_RAM_DUMP_BYTES: its first bytes only).
            if (static const char *dump = test_env("XBOX360_STATE_HASH_DUMP"); dump && ram) {
                static u64 point = 0;
                char *path = nullptr;
                const u64 wanted = std::strtoull(dump, &path, 0);
                if (++point == wanted && *path == ',') {
                    u64 bytes = RAM_SIZE;
                    if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
                    if (FILE *f = std::fopen(path + 1, "wb")) {
                        const size_t written = std::fwrite(ram, 1, bytes, f);
                        std::fclose(f);
                        std::fprintf(stderr, "[xbox360 state] RAM at hash %llu written to %s (%zu bytes)\n",
                                     static_cast<unsigned long long>(point), path + 1, written);
                    }
                }
            }
            // The bench line: host time since the first hash, and the time spent compiling. A span's
            // speed is its time less its compiles, exact with compiles synchronous (XBOX360_JIT_SYNC=1):
            // compile_ms sums every thread's, so with async compiles it overlaps the run.
            static const auto first = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[xbox360 bench] %llu wall_ms %.1f compile_ms %.1f\n",
                         static_cast<unsigned long long>(machine_cycles),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - first).count(),
                         static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed)) / 1e6);
            while (state_next <= machine_cycles) state_next += state_period;
        }
        bool any = all_parked;
        if (parallel && !all_parked) {
            // At the barrier, in thread order: interrupts taken, parked threads left out; then the
            // quantum on every other thread at once.
            std::array<bool, 6> runs{};
            for (u32 t = 0; t < THREADS; ++t) {
                PPC::core &c = threads[t];
                running = &c;
                take_external(c, true);
                runs[t] = !idle_parked(c);
                if (runs[t]) ++park_stats[t].ran;
                else ++park_stats[t].parked;
            }
            run_parallel(slice, runs);
            running = &threads[0];
            any = true;
        }
        for (auto &c : threads) {
            if (c.suspended || all_parked || parallel) continue;
            any = true;
            running = &c;
            if (machine_cycles >= slice_log_from && machine_cycles < slice_log_to) log_state(c, "slice");
            if (trace_at && machine_cycles >= trace_at && c.trace && c.trace_from == ~0ull) c.trace_from = c.cycles;
            // An interrupt pending at the thread when its slice starts is taken first.
            take_external(c, true);
            if (idle_parked(c)) {
                ++park_stats[c.regs.pir].parked;
                continue;
            }
            ++park_stats[c.regs.pir].ran;
            if (ci_enabled) ci.run(c, slice);
            else c.run(slice);
            if (c.stopped) break;
            if (c.stopped) break;
        }
        if (stopped_thread()) break;
        if (!any) {
            threads[0].stop("every thread is suspended, and nothing modelled can wake one");
            break;
        }
        if (!real_time) {
            if (!advance_machine(slice)) break;
            budget -= slice;
            continue;
        }
        // Real time: with every thread idle, the machine waits in real time for its next event
        // (the Xbox's park: a spin when it is near, the host's wait otherwise); then it is advanced
        // to the clock's time, event by event, within the frame's budget.
        u64 event = 0;
        if (all_parked) {
            event = next_event();
            const u64 until = rt_counter_at(event), now = host_clock.counter();
            if (until > now) {
                if (until - now < host_clock.spin_limit()) host_clock.spin_until(until);
                else host_clock.wait_until(until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        u64 target = std::max(machine_cycles, rt_machine_at(host_clock.counter()));
        if (all_parked) target = std::max(target, event);
        target = std::min(target, machine_cycles + budget);
        bool advanced = true;
        while (advanced && machine_cycles < target) {
            const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
            advanced = advance_machine(step);
            if (advanced) budget -= step;
        }
        if (!advanced) break;
    }
    if (real_time) {
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        const u64 clock = rt_machine_at(rt_suspend_counter);
        perf_late_cycles.store(clock > machine_cycles ? clock - machine_cycles : 0, std::memory_order_relaxed);
    }
    if (PPC::core *c = stopped_thread(); c && !stop_reported) {
        running = c;
        report_stop();
    }
}

// The devices through `step` machine cycles: each millisecond's (the SMC's clock, USB, XMA, audio,
// the guest patches, the GPU's tick), the display's events, a held command ring's poll, the stop
// switch, and the time base's ticks.
// The XMA decoder's service and the audio engines' playing, up to `now`, each under its own lock;
// the audio's interrupt where it rises (the interrupt controller's lock; a suspended thread's wake
// waits for the timeline without the machine's).
void core::audio_service(u64 now) {
    {
        const xma_guard held(*this);
        if (u32 contexts; xma.peek(0x0, contexts)) xmad.service(ram, RAM_SIZE, contexts, now);
    }
    const audio_guard held(*this);
    const u32 before[2] = {audio.engines[0].control, audio.engines[1].control};
    audio.advance(now, audio_memory());
    audio_publish();
    const bool raised = audio_interrupt();
    if (raised || before[0] != audio.engines[0].control || before[1] != audio.engines[1].control) audio_note('p', 0, 0, raised);
}

// Free running, the timeline's millisecond: the audio owed up to `now`, a job queued where none is.
void core::queue_audio(u64 now) {
    audio_owed.store(now, std::memory_order_release);
    if (audio_queued.exchange(true, std::memory_order_acq_rel)) return;
    audio_queued_at = host_clock.counter();
    submit_shared([this] { audio_work(); });
}

// The audio's millisecond, claimed: by the queued job on an idle thread, or by thread 0 where none
// took it (the other then finds it claimed).
void core::queue_xma() {
    if (!xma_queued.exchange(true, std::memory_order_acq_rel)) submit_shared([this] { xma_work(); });
}
// The decoder's lock let go between contexts: a CPU's lock of another one waits for one context's frames at most.
void core::xma_work() {
    xma_queued.store(false, std::memory_order_release);
    for (;;) {
        const xma_guard held(*this);
        u32 contexts;
        if (!xma.peek(0x0, contexts) ||
            !xmad.serve_next(ram, RAM_SIZE, contexts, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire)))
            return;
    }
}
void core::audio_work(bool by_thread0) {
    if (!audio_queued.exchange(false, std::memory_order_acq_rel)) return;
    (by_thread0 ? audio_by_thread0 : audio_by_pool).fetch_add(1, std::memory_order_relaxed);
    audio_service(audio_owed.load(std::memory_order_acquire));
}

// Free running: the GPU's steps the timeline owes (advance_machine), under the GPU's lock only, the
// machine's let go: the millisecond's tick, the display's events where due, a held ring's poll.
bool core::gpu_steps() {
    if (!gpu_tick_owed && !gpu_poll_owed && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < xenos_gpu.display_due)
        return true;
    // Another thread runs the command processor (a write pointer's ring, under the GPU's lock): the
    // steps stay owed, and this thread goes back to its own guest code rather than spin for the
    // lock (thread 0, whose host thread the timeline rides, lost half its time so in CoD2's level).
    const gpu_guard held(*this, gpu_guard::try_t{});
    if (threaded && !held.locked) {
        ++gpu_steps_deferred;
        return true;
    }
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    char why[200];
    bool ok = true;
    if (gpu_tick_owed) {
        gpu_tick_owed = false;
        ok = xenos_gpu.tick(now, why, sizeof why);
    }
    if (ok && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
    if (ok && gpu_poll_owed) {
        gpu_poll_owed = false;
        if (xenos_gpu.cp.held()) ok = xenos_gpu.poll(now, why, sizeof why);
    }
    if (!ok) {
        const machine_guard guard(*this);
        cpu().stop("%s", why);
    }
    return ok;
}

// The device thread (DEVICE): asleep until free running, then the GPU's work as it comes
// (device_turn) and asleep between (a vCPU's WFI; while a ring is held, until its next poll), until
// free running stops. It runs no guest code: the guest threads' kicks and compiles are not its.
int core::device_loop() {
    // The host's vCPU for it, with the machine not asking for it (XBOX360_DEVICE_THREAD=0): done.
    if (!device_thread) return 0;
    const bool el1 = g_cpu_workers.start != nullptr;
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            // A vCPU record of its own in the host memory layer (the RAM write log's sessions).
            // (The command processor's, where it runs here.)
            if (ram_in_layer) PPC::host_mmu::bind_thread(gpu_thread ? DEVICE + 1 : DEVICE);
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            // The machine stops (failed): free running ends.
            u64 until = 0;
            if (jitter_permille) jitter(DEVICE);
            if (!failed && device_timeline && !device_timeline_step(until)) failed = true;
            if (gpu_thread) {
                // The GPU's part is its own thread's: rung where the timeline owes it a step.
                if (gpu_tick_owed.load(std::memory_order_acquire)) free_wake(GPUT);
                free_where[DEVICE].store(3, std::memory_order_relaxed);
                free_wait(DEVICE, failed ? 0 : until);
                continue;
            }
            if (!failed && !device_turn(DEVICE)) failed = true;
            free_where[DEVICE].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.held()) until = until ? std::min(until, device_poll_at) : device_poll_at;
            // A turn the GPU's lock put off (device_turn): tried again in 0.1 ms (or a poll's time, if longer).
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(DEVICE, failed ? 0 : until);
        }
        if (el1 && timer_at[DEVICE]) {
            host_clock.disarm();
            timer_at[DEVICE] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}

// The GPU's thread (GPUT): the command processor's work as it comes (device_turn): the ring's posted write pointer, the
// millisecond's retry of what it holds back, a held ring's polls. It may wait for the renderer; nothing waits for it.
int core::gpu_loop() {
    // On the host (gpu_on_host): no vCPU to sleep or arm a timer on; its waits are the bell's condition variable. The
    // machine's own threads are still the VM's (`vm`): the last out of free running wakes the machine's vCPU, not a
    // waiter on the atomic (on the host the machine thread had waited for ever in free_stop: its stall at a load).
    const bool vm = g_cpu_workers.start != nullptr;
    const bool el1 = vm && !gpu_on_host.load(std::memory_order_acquire);
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else if (gpu_on_host.load(std::memory_order_acquire)) {
                std::unique_lock held(free_bells[GPUT].lock);
                free_bells[GPUT].cv.wait_for(held, std::chrono::milliseconds(1));
            } else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            if (ram_in_layer) PPC::host_mmu::bind_thread(DEVICE); // the command processor's record (the RAM write log's sessions)
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            u64 until = 0;
            if (jitter_permille) jitter(GPUT);
            if (!failed && !device_turn(GPUT)) failed = true;
            free_where[GPUT].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.held()) until = device_poll_at;
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(GPUT, failed ? 0 : until);
        }
        if (el1 && timer_at[GPUT]) {
            host_clock.disarm();
            timer_at[GPUT] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (vm) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}

bool core::pictures_at_flip() const {
    static const bool off = (test_env("XBOX360_FLIP_PICTURES") && test_env("XBOX360_FLIP_PICTURES")[0] == '0') ||
                            test_env("XBOX360_CPU_SCAN_OUT") || test_env("XBOX360_NO_SCAN_OUT");
    const auto &r = xenos_gpu.cp.renderer;
    return !off && real_time && r.present && r.show && free_running.load(std::memory_order_acquire);
}

// The scan-out of a surface as the renderer composes it. False where there is none, or of a depth not drawn.
bool core::picture_request(const GPU::core::surface &s, XENOS::present_request &r) const {
    if (!s.width || !s.height || !s.pitch || (s.control & 3) != 2) return false;
    u32 w = s.out_width, h = s.out_height;
    if (w < 320 || h < 240) w = s.width, h = s.height;
    w = std::min(w, MAX_PICTURE_WIDTH), h = std::min(h, MAX_PICTURE_HEIGHT);
    r.frame = frames;
    r.address = s.address & (RAM_SIZE - 1);
    r.pitch = s.pitch;
    r.x = s.x, r.y = s.y, r.width = s.width, r.height = s.height;
    r.view_x = s.view_x, r.view_y = s.view_y;
    r.in_ram = !kept_any(r.address, static_cast<u32>(std::min<u64>(u64{(s.pitch + 31) & ~31u} * ((s.y + s.height + 31) & ~31u) * 4, RAM_SIZE)));
    r.h_ratio = r.v_ratio = 0;
    if (s.scaled && s.h_ratio && s.v_ratio) r.h_ratio = static_cast<float>(s.h_ratio / 16777216.0), r.v_ratio = static_cast<float>(s.v_ratio / 16777216.0);
    r.out_width = w, r.out_height = h;
    // The picture: the active area less the borders (none where they leave no picture); black round it.
    r.pic_x = r.pic_y = 0, r.pic_w = w, r.pic_h = h;
    if (s.border_left + s.border_right < w && s.border_top + s.border_bottom < h) {
        r.pic_x = s.border_left, r.pic_y = s.border_top;
        r.pic_w = w - s.border_left - s.border_right, r.pic_h = h - s.border_top - s.border_bottom;
    }
    r.format = ((s.control >> 8) & 7) == 1 ? 1u : 0u;
    xenos_gpu.lut_copy(r.lut);
    return true;
}

// Whether its picture is still what the surface holds: every page the renderer's copy's, none written since.
bool core::swap_current(const swap_surface &s) const {
    if (!s.ticket || !s.bytes || u64{s.address} + s.bytes > RAM_SIZE) return false;
    for (u32 page = s.address >> 12; page <= (s.address + s.bytes - 1) >> 12; ++page)
        if (!((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) || kept_serials[page].load(std::memory_order_relaxed) > s.serial)
            return false;
    return true;
}

u64 core::steady_at(u64 machine) const {
    const u64 now = rt_machine_at(host_clock.counter());
    const i64 at = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return static_cast<u64>(std::max<i64>(at + static_cast<i64>(machine - now) * 5 / 16, 1));
}

void core::flipped(XENOS::present_request &r, bool by_guest) {
    const u64 now = rt_machine_at(host_clock.counter());
    const u64 at = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    flip_at.store(at, std::memory_order_relaxed);
    r.flips = flips.fetch_add(1, std::memory_order_acq_rel) + 1;
    xenos_gpu.cp.flips.store(r.flips, std::memory_order_release);
    r.flip_at = at;
    flip_catcher::field f{now, now, now};
    const bool shown = xenos_gpu.field_at(now, f);
    const u64 soft = f.start;
    u64 due = std::max(soft, now);
    static const bool by_field = !(test_env("XBOX360_FLIP_CATCHER") && test_env("XBOX360_FLIP_CATCHER")[0] == '0');
    if (by_field && shown && pictures_at_flip()) {
        // The vertical blank's handler: a guest thread's flip inside an interrupt, or before that blank is acknowledged.
        const bool handler = by_guest && tls_cpu && (xenos_gpu.vblank_pending() || iic.blocks[tls_cpu->regs.pir].in_service_count);
        const std::lock_guard held(catcher_lock);
        const u64 buffer = catcher.buffer;
        due = catcher.flip(now, f, handler, display_follows.load(std::memory_order_relaxed));
        if (catcher.buffer > buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips come %.2f ms after scanout starts: its pictures are now due %.0f ms after it\n",
                         static_cast<double>(now - f.start) / flip_catcher::MILLISECOND, static_cast<double>(catcher.buffer) / flip_catcher::MILLISECOND);
        else if (catcher.buffer < buffer)
            std::fprintf(stderr, "[xbox360 video] the game's flips no longer come from its vertical blank's handler: pictures due as scanout starts again\n");
    }
    r.due = at + (due - now) * 5 / 16;
    if (soft < now) {
        flips_by[2].fetch_add(1, std::memory_order_relaxed);
        for (u64 was = flip_latest.load(std::memory_order_relaxed); now - soft > was && !flip_latest.compare_exchange_weak(was, now - soft, std::memory_order_relaxed);) {}
    } else flips_by[now - std::min<u64>(now, xenos_gpu.vblank_at) > 640'000].fetch_add(1, std::memory_order_relaxed);
}

// On the command processor's thread, a kept resolve recorded: true where it finishes the picture of one of the game's
// display buffers (its first and last rows both written since the last one composed: a picture made in tiles takes several).
bool core::swap_resolved(u32 begin, u32 end, u64 serial) {
    if (!pictures_at_flip()) {
        if (XENOS::present_request r{}; (begin & 0x1ffff000u) == xenos_gpu.cp.front_address.load(std::memory_order_relaxed)) flipped(r); // counted alone
        return false;
    }
    const std::lock_guard held(swaps_lock);
    for (auto &s : swaps) {
        if (!s.bytes || begin >= s.address + s.bytes || end <= s.address || u64{s.address} + s.bytes > RAM_SIZE) continue;
        const u32 first = s.address >> 12, last = s.tail >> 12;
        if (kept_serials[first].load(std::memory_order_relaxed) <= s.serial || kept_serials[last].load(std::memory_order_relaxed) <= s.serial) continue;
        GPU::core::surface out{};
        if (!xenos_gpu.scanout(out)) return false;
        const u32 front = out.address & (RAM_SIZE - 1);
        out.address = s.address;
        if (!picture_request(out, s.r)) return false;
        s.serial = serial;
        s.ticket = ++tickets;
        swap_next = s.r;
        swap_next.ticket = s.ticket;
        swap_next.hold = front != s.address;
        return true;
    }
    return false;
}

void core::swap_compose() {
    // Into the surface shown: that is the flip.
    if (!swap_next.hold) flipped(swap_next), note_flip(swap_next.address, true, true), shown_held.fetch_add(1, std::memory_order_relaxed);
    const auto &r = xenos_gpu.cp.renderer;
    if (r.present(r.context, swap_next) != XENOS::present_result::queued) {
        const std::lock_guard held(swaps_lock);
        for (auto &s : swaps)
            if (s.ticket == swap_next.ticket) s.ticket = 0;
    }
}

// The primary surface's address written (by a guest thread, its vertical blank's handler, or by the command processor), or
// (`resolve`) a resolve into the surface shown, counted already. No wait here for the GPU, its lock or the render worker.
void core::note_flip(u32 address, bool changed, bool resolve) {
    static const std::array<u64, 2> log = [] {
        unsigned long long from = 1, to = 0;
        if (const char *e = test_env("XBOX360_FLIP_LOG")) std::sscanf(e, "%llu,%llu", &from, &to);
        return std::array<u64, 2>{from, to};
    }();
    if (frames >= log[0] && frames <= log[1]) {
        const u64 now = rt_machine_at(host_clock.counter()), blank = xenos_gpu.vblank_at;
        std::fprintf(stderr, "[flip] frame %llu: %s %08x%s by %s%d, %.2f ms after the vertical blank\n", static_cast<unsigned long long>(frames),
                     resolve ? "a resolve into the surface shown" : "surface", address, changed || resolve ? "" : " (the same)", tls_cpu ? "thread " : "the GPU ",
                     tls_cpu ? static_cast<int>(tls_cpu->regs.pir) : 0, (static_cast<double>(now) - static_cast<double>(blank)) / 3.2e6);
    }
    // The gap from the switch before, for rt_hitch (which looks at the display's frame ends alone).
    if ((changed || resolve) && real_time && hitch_ns) {
        const u64 at = host_clock.counter(), before = switch_at.exchange(at, std::memory_order_acq_rel);
        if (before && at > before)
            for (u64 had = switch_gap.load(std::memory_order_relaxed); had < at - before && !switch_gap.compare_exchange_weak(had, at - before, std::memory_order_relaxed);) {}
    }
    // XBOX360_FLIP_TIMES=1: each picture's flip by the host's counter (the vCPU sampler's clock, mach_absolute_time on macOS).
    static const bool flip_times = test_env("XBOX360_FLIP_TIMES") != nullptr;
    if (flip_times && (changed || resolve))
        std::fprintf(stderr, "[flip at] %llu frame %llu\n", static_cast<unsigned long long>(host_clock.counter()), static_cast<unsigned long long>(frames));
    if (resolve || !changed) return;
    xenos_gpu.cp.front_address.store(address & 0x1ffff000u, std::memory_order_relaxed);
    XENOS::present_request r{};
    flipped(r);
    if (!pictures_at_flip()) return;
    GPU::core::surface s{};
    if (!xenos_gpu.scanout(s) || !picture_request(s, r)) return;
    u64 ticket = 0;
    {
        const std::lock_guard held(swaps_lock);
        auto it = std::find_if(swaps.begin(), swaps.end(), [&](const swap_surface &k) { return k.bytes && k.address == r.address; });
        const u32 row = ((s.pitch + 31) & ~31u) * 32 * 4, rows = (s.y + s.height + 31) / 32;
        if (it == swaps.end()) {
            it = std::min_element(swaps.begin(), swaps.end(), [](const swap_surface &a, const swap_surface &b) { return a.used < b.used; });
            *it = {};
        }
        if (it->bytes != row * rows) it->ticket = 0;
        it->address = r.address, it->bytes = row * rows, it->tail = r.address + row * (rows - 1);
        it->used = ++swaps_used;
        if (it->r.same_picture(r) && swap_current(*it)) ticket = it->ticket;
        else it->ticket = 0;
    }
    const auto &port = xenos_gpu.cp.renderer;
    if (ticket && port.show(port.context, ticket, r.flips, r.flip_at, r.due, r.frame)) {
        shown_held.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Not composed, or not what the surface holds now: composed here, on a thread that may wait for room in the queue.
    shown_composed.fetch_add(1, std::memory_order_relaxed);
    submit_shared([this, r] { xenos_gpu.cp.renderer.present(xenos_gpu.cp.renderer.context, r); });
}

// The display's events due at the timeline's time (gpu_thread: on the clock's thread, as each comes, none behind the GPU).
bool core::clock_display(bool ahead) {
    const u64 before = xenos_gpu.vblanks, unseen = xenos_gpu.vblanks_unseen;
    char why[200];
    if (!xenos_gpu.display_events(ahead ? rt_machine_at(host_clock.counter()) : machine_cycles, why, sizeof why, ahead)) {
        if (ahead) {
            // (Nothing fails there today; if something comes to, the event is used up: said once.)
            static bool said = false;
            if (!said) said = true, std::fprintf(stderr, "[xbox360] a display event sent ahead of the machine's lock failed, and is not sent again: %s\n", why);
            return false;
        }
        cpu().stop("%s", why);
        return false;
    }
    if (xenos_gpu.vblanks != before) {
        blanks_ahead += ahead;
        const u64 real = rt_machine_at(host_clock.counter());
        // The field this blank leads into: when its picture is to be seen, the grid the window paces to.
        if (auto *grid = xenos_gpu.cp.renderer.field_due) {
            flip_catcher::field f{};
            u64 due = 0;
            if (pictures_at_flip() && xenos_gpu.field_at(xenos_gpu.vblank_at, f)) {
                const std::lock_guard held(catcher_lock);
                due = steady_at(catcher.soft(f));
            }
            grid->store(due, std::memory_order_relaxed);
        }
        late_blank.note(real > xenos_gpu.vblank_at ? real - xenos_gpu.vblank_at : 0, frames);
        // XBOX360_VBLANK_LOG=1: when each was due and went out, in ms of the machine's and the host's clock.
        static const bool log = test_env("XBOX360_VBLANK_LOG") != nullptr;
        // One raised with the last not acknowledged: where the thread that takes them (2) stands.
        if (log && xenos_gpu.vblanks_unseen != unseen) {
            const PPC::core &c = threads[2];
            std::fprintf(stderr, "[vblank unseen] %llu: thread 2 pc %08llx lr %08llx EE %d, priority %02llx pending %08x, where %u, parked %d, in a GPU wait %.2f ms, frame %llu\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                         static_cast<unsigned long long>(c.regs.lr & 0xffffffff), (c.regs.msr & PPC::MSR_EE) ? 1 : 0,
                         static_cast<unsigned long long>(IIC::priority(iic.blocks[2])), IIC::pending(iic.blocks[2]),
                         free_where[2].load(std::memory_order_relaxed), free_parked[2] ? 1 : 0,
                         pause_from[2].load() ? static_cast<double>(host_clock.counter() - pause_from[2].load()) * 1e3 / host_clock.counter_hz : 0.0,
                         static_cast<unsigned long long>(frames));
        }
        if (log) std::fprintf(stderr, "[vblank] %llu due %.5f out %.5f\n", static_cast<unsigned long long>(xenos_gpu.vblanks), xenos_gpu.vblank_at / 3.2e6, real / 3.2e6);
        static const bool trail = log && test_env("XBOX360_VBLANK_LOG")[0] == '2';
        if (trail && real > xenos_gpu.vblank_at + CLOCK_PERIOD) {
            const blank_trail &b = blank_trail_now;
            const u64 due = rt_counter_at(xenos_gpu.vblank_at), now = host_clock.counter();
            const auto ms = [&](u64 at) { return (static_cast<double>(at) - static_cast<double>(due)) * 1e3 / static_cast<double>(host_clock.counter_hz); };
            std::fprintf(stderr, "[late blank] %llu frame %llu: out %.2f ms late; the device thread: asked to wake at %+.2f ms, its step before did other work "
                                 "from %+.2f to %+.2f, it rose at %+.2f, had the machine's lock at %+.2f (the holder before: %d, where %u), raised the blank at %+.2f\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(frames), ms(now), b.asked ? ms(b.asked) : 0.0, ms(b.tail_from),
                         ms(b.tail_to), ms(b.rose), ms(b.got), b.owner, b.owner_where, ms(now));
            if (b.ahead_seen)
                std::fprintf(stderr, "[late blank]   while it waited for the lock a display event was due at %+.2f (the due time it saw %+.2f), its sending returned at %+.2f, "
                                     "the blanks then %llu\n", ms(b.ahead_seen), ms(rt_counter_at(b.ahead_due)), ms(b.ahead_done), static_cast<unsigned long long>(b.ahead_blanks));
            std::fprintf(stderr, "[late blank]   that other work: late interrupts to %+.2f, the round's waits to %+.2f, audio to %+.2f, the dropped blocks to %+.2f; "
                                 "the lock's holder took it at code %llx (this function at %llx)\n", ms(b.tail_parts[0]), ms(b.tail_parts[1]), ms(b.tail_parts[2]), ms(b.tail_to),
                         static_cast<unsigned long long>(b.owner_pc), static_cast<unsigned long long>(reinterpret_cast<u64>(+[] {})));
        }
    }
    return true;
}

// The timeline on the device thread: the machine's events up to the host clock's time, never past
// the frame's end (free_end: there thread 0's host thread is rung, and run_free returns), the
// audio's millisecond where no idle thread took it within 2 ms, the dropped blocks freed. `until`:
// the host counter at its next event (0: the frame's end reached, asleep until run_free's next).
bool core::device_timeline_step(u64 &until) {
    // XBOX360_VBLANK_LOG=2: this thread's steps noted for a late vertical blank's line (clock_display).
    static const bool blank_trail = test_env("XBOX360_VBLANK_LOG") && test_env("XBOX360_VBLANK_LOG")[0] == '2';
    blank_trail_now.on = blank_trail;
    free_where[DEVICE].store(4, std::memory_order_relaxed);
    const u64 frame_end = free_end.load(std::memory_order_acquire);
    // The clock runs on past the frame's end: without a limit while thread 0's host is in the frame (whatever holds it
    // there), CLOCK_PAST from where it left once it is out (a frontend that has stopped without a pause).
    // XBOX360_CLOCK_PAST_FRAME=1 (a test switch): from the frame's end whoever is where, as before.
    static const bool by_frame = test_env("XBOX360_CLOCK_PAST_FRAME") != nullptr;
    const u64 past = by_frame ? frame_end + CLOCK_PAST
                   : frame_running.load(std::memory_order_acquire) ? ~0ull : std::max(frame_end, frame_left.load(std::memory_order_acquire)) + CLOCK_PAST;
    const u64 end = clock_runs_on && !free_hold.load(std::memory_order_acquire) ? past : frame_end;
    const u64 began = machine_cycles;
    bool ok = true;
    u64 event;
    {
        const u64 rose = host_clock.counter();
        const int owner = mutex_owner.load(std::memory_order_relaxed);
        if (blank_trail) blank_trail_now.owner_pc = machine_mutex.taken_pc;
        // The display's events are under its own lock, not the machine's: one whose time comes while another thread holds the
        // machine's (a device's write, a change of the memory map: 14 and 20 ms each at a game's start) goes out from here, at
        // its time, its interrupt raised as the command processor raises its own. XBOX360_BLANKS_AHEAD=0 (a test switch): not.
        static const bool ahead_on = !(test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '0');
        bool ahead_ok = gpu_thread && real_time && ahead_on;
        if (blank_trail) blank_trail_now.ahead_seen = blank_trail_now.ahead_done = 0;
        const machine_guard guard(*this, [&] {
            // Only what this thread's own loop below would send, up to `end`: in a pause nothing past the frame's end (the
            // host's clock goes on through a pause, and an event sent ahead then is an interrupt raised into a held machine and
            // a display's time the machine has to catch up with after it: no vertical blank for as long as the wait was); with
            // the frontend away without a pause, CLOCK_PAST from where it left. In play `end` has no limit while thread 0's
            // host is in a frame: a ring run that holds the lock for 650 ms at a console's start is where these events must
            // go out at their time.
            // (XBOX360_BLANKS_AHEAD=2, a test switch: without that bound, as 09c7a308b had it, for XBOX360_TEST_PAUSE.)
            const u64 due = xenos_gpu.display_due.load(std::memory_order_relaxed);
            static const bool unbound = test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '2';
            if (ahead_ok && (due <= end || unbound) && rt_machine_at(host_clock.counter()) >= due) {
                if (blank_trail && !blank_trail_now.ahead_seen)
                    blank_trail_now.ahead_seen = host_clock.counter(), blank_trail_now.ahead_due = xenos_gpu.display_due.load(std::memory_order_relaxed),
                    blank_trail_now.ahead_blanks = xenos_gpu.vblanks;
                ahead_ok = clock_display(true);
                if (blank_trail) blank_trail_now.ahead_done = host_clock.counter();
            }
        });
        {
            const u64 got_at = host_clock.counter();
            if (blank_trail) {
                blank_trail_now.rose = rose, blank_trail_now.got = got_at, blank_trail_now.owner = owner;
                blank_trail_now.owner_where = owner >= 0 && owner < static_cast<int>(HOST_THREADS) ? free_where[static_cast<u32>(owner)].load(std::memory_order_relaxed) : 0;
            }
            const u64 real = rt_machine_at(rose), got = rt_machine_at(got_at), due = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
            if (real >= due) late_rise.note(real - due, frames);
            late_lock.note(got > real ? got - real : 0, frames);
            if (got > real + CLOCK_PERIOD) ++late_lock_owner[owner >= 0 && owner < static_cast<int>(THREADS) ? static_cast<u32>(owner) : THREADS];
        }
        // Wakes an interrupt raised without the machine's lock deferred (interrupt_wakes).
        if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
        // To the host clock's time, and once more to where it has come meanwhile (a few times at most): what came due
        // while a step ran long goes out now, not at this thread's next wake.
        for (u32 pass = 0; ok && pass < 4; ++pass) {
            const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
            if (machine_cycles >= target) break;
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                const u64 ms = machine_cycles / CLOCK_PERIOD;
                ok = advance_machine(step);
                if (machine_cycles / CLOCK_PERIOD != ms) {
                    const u64 real = rt_machine_at(host_clock.counter()), at = machine_cycles / CLOCK_PERIOD * CLOCK_PERIOD;
                    late_ms.note(real > at ? real - at : 0, frames);
                }
                if (gpu_thread) {
                    xenos_gpu.clock = machine_cycles;
                    if (ok && machine_cycles >= xenos_gpu.display_due) ok = clock_display();
                }
            }
        }
        event = std::min(next_event(), end);
        if (machine_cycles < frame_end) event = std::min(event, frame_end);
    }
    const u64 reached = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    if (!ok || (reached >= frame_end && (began < frame_end || !clock_runs_on))) free_wake(0);
    if (!ok) return false;
    if (blank_trail) blank_trail_now.tail_from = host_clock.counter();
    late_interrupts();
    if (blank_trail) blank_trail_now.tail_parts[0] = host_clock.counter();
    wait_round();
    if (blank_trail) blank_trail_now.tail_parts[1] = host_clock.counter();
    until = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end ? 0 : std::max<u64>(rt_counter_at(event), 1);
    free_where[DEVICE].store(11, std::memory_order_relaxed);
    if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at > host_clock.counter_hz / 500) audio_work(true);
    if (blank_trail) blank_trail_now.tail_parts[2] = host_clock.counter();
    free_where[DEVICE].store(5, std::memory_order_relaxed);
    free_collect();
    if (blank_trail) blank_trail_now.asked = until, blank_trail_now.tail_to = host_clock.counter();
    return true;
}

// XBOX360_LATE_IRQ=ms: a thread with an interrupt deliverable (pending above its priority) for that
// long, its state printed (read without its lock: a diagnostic), every 20 ms while it lasts, at most
// 400 lines.
void core::late_interrupts() {
    static const char *env = test_env("XBOX360_LATE_IRQ");
    if (!env) return;
    static const u64 after = host_clock.counter_hz * std::strtoull(env, nullptr, 10) / 1000;
    static std::array<u64, THREADS> since{}, said{};
    static u32 lines = 0;
    const u64 now = host_clock.counter();
    for (u32 t = 0; t < THREADS; ++t) {
        const u8 v = iic.deliverable(t);
        if (v == IIC::VECTOR_NONE) {
            if (since[t] && said[t])
                std::fprintf(stderr, "[xbox360 late interrupt] thread %u: taken after %.1f ms\n", t,
                             1000.0 * static_cast<double>(now - since[t]) / static_cast<double>(host_clock.counter_hz));
            since[t] = said[t] = 0;
            continue;
        }
        if (!since[t]) since[t] = now;
        if (now - since[t] < after || (said[t] && now - said[t] < host_clock.counter_hz / 50) || lines >= 400) continue;
        said[t] = now;
        ++lines;
        PPC::core &c = threads[t];
        std::fprintf(stderr,
                     "[xbox360 late interrupt] thread %u: vector %02x deliverable %.1f ms; priority %02llx pending %08x, EE %d, pc %08llx lr "
                     "%08llx, where %u, sleeping %d, parked %d, suspended %d, decrementer pending %d, controller version %u seen %u none %d; "
                     "rung %d, last rung %.2f ms ago (asleep %d), asleep since %.2f ms ago, %llu WFI exits\n",
                     t, v, 1000.0 * static_cast<double>(now - since[t]) / static_cast<double>(host_clock.counter_hz),
                     static_cast<unsigned long long>(IIC::priority(iic.blocks[t])), IIC::pending(iic.blocks[t]),
                     (c.regs.msr & PPC::MSR_EE) ? 1 : 0, static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                     static_cast<unsigned long long>(c.regs.lr & 0xffffffff), free_where[t].load(std::memory_order_relaxed),
                     free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0, free_parked[t] ? 1 : 0,
                     std::atomic_ref<bool>(c.suspended).load(std::memory_order_relaxed) ? 1 : 0,
                     std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_relaxed) ? 1 : 0,
                     iic.version[t].load(std::memory_order_relaxed), iic_seen[t], iic_none[t] ? 1 : 0,
                     free_bells[t].rung.load(std::memory_order_relaxed),
                     1000.0 * static_cast<double>(now - std::min(now, late_wake[t].load(std::memory_order_relaxed) >> 1)) /
                         static_cast<double>(host_clock.counter_hz),
                     static_cast<int>(late_wake[t].load(std::memory_order_relaxed) & 1),
                     1000.0 * static_cast<double>(now - std::min(now, late_slept[t].load(std::memory_order_relaxed))) /
                         static_cast<double>(host_clock.counter_hz),
                     static_cast<unsigned long long>(late_wfi[t].load(std::memory_order_relaxed)));
    }
}

// The device thread's turn, under the GPU's lock: the timeline's owed steps (the millisecond's tick,
// the display's events at the timeline's time), the ring's posted write pointer run, and a held ring
// polled where its poll is due on the host's clock (device_poll_ticks).
bool core::device_turn(u32 me) {
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const bool tick = gpu_tick_owed.exchange(false, std::memory_order_acq_rel);
    const bool display = !gpu_thread && now >= xenos_gpu.display_due;
    const bool poll = xenos_gpu.cp.held() && host_clock.counter() >= device_poll_at;
    if (!tick && !display && !poll && !xenos_gpu.cp.has_posted()) return true;
    char why[200];
    bool ok = true;
    // A long turn (XBOX360_HITCH_MS on): the device thread's timeline stands still through it, so it is
    // logged with what it did (taking the GPU's lock; the tick, display, ring run and poll) and its
    // time in the renderer's hooks (settles, hand-overs, writes after).
    const u64 turn_start = host_clock.counter();
    u64 hooks_before[3];
    for (u32 k = 0; k < 3; ++k) hooks_before[k] = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
    u64 locked_at = 0, steps_at = 0, run_at = 0, run_end = 0;
    struct turn_log {
        core &m;
        const u64 &start, &locked, &steps, &run, &run_end;
        const u64 (&hooks)[3];
        bool tick, display, poll;
        ~turn_log() {
            if (!m.hitch_ns || !m.real_time) return;
            const u64 end = m.host_clock.counter();
            const double hz = static_cast<double>(m.host_clock.counter_hz);
            const double ms = static_cast<double>(end - start) / hz * 1e3;
            if (ms < 20.0 || m.hitch_lines >= 2000) return;
            ++m.hitch_lines;
            const auto part = [&](u64 a, u64 b) { return a && b >= a ? static_cast<double>(b - a) / hz * 1e3 : 0.0; };
            double hook[3];
            for (u32 k = 0; k < 3; ++k)
                hook[k] = static_cast<double>(m.xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed) - hooks[k]) / hz * 1e3;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: a device turn took %.0f ms (%s%s%s): the GPU's lock %.0f ms, tick and display "
                                 "%.0f ms, ring run %.0f ms; in the renderer's hooks: settles %.0f ms, hand-overs %.0f ms, writes after %.0f ms\n",
                         stamp, static_cast<unsigned long long>(m.frames), ms, tick ? "tick " : "", display ? "display " : "", poll ? "poll" : "",
                         part(start, locked), part(locked, steps), part(run, run_end), hook[0], hook[1], hook[2]);
        }
    } log_turn{*this, turn_start, locked_at, steps_at, run_at, run_end, hooks_before, tick, display, poll};
    {
        // Taken only where it is free: another thread holding it (a guest thread putting a resolve
        // kept on the GPU into RAM waits for the renderer under it, settle_kept_now) had stood the
        // timeline still with it, the machine's clock, audio and interrupts (Tomb Raider's storm:
        // 73-90 ms turns). The turn's GPU work is left owed and tried again within a poll's time.
        const gpu_guard held(*this, gpu_guard::try_t{});
        if (threaded && !held.locked) {
            if (tick) gpu_tick_owed.store(true, std::memory_order_release);
            device_lock_busy.fetch_add(1, std::memory_order_relaxed);
            device_retry_soon = true;
            return true;
        }
        locked_at = host_clock.counter();
        bool tried = false;
        if (tick || display) {
            free_where[me].store(13, std::memory_order_relaxed);
            device_steps.fetch_add(1, std::memory_order_relaxed);
            // The tick looks at the display's events and tries a held ring again.
            if (tick) {
                ok = gpu_thread ? xenos_gpu.cp.retry(why, sizeof why) : xenos_gpu.tick(now, why, sizeof why);
                tried = true;
            }
            if (ok && !gpu_thread && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
        }
        steps_at = host_clock.counter();
        if (ok && xenos_gpu.cp.has_posted()) {
            free_where[me].store(12, std::memory_order_relaxed);
            device_runs.fetch_add(1, std::memory_order_relaxed);
            if (!gpu_thread) xenos_gpu.clock = now;
            run_at = host_clock.counter();
            ok = xenos_gpu.cp.run_posted(why, sizeof why);
            run_end = host_clock.counter();
            tried = true;
        }
        if (ok && poll && !tried && xenos_gpu.cp.held()) {
            free_where[me].store(14, std::memory_order_relaxed);
            device_polls.fetch_add(1, std::memory_order_relaxed);
            ok = xenos_gpu.poll(now, why, sizeof why);
        }
        // A held ring's next look: after an eighth of the time it has been held, 20 us (device_poll_ticks) to 100. (Every 20 us, Far
        // Cry 3's went to sleep and woke some 11000 times a second.)
        if (xenos_gpu.cp.held()) {
            const u64 at = host_clock.counter(), place = xenos_gpu.cp.held_at();
            if (place != device_held_at || !device_held_since) device_held_at = place, device_held_since = at;
            device_poll_at = at + std::clamp((at - device_held_since) / 8, device_poll_ticks, device_poll_ticks * 5);
        } else device_held_since = 0;
    }
    if (!ok) {
        {
            const machine_guard guard(*this);
            cpu().stop("%s", why);
        }
        free_wake(0);
    }
    return ok;
}

bool core::advance_machine(u64 step) {
    // Suspended threads an interrupt raised without the machine's lock would have woken.
    if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
    const u64 before = machine_cycles;
    std::atomic_ref<u64>(machine_cycles).store(before + step, std::memory_order_release);
    if (blank_trail_now.on) blank_trail_now.step_marks[0] = host_clock.counter();
    if (disc_came.load(std::memory_order_relaxed) && disc_came.exchange(false, std::memory_order_acquire)) disc_data_came();
    if (blank_trail_now.on) blank_trail_now.step_marks[1] = host_clock.counter();
    // XBOX360_SATA_DELAY_US: a held transfer whose time has come moves now. The hard disk's, free running with a helper
    // thread, as that thread's job (under the machine's lock, as a guest thread's own move): its write is the host's file's
    // too, and one that allocates is synced, 20 ms on a Steam Deck once after every power-on of a game whose row holds its
    // disk's transfers (title_disk_us), in this step, on the thread that sends the vertical blanks (one 5 to 13 ms late in
    // every such start). A guest thread at the port's registers before the job runs finds the hold released and moves it
    // itself; the job then finds nothing to move. (The DVD's move is a copy out of memory: here, as it was.)
    for (u32 n = 0; n < 2; ++n)
        if (sata_delay &d = sata_delays[n]; d.due && !d.released && machine_cycles >= d.due) {
            d.released = true;
            if (n && helper_thread && device_timeline && free_running.load(std::memory_order_acquire))
                submit_shared([this, n] {
                    const machine_guard held(*this);
                    sata_move(n ? sata_hdd : sata_dvd);
                });
            else sata_move(n ? sata_hdd : sata_dvd);
        }
    if (blank_trail_now.on) blank_trail_now.step_marks[4] = host_clock.counter();
    for (u32 n = 0; n < 2; ++n)
        if (const u64 due = sata_lines[n].due; due && machine_cycles >= due) sata_answer(n);
    if (blank_trail_now.on) blank_trail_now.step_marks[2] = host_clock.counter();
    // The SMC's clock interrupt, each millisecond of machine time (smc.h).
    if (machine_cycles / CLOCK_PERIOD != before / CLOCK_PERIOD) {
        // XBOX360_CLOCK_OWED=0: the milliseconds of a late step lost but one, as before 2026-12-15.
        static const bool owed = !(test_env("XBOX360_CLOCK_OWED") && test_env("XBOX360_CLOCK_OWED")[0] == '0');
        if (smc.clock_tick(owed ? machine_cycles / CLOCK_PERIOD - before / CLOCK_PERIOD : 1)) pci_interrupt(0);
        // The USB controllers' time-driven state (EHCI's frame list rollover), each millisecond.
        for (u32 i = 0; i < ehci.size(); ++i) {
            ehci[i].advance(machine_cycles);
            ehci_interrupt(i);
        }
        ohci_frames();
        // The XMA decoder's running contexts served, then the audio engines play on: here on the
        // fixed clock; free running, as work of its own (queue_audio).
        if (free_running.load(std::memory_order_acquire)) queue_audio(machine_cycles);
        else audio_service(machine_cycles);
        apply_guest_patches();
        // A command processor ring held by a WAIT_REG_MEM tries again (and the display's events):
        // below, with the GPU's other steps.
        gpu_tick_owed = true;
    }
    // The GPU's steps, under its lock: the millisecond's tick, the display's vertical blank and line
    // compare after they fall, a ring held by a WAIT_REG_MEM polled (GPU::core::WAIT_POLL). The
    // fixed clock takes them here, in that order, so every step is exact.
    if (blank_trail_now.on) {
        // XBOX360_VBLANK_LOG=2: a step of the timeline that took over a millisecond, and which part of it.
        const u64 now = host_clock.counter();
        blank_trail_now.step_marks[3] = now;
        const auto ms = [&](u64 a, u64 b) { return static_cast<double>(b - a) * 1e3 / static_cast<double>(host_clock.counter_hz); };
        const u64 *k = blank_trail_now.step_marks;
        if (now - k[0] > host_clock.counter_hz / 1000)
            std::fprintf(stderr, "[long step] frame %llu: %.2f ms: the disc's data %.2f, the drives' held transfers %.2f, their interrupts %.2f, the millisecond's work "
                                 "(clock, USB, audio queued, patches) %.2f\n",
                         static_cast<unsigned long long>(frames), ms(k[0], now), ms(k[0], k[1]), ms(k[1], k[4]), ms(k[4], k[2]), ms(k[2], now));
    }
    const bool poll_crossed = machine_cycles / GPU::core::WAIT_POLL != before / GPU::core::WAIT_POLL;
    const bool display_now = machine_cycles >= xenos_gpu.display_due;
    // Free running, all of them after the timeline's steps, with the machine's lock let go
    // (gpu_steps): only owed here, so the timeline never runs the command processor (a held ring's
    // poll runs its commands on) or waits for it under the machine's lock.
    if (free_running.load(std::memory_order_acquire)) {
        if (!device_thread && poll_crossed && xenos_gpu.cp.held()) gpu_poll_owed = true;
    } else if (gpu_tick_owed || gpu_poll_owed || display_now || (poll_crossed && xenos_gpu.cp.held())) {
        const gpu_guard held(*this);
        {
            char why[200];
            if (gpu_tick_owed) {
                gpu_tick_owed = false;
                if (!xenos_gpu.tick(machine_cycles, why, sizeof why)) {
                    cpu().stop("%s", why);
                    return false;
                }
            }
            if (machine_cycles >= xenos_gpu.display_due && !xenos_gpu.display_events(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
            // Polled where the ring is held after the tick (as before the GPU had its own lock).
            const bool poll = (gpu_poll_owed || poll_crossed) && xenos_gpu.cp.held();
            gpu_poll_owed = false;
            if (poll && !xenos_gpu.poll(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
        }
    }
    // XBOX360_STOP_AT=N stops the machine once N machine cycles have passed, for its report.
    if (stop_at && machine_cycles >= stop_at) {
        threads[0].stop("stopped by request at %llu machine cycles (XBOX360_STOP_AT)",
                        static_cast<unsigned long long>(machine_cycles));
        return false;
    }
    // The time base at 1/64 of the machine's cycles: the ticks the step crossed, at once.
    const u64 ticks = (machine_cycles >> 6) - (before >> 6);
    for (auto &c : cores) c.tick(ticks);
    const bool free = free_running.load(std::memory_order_acquire);
    if (!dec_local)
        for (u32 t = 0; t < THREADS; ++t)
            if (threads[t].tick(ticks) && free) free_wake(t);
    return true;
}

// A CTRL write (CBE Handbook Table 10-3): a thread can suspend itself and resume its sibling, never
// suspend the sibling; RUN is kept with its history bit. Only in hypervisor state.
void core::ctrl_written(PPC::core &who, u32 value) {
    if ((who.regs.msr & (PPC::MSR_HV | PPC::MSR_PR)) != PPC::MSR_HV) {
        report_unmodelled("xbox360 CTRL", "a write outside hypervisor state, ignored as the hardware does");
        return;
    }
    PPC::core_shared &s = *who.shared;
    const u32 t = who.regs.pir, sibling = t ^ 1;
    const u32 own_te = who.second_thread ? PPC::CTRL_TE1 : PPC::CTRL_TE0;
    const u32 other_te = who.second_thread ? PPC::CTRL_TE0 : PPC::CTRL_TE1;
    if (value & PPC::CTRL_RUN) s.ctrl |= who.second_thread ? 0x4000u : 0x8000u;
    s.ctrl = (s.ctrl & ~PPC::CTRL_RUN) | (value & PPC::CTRL_RUN);
    if ((value & other_te) && !(s.ctrl & other_te)) {
        s.ctrl |= other_te;
        wake_thread(sibling, 0b101); // resumed by a CTRL write
    }
    if (!(value & own_te)) {
        s.ctrl &= ~own_te;
        std::atomic_ref<bool>(who.suspended).store(true, std::memory_order_release);
        cpu_power_settle();
    }
}

// A resumed thread starts at the system reset vector (CBE Handbook 10.8.2).
void core::wake_thread(u32 t, u32 reason) {
    PPC::core &c = threads[t];
    if (!c.suspended) return;
    c.shared->ctrl |= (t & 1) ? PPC::CTRL_TE1 : PPC::CTRL_TE0;
    ever_ran[t] = true;
    c.system_reset(reason);
    // Free running, its host thread sees the reset state once it sees the thread resumed.
    std::atomic_ref<bool>(c.suspended).store(false, std::memory_order_release);
    if (free_running.load(std::memory_order_acquire)) free_wake(t);
}

// Where the CPU stopped and why: its registers, the last POST code and the instruction it stopped at.
// The guest kernel's threads, by its own lists: each hardware thread's KPCR (r13) names its current KTHREAD (+0x100), a
// KTHREAD its process (+0x84), a process its threads' list (+4), which runs through each KTHREAD at the offset found here.
// (The layouts as Xenia's kernel headers have them.)
void core::print_guest_threads() {
    const auto word = [&](u32 ea) -> u32 {
        translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) {
            // Not in this thread's translations now (another thread's stack, where its wait blocks lie): the page walk.
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return 0;
            const u8 *p = ram + hit.physical;
            return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        }
        const u8 *p = bytes_at(t, 4, false);
        return p ? (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3] : 0;
    };
    std::vector<u32> seen;
    const auto was = tls_cpu;
    for (u32 t = 0; t < THREADS; ++t) {
        tls_cpu = &threads[t];
        const u32 current = word(static_cast<u32>(threads[t].regs.gpr[13]) + 0x100), process = word(current + 0x84);
        std::fprintf(stderr, "[xbox360 guest thread] hardware thread %u runs %08x of process %08x\n", t, current, process);
        const u32 head = process + 4, first = word(head);
        if (!process || !first || first == head) continue;
        u32 offset = 0;
        for (u32 o = 0x60; o < 0x120 && !offset; o += 4)
            if ((word(first - o) >> 24) == 6 && word(first - o + 0x84) == process) offset = o;
        if (!offset) continue;
        for (u32 e = first, n = 0; e && e != head && n < 300; e = word(e), ++n) {
            const u32 k = e - offset;
            if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
            seen.push_back(k);
            std::fprintf(stderr, "[xbox360 guest thread] %08x id %x state %u priority %u start %08x on %u, waits:", k, word(k + 0x14c), word(k + 0x6c) >> 24,
                         word(k + 0x70) >> 24, word(k + 0x150), word(k + 0x8c) >> 24);
            // Its stack (where its wait blocks lie) as the hardware thread it last ran on translates it.
            const u32 its = word(k + 0xbc);
            if (its < THREADS) tls_cpu = &threads[its];
            for (u32 b = word(k + 0xa8), i = 0; b && i < 8; ++i) {
                const u32 object = word(b + 0xc);
                std::fprintf(stderr, " %08x (type %x signal %x)", object, word(object) >> 24, word(object + 4));
                const u32 next = word(b + 0x10);
                if (next == word(k + 0xa8) || next == b) break;
                b = next;
            }
            std::fprintf(stderr, "\n[xbox360 guest thread]   words:");
            for (u32 o = 0; o < 0x180; o += 4) std::fprintf(stderr, " %x", word(k + o));
            std::fprintf(stderr, "\n");
            print_back_chain(word(k + 0x64));
            tls_cpu = &threads[t];
        }
    }
    tls_cpu = was;
}

// The stack's back chain: each frame's first word is the caller's r1, and the 360's compiler saves
// the return address 8 bytes below that (stw r12,-8(r1) before stwu). Read through the running
// thread's translation.
void core::print_back_chain(u64 frame) {
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        const u8 *p = nullptr;
        if (t.what == translation::kind::fault) {
            // (Another thread's stack, not in this one's translations now: the page walk.)
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return false;
            p = ram + hit.physical;
        } else {
            p = bytes_at(t, 4, false);
        }
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::fprintf(stderr, "[xbox360]   back chain from %08llx:", static_cast<unsigned long long>(frame));
    for (int depth = 0; depth < 24; ++depth) {
        u32 caller = 0, saved_lr = 0;
        if (!word(frame, caller)) {
            std::fprintf(stderr, " (%08llx does not translate)", static_cast<unsigned long long>(frame));
            break;
        }
        if (!caller || caller <= frame || caller - frame > 0x10000) {
            std::fprintf(stderr, " (ends: %08x)", caller);
            break;
        }
        if (!word(caller - 8, saved_lr)) break;
        std::fprintf(stderr, " %08x", saved_lr);
        frame = caller;
    }
    std::fprintf(stderr, "\n");
}

// The 4 KB above a stack pointer, each word that looks like code (the kernel's 0x80000000-0x801FFFFF,
// a title's 0x82000000-0x8FFFFFFF) with its offset: the saved LRs and the saved context of an
// exception (SRR0, LR, CTR) a back chain does not walk through. Dishonored's bug check 1Eh (an
// instruction fetch at a garbage address, 1 run in 4 or so) is what it was added for.
void core::print_stack_code_words(u64 sp) {
    std::fprintf(stderr, "[xbox360]   code-like words above %08llx:", static_cast<unsigned long long>(sp));
    u32 shown = 0;
    for (u64 at = sp & ~3ull; at < (sp & ~3ull) + 0x1000 && shown < 96; at += 4) {
        const translation t = translate(at, access::read);
        if (t.what == translation::kind::fault) break;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) break;
        const u32 v = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        if ((v >= 0x80000000u && v < 0x80200000u) || (v >= 0x82000000u && v < 0x90000000u)) {
            std::fprintf(stderr, "%s+%llx:%08x", shown % 8 ? " " : "\n[xbox360]     ", static_cast<unsigned long long>(at - sp), v);
            ++shown;
        }
    }
    std::fprintf(stderr, "\n");
}

// New translation generations by cause (generation_causes): since `from` a second over `secs`, or
// in all where `from` is null.
void core::print_generation_causes(const std::array<u64, GEN_CAUSES> *from, double secs) {
    static constexpr const char *names[GEN_CAUSES] = {"",           "a segment",          "every segment",    "HRMOR",
                                                      "the context", "TLB, no host layer", "TLB, VSID-0 count to or from 0",      "TLB, past its segment",
                                                      "TLB, a VSID many EAs reach",              "TLB, across 4 GB"};
    char line[600];
    int n = std::snprintf(line, sizeof line, "%s", from ? "[xbox360 profile]   new generations a second by cause:" : "[xbox360] new translation generations by cause:");
    bool any = false;
    for (u32 k = 1; k < GEN_CAUSES; ++k) {
        const u64 count = generation_causes[k] - (from ? (*from)[k] : 0);
        if (!count || n >= static_cast<int>(sizeof line)) continue;
        any = true;
        n += from ? std::snprintf(line + n, sizeof line - n, " %s %.0f;", names[k], count / secs)
                  : std::snprintf(line + n, sizeof line - n, " %s %llu;", names[k], static_cast<unsigned long long>(count));
    }
    if (any) std::fprintf(stderr, "%s\n", line);
    if (!from) {
        std::fprintf(stderr, "[xbox360] TLB entry changes taken page by page: %llu; %llu mappings refused as the core's other thread had changed their translation\n",
                     static_cast<unsigned long long>(precise_tlb_changes.load()), static_cast<unsigned long long>(translations_overtaken.load()));
        static constexpr const char *regs[3] = {"LPCR", "LPIDR", "HID6"};
        for (u32 r = 0; r < 3; ++r)
            if (const u64 same = context_writes[r][0].load(), changed = context_writes[r][1].load(); same || changed)
                std::fprintf(stderr, "[xbox360]   %s written %llu times: %llu changed what translations depend on (a new generation each)\n", regs[r],
                             static_cast<unsigned long long>(same + changed), static_cast<unsigned long long>(changed));
        std::vector<std::pair<u64, u64>> pcs(context_change_pcs.begin(), context_change_pcs.end());
        std::sort(pcs.begin(), pcs.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        for (size_t i = 0; i < pcs.size() && i < 6; ++i)
            std::fprintf(stderr, "[xbox360]     changed at %016llx: %llu\n", static_cast<unsigned long long>(pcs[i].first),
                         static_cast<unsigned long long>(pcs[i].second));
    }
}

void core::report_stop() {
    std::atomic_ref<bool>(stop_reported).store(true, std::memory_order_release);
    if (!census.empty()) print_census();
    if (ci_enabled) ci.print_stats();
    print_host_calls();
    print_generation_causes(nullptr, 0);
    const auto &r = cpu().regs;
    std::fprintf(stderr, "[xbox360] thread %u stopped after %llu of its instructions (%llu cycles in all): %s\n", r.pir,
                 static_cast<unsigned long long>(cpu().cycles), static_cast<unsigned long long>(machine_cycles),
                 cpu().stop_reason);
    for (const auto &c : threads)
        if (&c != &cpu())
            std::fprintf(stderr, "[xbox360]   thread %u %s  pc %016llx  %llu instructions, %llu interrupts\n",
                         c.regs.pir, c.suspended ? (ever_ran[c.regs.pir] ? "suspended" : "not started") : "running",
                         static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.cycles),
                         static_cast<unsigned long long>(c.interrupts_taken));
    std::fprintf(stderr, "[xbox360]   thread %u took %llu interrupts\n", r.pir,
                 static_cast<unsigned long long>(cpu().interrupts_taken));
    if (!firmware_ready) return;
    std::fprintf(stderr, "[xbox360]   POST %02x  pc %016llx  lr %016llx  ctr %016llx\n", post,
                 static_cast<unsigned long long>(r.pc), static_cast<unsigned long long>(r.lr),
                 static_cast<unsigned long long>(r.ctr));
    std::fprintf(stderr, "[xbox360]   msr %016llx  cr %08x  xer %08x\n", static_cast<unsigned long long>(r.msr),
                 r.cr_value(), r.xer);
    for (u32 i = 0; i < 32; i += 4)
        std::fprintf(stderr, "[xbox360]   r%-2u %016llx  r%-2u %016llx  r%-2u %016llx  r%-2u %016llx\n", i,
                     static_cast<unsigned long long>(r.gpr[i]), i + 1, static_cast<unsigned long long>(r.gpr[i + 1]),
                     i + 2, static_cast<unsigned long long>(r.gpr[i + 2]), i + 3,
                     static_cast<unsigned long long>(r.gpr[i + 3]));
    // XBOX360_RAM_DUMP=path writes RAM there as it stands, to read the code that ran.
    // XBOX360_RAM_DUMP_BYTES=N writes only RAM's first N bytes.
    if (const char *path = test_env("XBOX360_RAM_DUMP"); path && ram) {
        u64 bytes = RAM_SIZE;
        if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
        if (FILE *f = std::fopen(path, "wb")) {
            const size_t written = std::fwrite(ram, 1, bytes, f);
            const bool closed = std::fclose(f) == 0;
            if (written == bytes && closed) {
                std::fprintf(stderr, "[xbox360]   RAM written to %s\n", path);
            } else {
                std::remove(path);
                std::fprintf(stderr, "[xbox360]   RAM NOT written to %s: %zu of %llu bytes went out (disk full?)\n", path,
                             written, static_cast<unsigned long long>(bytes));
            }
        } else {
            std::fprintf(stderr, "[xbox360]   cannot write RAM to %s\n", path);
        }
    }
    // XBOX360_STOP_CHAIN=address[,address...]: each a frame to follow besides r1's (another thread's
    // stack, found from a pointer into it).
    std::vector<u64> chains{r.gpr[1]};
    for (const char *from = test_env("XBOX360_STOP_CHAIN"); from && *from;) {
        char *end = nullptr;
        const u64 at = std::strtoull(from, &end, 0);
        if (end == from) break;
        chains.push_back(at);
        from = *end == ',' ? end + 1 : end;
    }
    for (u64 frame : chains) print_back_chain(frame);
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    // XBOX360_STOP_WORDS=address,count[;address,count...] prints count words of guest memory from
    // each address.
    for (const char *spec = test_env("XBOX360_STOP_WORDS"); spec && *spec;) {
        char *end = nullptr;
        u64 at = std::strtoull(spec, &end, 0) & ~3ull;
        if (end == spec) break;
        u64 count = 64;
        if (*end == ',') count = std::strtoull(end + 1, &end, 0);
        for (u64 n = 0; n < count; ++n, at += 4) {
            u32 value = 0;
            if (n % 8 == 0) std::fprintf(stderr, "%s[xbox360]   %08llx:", n ? "\n" : "", static_cast<unsigned long long>(at));
            if (word(at, value)) std::fprintf(stderr, " %08x", value);
            else std::fprintf(stderr, " --------");
        }
        std::fprintf(stderr, "\n");
        spec = *end == ';' ? end + 1 : end;
    }
    // XBOX360_STOP_DUMP=address,length,path[;...] writes each virtual range to a file, translated a
    // page at a time from the stopped thread's view (zeros where a page does not translate).
    for (const char *spec = test_env("XBOX360_STOP_DUMP"); spec && *spec;) {
        char *end = nullptr;
        const u64 from = std::strtoull(spec, &end, 0);
        if (end == spec || *end != ',') break;
        const u64 length = std::strtoull(end + 1, &end, 0);
        if (*end != ',') break;
        const char *path = end + 1;
        const char *stop = std::strchr(path, ';');
        const std::string file(path, stop ? static_cast<size_t>(stop - path) : std::strlen(path));
        std::vector<u8> bytes(length);
        u64 missing = 0;
        for (u64 at = 0; at < length; at += 4) {
            u32 value = 0;
            if (!word(from + at, value)) {
                ++missing;
                continue;
            }
            for (u32 i = 0; i < 4 && at + i < length; ++i) bytes[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        }
        if (FILE *f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360]   %08llx+%llx written to %s (%llu words did not translate)\n", static_cast<unsigned long long>(from),
                         static_cast<unsigned long long>(length), file.c_str(), static_cast<unsigned long long>(missing));
        }
        spec = stop ? stop + 1 : path + file.size();
    }
    // The display's timing and viewport as the CPU wrote them (the kernel's line waits read them).
    std::fprintf(stderr, "[xbox360]   display:");
    for (u32 offset : {0x6000u, 0x6004u, 0x6008u, 0x600cu, 0x6010u, 0x6014u, 0x6018u, 0x601cu, 0x6020u, 0x6534u, 0x6538u, 0x653cu, 0x6540u, 0x6544u, 0x6580u, 0x6584u}) {
        u32 value = 0;
        std::fprintf(stderr, " +%x %s", offset, xenos_gpu.display_value(offset, value) ? "" : "(unwritten)");
        std::fprintf(stderr, "%x", value);
    }
    std::fprintf(stderr, "\n");
    if (const translation t = translate(r.pc, access::fetch); t.what != translation::kind::fault)
        if (const u8 *p = bytes_at(t, 4, false)) {
            const u32 op = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
            char text[80];
            PPC::disassemble(op, r.pc, text, sizeof text);
            std::fprintf(stderr, "[xbox360]   at pc: %08x  %s\n", op, text);
        }
}

// The guest patches (xbox360_patches.h), each once its expected words hold and the boot chain has
// handed over: before that the hypervisor and kernel in RAM are CD's base image, which an update's CF
// hashes byte for byte (CF 5766 at 0x3C0638: SHA-1 of RAM from 0, against the hash CG carries) and
// refuses where a patch has changed it.
void core::apply_guest_patches() {
    if (!ram || !chain_done) return;
    const auto &list = guest_patches();
    const auto word = [&](u32 at) { return u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3]; };
    for (size_t n = 0; n < list.size(); ++n) {
        if (guest_patched >> n & 1) continue;
        const guest_patch &p = list[n];
        if (p.virtual_addresses) {
            // Translated as thread 0's code sees them; tried again later where any does not translate yet.
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            guest_patch at = p;
            bool mapped = true;
            for (auto *side : {&at.expect, &at.write})
                for (auto &[a, value] : *side) {
                    const translation t = translate(a, access::fetch);
                    if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) mapped = false;
                    else a = static_cast<u32>(t.physical);
                }
            running = was;
            if (!mapped) continue;
            bool holds = true;
            for (const auto &[a, value] : at.expect) holds = holds && word(a) == value;
            if (!holds) continue;
            for (const auto &[a, value] : at.write)
                for (u32 i = 0; i < 4; ++i) ram[a + i] = static_cast<u8>(value >> (24 - 8 * i));
            for (const auto &[a, value] : at.write) {
                ci.invalidate_page(a >> 12);
            }
            guest_patched |= u64{1} << n;
            report_unmodelled(p.component, p.report);
            continue;
        }
        if (host_calls_off && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return (w.second >> 26) == (PPC::HOST_CALL >> 26); }))
            continue;
        // The yield's patch only where it can act: real time, XBOX360_YIELD_US set or the poll park on.
        if ((!yield_ticks || (yield_by_default && !core_mode)) && !poll_park &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::delay_yield); }))
            continue;
        // (Written once free running has begun, the kernel's image in RAM before that. With three host threads the thread's
        // turns pass it by for the wait: free_turn's yield park.)
        if ((!yield_now_ticks || !free_running.load(std::memory_order_acquire) || (yield_now_by_default && !core_mode)) &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::yield_now); }))
            continue;
        // The halt report in real time only (the fixed clock's code and state hashes unchanged).
        if (!halt_report && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::halt_all); }))
            continue;
        bool holds = true;
        for (const auto &[at, value] : p.expect) holds = holds && word(at) == value;
        if (!holds) continue;
        for (const auto &[at, value] : p.write)
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        if (p.code) {
            u32 last = ~0u;
            for (const auto &[at, value] : p.write) {
                if (at >> 12 == last) continue;
                last = at >> 12;
                ci.invalidate_page(last);
            }
        }
        guest_patched |= u64{1} << n;
        report_unmodelled(p.component, p.report);
    }
}

bool core::ram_span(u64 ea, u64 bytes, access a, std::pair<u64, u64> avoid) {
    while (bytes) {
        const translation t = translate(ea, a);
        if (t.what != translation::kind::ram || !t.page_bytes) return false;
        const u64 take = std::min(bytes, t.page_bytes - (ea & (t.page_bytes - 1)));
        if (t.physical + take > RAM_SIZE) return false;
        if (avoid.second && t.physical < avoid.first + avoid.second && avoid.first < t.physical + take) return false;
        ea = cpu().next_address(ea + take);
        bytes -= take;
    }
    return true;
}

namespace {
// Guest bytes for the native SHA-1, read where they lie: each piece the run of RAM to its page's end.
// Checked as RAM beforehand (core::ram_span).
struct guest_bytes final : sha_bytes {
    core &m;
    u64 ea;
    guest_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 at = m.cpu().next_address(ea + offset);
        const translation t = m.translate(at, access::read);
        return {m.ram + t.physical, std::min(most, t.page_bytes - (at & (t.page_bytes - 1)))};
    }
};
// The same bytes through the guest's own load path, a byte at a time (XBOX360_HOST_CALLS=verify).
struct loaded_bytes final : sha_bytes {
    core &m;
    u64 ea;
    mutable u8 bytes[64]{};
    loaded_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 n = std::min<u64>(most, sizeof bytes);
        for (u64 i = 0; i < n; ++i) bytes[i] = static_cast<u8>(m.read(m.cpu().next_address(ea + offset + i), 1));
        return {bytes, n};
    }
};
} // namespace

// The hypervisor's SHA-1 (xbox360_patches.h): its state and bytes read through the thread's own
// translation (its keyed and real-mode views), in place; the state copied out and back (it may lie
// across two pages). Where any of it is not RAM, or the bytes overlap the state, the displaced mflr
// r12 runs and the guest's own code goes on.
void core::core_loop(u32 w, u64 end) {
    const auto [a, b] = turns_of(w);
    tls_core = static_cast<int>(w);
    name_host_thread(a != b ? CORE_NAMES[w] : HW_THREAD_NAMES[a]);
    place_host_thread(static_cast<int>(w), CORES + static_cast<u32>(std::popcount(core_split)));
    // The frame's host thread runs the first core. A frame whose end the clock is past as it begins (this thread was elsewhere:
    // a file written, a window dragged) still gives the core this long: with none, and every next frame late too, its two
    // threads never ran again and the game stood still for good.
    const u64 began = end ? host_clock.counter() : 0;
    const u64 least = end && rt_machine_at(began) >= end ? began + host_clock.counter_hz / 500 : 0;
    while (free_running.load(std::memory_order_acquire) && !pool.quit) {
        if (end && (stopped_thread() || (std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end && (!least || host_clock.counter() >= least)))) break;
        // The frontend's pause (begin_hold): this core's two threads held, nothing run, till play. Running on, they read the time
        // base on through the pause (its anchor the old one till the clock starts again) and, never let go back (tb_seen), stood
        // still as long again after it: the game waited that long with no picture and no sound (the owner in Mirror's Edge,
        // 2026-12-23: the app's menu open 72 s, then 46 s of nothing). Thread 0's core is held by the frames stopping.
        if (!end && free_hold.load(std::memory_order_acquire)) {
            core_hold(w);
            continue;
        }
        if (end) free_steps.fetch_add(1, std::memory_order_relaxed);
        bool ran = false;
        // (The turns' counts and times and the priority census: only with the real-time report, XBOX360_RT_STATS. A turn
        // pays no clock read or count for them otherwise.)
        const bool turn_stats = rt_stats_every != 0;
        const u64 turns_from = turn_stats ? host_clock.counter() : 0;
        for (u32 t = a; t <= b; ++t) {
            const u32 o = t ^ 1;
            // This thread's bell taken before it looks at what rang it: one after that is for its next turn.
            free_bells[t].rung.exchange(0, std::memory_order_seq_cst);
            if (PPC::jit::word_kicks) (void)PPC::jit::leave_asked(threads[t]); // (it looks now at what it was asked for)
            // The other thread runnable at its last turn, or rung since (an interrupt for it, or it was resumed): this one's
            // chunk ends at the slice. Rung while this host thread slept, it is only woken, not kicked (free_wake): this
            // thread, with work of its own by then, had run first and with no end to its chunk but its own timers, the
            // other's interrupt waiting 50 ms and more, or, where this one spun for the other, up to its decrementer's
            // 43 s (2026-12-16: a game started after another, its boot standing 40 s at a time).
            // A quarter slice after its sibling handed the core over at a spin hint: the sibling looks at what it spins on
            // again soon (it may wait on another core's thread, a few microseconds away).
            core_slice_end[w] = a != b && (core_runnable[o] || free_bells[o].rung.load(std::memory_order_seq_cst))
                                    ? host_clock.counter() + (core_spun[o] ? core_slice_ticks / 4 : core_slice_ticks)
                                    : 0;
            // A late frame's turns end by its least too. Its end was rung before its first turn (the timeline already there), the
            // ring and the kick were spent on that turn, and nothing rings again: a thread spinning on the kernel's tick count, its
            // sibling idle, had its next turn end only at a decrementer, 43 s later, the timeline standing at the frame's end all
            // the while (Mirror's Edge's boot where Metal compiled the shaders afresh, 2026-12-23).
            if (const u64 now = host_clock.counter(); least && now < least && late_least)
                core_slice_end[w] = core_slice_end[w] ? std::min(core_slice_end[w], least) : least;
            tls_cpu = &threads[t];
            // Its spin hint hands the core over where the other had work at its last turn and did not end that turn at
            // a spin hint itself (two spinning would trade the core at every round of their loops).
            std::atomic_ref<u8>(threads[t].spin_yield).store(a != b && core_runnable[o] && !core_spun[o] ? 1 : 0, std::memory_order_relaxed);
            const u64 run_before = turn_stats ? perf_run_ticks[t].load(std::memory_order_relaxed) : 0;
            const bool sibling_waits = a != b && core_runnable[o];
            core_runnable[t] = free_turn(threads[t]);
            // The census of the chip's priority hints: this turn's running time under the hint in force at its end.
            if (const u64 ran_ticks = turn_stats ? perf_run_ticks[t].load(std::memory_order_relaxed) - run_before : 0) {
                const u8 hint = std::atomic_ref<u8>(threads[t].smt_priority).load(std::memory_order_relaxed);
                const u32 level = hint == 1 || hint == 6 ? 0 : hint == 3 || hint == 5 || hint == 7 ? 2 : 1;
                smt_ticks[t][level].fetch_add(ran_ticks, std::memory_order_relaxed);
                if (sibling_waits) smt_wait_ticks[t][level].fetch_add(ran_ticks, std::memory_order_relaxed);
            }
            // Its time to its next turn (the guest profile's): the other thread's turn where it has work, else parked.
            free_where[t].store(core_runnable[t] && a != b ? WHERE_SIBLING : 3, std::memory_order_relaxed);
            core_spun[t] = std::atomic_ref<u8>(threads[t].spin_yield).exchange(0, std::memory_order_relaxed) == 2;
            ran = ran || core_runnable[t];
            if (turn_stats && core_runnable[t] && w < CORES) core_turns[w].fetch_add(1, std::memory_order_relaxed);
        }
        core_slice_end[w] = 0;
        if (turn_stats && ran && w < CORES) core_turn_ticks[w].fetch_add(host_clock.counter() - turns_from, std::memory_order_relaxed);
        if (ran) continue;
        free_where[a].store(6, std::memory_order_relaxed);
        if (host_work_one(w)) continue;
        free_where[a].store(3, std::memory_order_relaxed);
        free_where[b].store(3, std::memory_order_relaxed);
        const u64 now = host_clock.counter();
        if (least && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end) break; // (late, and nothing to run)
        core_wait(w, idle_poll_ticks && (free_parked[a] || free_parked[b]) ? now + idle_poll_ticks : 0);
        if (end) {
            ++rt_waits;
            rt_wait_ticks += host_clock.counter() - now;
        }
    }
    tls_cpu = nullptr;
    tls_core = -1;
    // Workers' timers disarmed as they leave; the machine's thread keeps its own armed across frames.
    if (!end && core_timer_at[w]) {
        host_clock.disarm();
        core_timer_at[w] = 0;
    }
}

// The kernel's clock alone interrupts the other five threads each millisecond. A thread on a core of its own turn (core_loop)
// left its chain for each, took it at its next turn and entered again; here it is taken at the guard that stopped it. Anything
// else the ask can be for (its core's other thread rung or due, the slice's or the frame's end, the idle loop, a stop) is the
// turn's: false, the ask and the bell as they were.
bool core::asked_in_place(PPC::core &c) {
    const u32 t = c.regs.pir, w = worker_of(t), o = shares_core(t) ? t ^ 1 : t;
    if (!core_mode || t >= THREADS || tls_core != static_cast<int>(w) || tls_cpu != &c || lock_every_turn || jitter_permille) return false;
    // Taken before it looks at what rang them, as core_loop takes them.
    free_bells[t].rung.exchange(0, std::memory_order_seq_cst);
    (void)PPC::jit::leave_asked(c);
    const u64 now = host_clock.counter();
    const auto turn = [&] {
        if (wait_ask[t].load(std::memory_order_relaxed) || (wait_look_at[t] && now >= wait_look_at[t])) return true;
        if (c.stopped || std::atomic_ref<bool>(c.suspended).load(std::memory_order_acquire) || pool.quit || !free_running.load(std::memory_order_acquire) ||
            free_hold.load(std::memory_order_acquire))
            return true;
        if ((o != t && free_bells[o].rung.load(std::memory_order_seq_cst)) || (core_slice_end[w] && now >= core_slice_end[w])) return true;
        if (o != t && park_until[o] && now >= park_until[o]) return true;
        if (const u64 due = o != t ? dec_counter(threads[o]) : ~0ull; due != ~0ull && now >= due) return true;
        if (!w && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= free_end.load(std::memory_order_acquire)) return true;
        return idle_parking && idle_top_of(c.regs.pc);
    };
    if (turn()) {
        free_bells[t].rung.store(1, std::memory_order_seq_cst);
        PPC::jit::ask_leave(c);
        return false;
    }
    if (dec_local) c.check_live_dec();
    const u32 version = iic.version[t].load(std::memory_order_acquire);
    take_external(c, true);
    iic_seen[t] = version;
    iic_none[t] = iic.deliverable(t) == IIC::VECTOR_NONE;
    if (dec_local && arm_running) arm_dec(c, core_timer_at[w] && now >= core_timer_at[w]);
    ++asked_taken;
    return !c.stopped;
}

void core::core_hold(u32 w) {
    const auto [a, b] = turns_of(w);
    held_threads.fetch_or((a != b ? 3u : 1u) << a, std::memory_order_acq_rel);
    free_where[a].store(12, std::memory_order_relaxed);
    free_where[b].store(12, std::memory_order_relaxed);
    // Its timer disarmed (the decrementers count time base ticks, which stand still with the machine): armed again at the
    // next turn (free_turn's arm_dec).
    if (core_timer_at[w]) {
        host_clock.disarm();
        core_timer_at[w] = 0;
    }
    // Asleep as core_wait sleeps, so end_hold's ring (free_wake) wakes it; the bells left for the turns after.
    free_bell &ba = free_bells[a], &bb = free_bells[b];
    ba.sleeping.store(1, std::memory_order_seq_cst);
    bb.sleeping.store(1, std::memory_order_seq_cst);
    while (free_hold.load(std::memory_order_seq_cst) && free_running.load(std::memory_order_acquire) && !pool.quit)
        g_cpu_workers.sleep(g_cpu_workers.host);
    ba.sleeping.store(0, std::memory_order_seq_cst);
    bb.sleeping.store(0, std::memory_order_seq_cst);
}

void core::core_wait(u32 w, u64 until) {
    const auto [a, b] = turns_of(w);
    free_bell &ba = free_bells[a], &bb = free_bells[b];
    // A ring of either since they were last looked at: they look again first. The bells stay as they are, for each one's turn to
    // take (core_loop): cleared here, the second thread's was lost to the first one's turn, which then had no end, and where the
    // first spun for the second (the kernel's rendezvous) both stood until its decrementer ran out, 43 s later (one boot in
    // eight of a game's, 2026-12-22).
    if (ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst)) return;
    for (u32 t = a; t <= b; ++t) {
        if (const u64 d = dec_counter(threads[t]); d != ~0ull && (!until || d < until)) until = d;
        if (park_until[t] && (!until || park_until[t] < until)) until = park_until[t];
    }
    const auto done = [&] {
        return ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst) || !free_running.load(std::memory_order_acquire) ||
               pool.quit || (until && host_clock.counter() >= until) || ci.work_waiting() ||
               (!helper_thread && work.waiting.load(std::memory_order_acquire));
    };
    if (until && until != core_timer_at[w]) {
        host_clock.arm(until);
        core_timer_at[w] = until;
    }
    // A wait that ends with a yield's park (XBOX360_YIELD_NOW_US, XBOX360_YIELD_US), before either decrementer, may end
    // late: the host's sleep then takes the whole wait on its timer. A precise sleep on HVF ends its timer 60 us early
    // and spins the rest out, a quarter of a 200 us park and more; the park's end is no deadline of the game's.
    // XBOX360_YIELD_LAX=0: precise, as before.
    // So does one that ends with any other park's look or limit (the poll park's and the waiting loop's look at their
    // bytes every 100 us, the GPU wait's limit): none is a deadline of the game's either, and a look every 100 us with
    // 60 us of each spun left such a park mostly spinning (Ridge Racer 6 1.36 -> 0.75 cores, Call of Duty 2 1.42 ->
    // 1.01, Mirror's Edge 1.20 -> 0.97, the same rates). XBOX360_PARK_LAX=0: those precise, as before.
    bool lax = false;
    if (until && (yield_lax || park_lax) && g_cpu_workers.lax_sleep) {
        const u32 timed = yield_parked.load(std::memory_order_relaxed);
        for (u32 t = a; t <= b; ++t) lax = lax || (park_until[t] == until && ((timed >> t) & 1 ? yield_lax : park_lax));
        for (u32 t = a; t <= b; ++t) lax = lax && dec_counter(threads[t]) > until;
    }
    ba.sleeping.store(1, std::memory_order_seq_cst);
    bb.sleeping.store(1, std::memory_order_seq_cst);
    late_slept[a].store(host_clock.counter(), std::memory_order_relaxed);
    late_slept[b].store(host_clock.counter(), std::memory_order_relaxed);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, true);
    while (!done()) g_cpu_workers.sleep(g_cpu_workers.host);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, false);
    // Before either's bell is looked at again (core_loop): a ringer that still saw them asleep only wakes.
    ba.sleeping.store(0, std::memory_order_seq_cst);
    bb.sleeping.store(0, std::memory_order_seq_cst);
}

void core::core_arm(u32 w, bool fired) {
    const auto [a, b] = turns_of(w);
    u64 at = std::min(dec_counter(threads[a]), dec_counter(threads[b]));
    if (core_slice_end[w]) at = std::min(at, core_slice_end[w]);
    // The next look at whether a thread only waits (wait_look_at) is the running thread's alone: the other's is taken at its own
    // turn, and one in the idle loop, stopped or suspended takes none. Counted for both, a look past due set the timer in the
    // past again at every guard, and the running thread got nowhere (Call of Duty 2: 106 million of 109 million settings, no
    // picture from frame 2,900 on).
    for (u32 t = a; t <= b; ++t) {
        if (park_until[t]) at = std::min(at, park_until[t]);
        else if (wait_look_at[t] && tls_cpu == &threads[t]) at = std::min(at, wait_look_at[t]);
    }
    if (at == ~0ull || (at == core_timer_at[w] && !fired)) return;
    host_clock.arm(at);
    core_timer_at[w] = at;
}

void core::note_event() {
    park_events.fetch_add(1, std::memory_order_seq_cst);
    // Each parked thread rung once: the first event ends its park.
    if (parked.load(std::memory_order_seq_cst))
        for (u32 m = parked.exchange(0, std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
}

u64 core::slept(u32 t, u64 ticks) {
    slept_in_run[t] += ticks;
    return PPC::jit::cycle_tally ? mc_per_tick.floor(ticks) : 0;
}

u64 core::park(u32 t) {
    // An event since this thread last looked: it looks again first (the wait's checks follow).
    const u64 seen = park_events.load(std::memory_order_seq_cst);
    if (seen != park_seen[t]) {
        park_seen[t] = seen;
        ++park_quick[t];
        return 0;
    }
    const u64 from = host_clock.counter();
    if (core_mode) {
        // Three cores: the chain leaves at its next block entry and the thread's turns pass it by
        // (free_turn) until an event or the limit, its core's host thread running the other thread
        // meanwhile; the time is credited as idle (the cycle tally), not here.
        park_began[t] = from;
        park_until[t] = from + park_most;
        parked.fetch_or(1u << t, std::memory_order_seq_cst);
        ci.leave_soon();
        return 0;
    }
    if (PPC::jit::cycle_tally) smt_mark(t, false, from);
    parked.fetch_or(1u << t, std::memory_order_seq_cst);
    if (park_events.load(std::memory_order_seq_cst) == seen) free_wait(t, from + park_most);
    parked.fetch_and(~(1u << t), std::memory_order_seq_cst);
    const u64 to = host_clock.counter();
    if (PPC::jit::cycle_tally) smt_mark(t, true, to);
    park_seen[t] = park_events.load(std::memory_order_seq_cst);
    ++park_sleeps[t];
    park_ticks[t] += to - from;
    if (park_seen[t] == seen) ++park_timeouts[t];
    // The sleep may have taken a ring meant for an interrupt, or ended for the thread's decrementer or a
    // compile queued for it: the chain leaves at its next block entry, and the thread's turn looks.
    ci.leave_soon();
    return slept(t, to - from);
}

void core::scan_code_page(u32 page) {
    const u64 base = u64{page} << 12;
    if (!ram || base + 0x1000 > RAM_SIZE) return;
    if (!title_fixes.empty()) apply_title_fixes(page);
    if (static const char *off = test_env("XBOX360_BARRIERS"); core_mode && !(off && *off == '0'))
        for (u64 at = base; at < base + 0x1000; at += 4) {
            u32 loop = 0;
            if ((ram[at] & 0xfc) != 0xf8 || !spin_barrier_clear_at(ram, at, RAM_SIZE, loop)) continue;
            const auto word = [&](u64 a) { return u32{ram[a]} << 24 | u32{ram[a + 1]} << 16 | u32{ram[a + 2]} << 8 | ram[a + 3]; };
            const spin_barrier found{word(at), word(at - 20), word(at - 16), loop};
            const std::lock_guard held(barrier_lock);
            u32 n = 0;
            const u32 count = barrier_count.load(std::memory_order_relaxed);
            while (n < count && std::memcmp(&barriers[n], &found, sizeof found)) ++n;
            if (n == barriers.size()) continue;
            if (n == count) barriers[n] = found, barrier_count.store(count + 1, std::memory_order_release);
            const u32 w = PPC::HOST_CALL | (BARRIER_CALL_BASE + n);
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
            std::fprintf(stderr, "[xbox360] a spin barrier at physical %08llx lets a core's other thread out as it is cleared (XBOX360_BARRIERS)\n",
                         static_cast<unsigned long long>(at));
            report_unmodelled("xbox360 threads", "a core's two threads take turns on one host thread: a spin barrier's clearing store has the other "
                                                 "thread read its 0 at once (found by pattern, spin_barrier_clear_at)");
        }
    if (!park_most) return;
    for (u64 at = base; at < base + 0x1000; at += 4) {
        if (ram[at] != 0x7c || ram[at + 1] != 0x42 || ram[at + 2] != 0x13 || ram[at + 3] != 0x78) continue;
        if (!d3d_gpu_wait_at(ram, at, RAM_SIZE)) continue;
        const u32 w = native_call_word(native_call::gpu_wait_park);
        for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
        if (park_sites.fetch_add(1, std::memory_order_relaxed) < 8)
            std::fprintf(stderr, "[xbox360] D3D's wait for the GPU at physical %08llx parks its thread until an event (XBOX360_PARK_US)\n",
                         static_cast<unsigned long long>(at));
        report_unmodelled("xbox360 D3D", "D3D's wait for the GPU parks its thread until an event (an interrupt, an end of interrupt, a GPU write the "
                                         "CPU can see) or the park's limit, in place of its polite spin (found by pattern, d3d_gpu_wait_at)");
    }
}

u64 core::poll_word(u32 t) const {
    const u8 *p = ram + poll_physical[t];
    u64 v = 0;
    for (u32 k = 0; k < poll_bytes[t]; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
    return v;
}

// A word another thread polls had a store-conditional: its parked threads wake (the address as the
// reservation holds it; the word's doubleword).
void core::poll_store_wake(u64 ea) {
    const u64 key = ea & ~7ull;
    u32 at = ~0u; // the doubleword in RAM, found where a waiting loop's filter passes it
    for (u32 m = poll_parked.load(std::memory_order_acquire); m; m &= m - 1) {
        const u32 t = static_cast<u32>(std::countr_zero(m));
        if (t < THREADS && ((wait_parked.load(std::memory_order_acquire) >> t) & 1)) {
            // A waiting loop's (wait_begin). Its words by their places in their pages first (the reservation's address is not
            // the physical one), then, for the few that pass, by where they are in RAM.
            if (!(wait_lines[t].load(std::memory_order_acquire) & wait_loop::line_bit(ea))) continue;
            if (at == ~0u) {
                const translation tr = tls_cpu ? translate(ea, access::read) : translation{translation::kind::fault};
                at = tr.what == translation::kind::ram ? static_cast<u32>(tr.physical >> 3) : ~0u - 1;
            }
            const u32 count = std::min<u32>(wait_key_count[t].load(std::memory_order_relaxed), wait_loop::MOST_WORDS);
            for (u32 n = 0; n < count; ++n)
                if (wait_keys[t][n].load(std::memory_order_relaxed) == at) {
                    wait_touched.fetch_or(1u << t, std::memory_order_seq_cst);
                    free_wake(t);
                    break;
                }
            continue;
        }
        if (t < THREADS && poll_watch[t].load(std::memory_order_acquire) == key) {
            poll_store_wakes.fetch_add(1, std::memory_order_relaxed);
            free_wake(t);
        }
    }
}

bool core::wait_holds(u32 t) const {
    const wait_loop &w = wait_loops[t];
    if (!w.holds(ram)) return false;
    // A page a resolve is kept for on the GPU since: RAM is behind it, and the loop's own load brings it in.
    if (kept_count.load(std::memory_order_acquire))
        for (u32 n = 0; n < w.count; ++n)
            if (kept_page(w.words[n].physical)) return false;
    return true;
}

void core::park_drop(u32 t) {
    const u32 bit = 1u << t;
    parked.fetch_and(~bit, std::memory_order_seq_cst);
    if (wait_parked.fetch_and(~bit, std::memory_order_seq_cst) & bit) poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
    else if (poll_parked.fetch_and(~bit, std::memory_order_seq_cst) & bit) poll_watch[t].store(~0ull, std::memory_order_relaxed);
    yield_parked.fetch_and(~bit, std::memory_order_seq_cst);
    park_until[t] = take_wait[t] = 0;
    park_seen[t] = park_events.load(std::memory_order_seq_cst);
}

// Thread c, between its chunks or in its loop's own call: looked at, and parked where it can only wait (false: it runs on).
bool core::wait_park(PPC::core &c, u64 now, u32 most) {
    const u32 t = c.regs.pir;
    // The kernel's idle loop is idle_parked's: parked there until an interrupt, with no looks at its byte, and known by its
    // words, which a call over one would spoil.
    if (idle_parking && idle_top_of(c.regs.pc)) return false;
    wait_loop &w = wait_loops[t];
    ++wait_looks[t];
    const wait_loop::memory where{this, ram,
                                  [](void *self, u64 ea, bool write, bool fetch, u32 &physical) {
                                      auto &m = *static_cast<core *>(self);
                                      const translation at = m.translate(ea, write ? access::write : fetch ? access::fetch : access::read);
                                      if (at.what != translation::kind::ram || at.page_bytes < 0x1000 || (at.physical & 0xfff) || at.physical + 0x1000 > RAM_SIZE)
                                          return false;
                                      if (write && !at.writable) return false;
                                      physical = static_cast<u32>(at.physical);
                                      return !m.kept_page(physical); // (its bytes still the GPU's)
                                  },
                                  [](void *self, u32 word, u32 &number) -> u32 {
                                      auto &m = *static_cast<core *>(self);
                                      const u32 n = (word & 0x03ffffffu) - WAIT_CALL_BASE;
                                      if (n >= m.wait_site_count.load(std::memory_order_acquire) || m.wait_sites[n].retired.load(std::memory_order_relaxed)) return 0;
                                      number = n;
                                      return m.wait_sites[n].displaced;
                                  }};
    if (!w.look(c, where, most)) {
        const std::lock_guard held(wait_lock);
        if (wait_refusals.size() < 256 || wait_refusals.contains(w.refused_op)) ++wait_refusals[w.refused_op];
        return false;
    }
    // The watch up first, then the bytes looked at once more: a store from here on rings the thread or is seen.
    const u32 bit = 1u << t;
    for (u32 n = 0; n < w.count; ++n) wait_keys[t][n].store(w.words[n].physical >> 3, std::memory_order_relaxed);
    wait_key_count[t].store(w.count, std::memory_order_relaxed);
    wait_lines[t].store(w.lines, std::memory_order_seq_cst);
    wait_touched.fetch_and(~bit, std::memory_order_seq_cst);
    wait_parked.fetch_or(bit, std::memory_order_seq_cst);
    poll_parked.fetch_or(bit, std::memory_order_seq_cst); // (native code's store-conditionals look at this one)
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!wait_holds(t)) {
        poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
        wait_parked.fetch_and(~bit, std::memory_order_seq_cst);
        return false;
    }
    if (w.sited) {
        wait_site &s = wait_sites[w.sited - 1];
        if (w.steps > s.steps.load(std::memory_order_relaxed)) s.steps.store(w.steps, std::memory_order_relaxed);
    }
    wait_at_site[t] = w.sited ? w.sited : w.site.found ? wait_site_install(w) : 0;
    wait_pc[t] = c.regs.pc;
    wait_tries[t] = 0;
    wait_look_at[t] = 0;
    wait_parked_at[t].store(now, std::memory_order_relaxed);
    park_began[t] = now;
    poll_limit[t] = now + poll_most;
    park_until[t] = std::min(poll_limit[t], now + poll_check);
    if (PPC::jit::cycle_tally && !tally_idle_since[t]) {
        std::atomic_ref<u64>(tally_idle_since[t]).store(now, std::memory_order_release);
        if (smt_running[t]) smt_mark(t, false, now);
    }
    return true;
}

// The park's host call put over the place a look found on its loop (wait_loop::site). False where it cannot be: every number
// used, the place taken out before, or its word no longer the one the look read.
u32 core::wait_site_install(const wait_loop &w) {
    const std::lock_guard held(wait_lock);
    u32 n = 0;
    const u32 count = wait_site_count.load(std::memory_order_relaxed);
    while (n < count && wait_sites[n].ea != w.site.ea) ++n;
    if (n == WAIT_SITES || (n < count && wait_sites[n].retired.load(std::memory_order_relaxed)) || idle_top_of(w.site.ea)) return 0;
    u8 *p = ram + w.site.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) != w.site.op) return 0;
    wait_site &s = wait_sites[n];
    s.ea = w.site.ea;
    s.physical = w.site.physical;
    s.displaced = w.site.op;
    s.steps.store(w.steps, std::memory_order_relaxed);
    // Known before any thread can meet the word.
    if (n == count) wait_site_count.store(count + 1, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(PPC::HOST_CALL | (WAIT_CALL_BASE + n)), __ATOMIC_RELEASE);
    ci.invalidate_word(static_cast<u32>(w.site.physical));
    char text[64];
    PPC::disassemble(s.displaced, s.ea, text, sizeof text);
    if (n < 24)
        std::fprintf(stderr, "[xbox360] waiting loop %u: the loop through %08llx (a round of %u instructions) parks its thread at %08llx (%s) while it only waits\n",
                     n, static_cast<unsigned long long>(w.at), w.steps, static_cast<unsigned long long>(s.ea), text);
    report_unmodelled("xbox360 waiting loop", "a loop that leaves its registers and memory as they were parks its thread until a byte it read or stored "
                                              "differs or an interrupt comes (found by running a round aside; a host call over one instruction: XBOX360_WAIT_LOOPS)");
    return n + 1;
}

void core::wait_site_retire(u32 n) {
    const std::lock_guard held(wait_lock);
    wait_site &s = wait_sites[n];
    if (s.retired.exchange(true, std::memory_order_acq_rel)) return;
    u8 *p = ram + s.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) == (PPC::HOST_CALL | (WAIT_CALL_BASE + n))) {
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(s.displaced), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(s.physical));
    }
    std::fprintf(stderr, "[xbox360] waiting loop %u at %08llx taken out: met %llu times, parked %llu times, %.0f ms\n", n, static_cast<unsigned long long>(s.ea),
                 static_cast<unsigned long long>(s.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(s.parks.load(std::memory_order_relaxed)),
                 static_cast<double>(s.ticks.load(std::memory_order_relaxed)) * 1e3 / static_cast<double>(host_clock.counter_hz));
}

// A waiting loop's own call: the instruction it displaced, then the look; a thread that only waits stops here, at the call
// (met again as it goes on: the instruction once more, to the same effect, and the next look).
bool core::wait_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= wait_site_count.load(std::memory_order_acquire)) return false;
    wait_site &s = wait_sites[n];
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 t = c.regs.pir;
    if (!wait_loops_on || s.retired.load(std::memory_order_relaxed) || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || t >= THREADS ||
        c.regs.pc != c.next_address(s.ea + 4))
        return true;
    // Parked already, and here again before its chain left (the interpreter's): no second look.
    if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) {
        c.regs.pc = s.ea;
        ci.leave_soon();
        return true;
    }
    if (const u64 hits = s.hits.fetch_add(1, std::memory_order_relaxed) + 1; !(hits & 0xffff)) {
        // Under 2 us parked a meeting (131 ms over the 65,536): the call costs about what it saves.
        const u64 ticks = s.ticks.load(std::memory_order_relaxed);
        if (ticks - s.ticks_then.exchange(ticks, std::memory_order_relaxed) < host_clock.counter_hz * 0x10000 / 500'000) {
            wait_site_retire(n);
            return true;
        }
    }
    const u64 now = host_clock.counter();
    if (now < wait_quiet_until[t]) return true;
    if (!wait_park(c, now, 4 * s.steps.load(std::memory_order_relaxed) + 64)) {
        wait_quiet_until[t] = now + ((host_clock.counter_hz / 40'000) << wait_quiet_shift[t]);
        wait_quiet_shift[t] = static_cast<u8>(std::min<u32>(wait_quiet_shift[t] + 1u, 6u));
        return true;
    }
    wait_quiet_shift[t] = 0;
    s.parks.fetch_add(1, std::memory_order_relaxed);
    wait_at_site[t] = n + 1;
    wait_pc[t] = c.regs.pc = s.ea;
    ci.leave_soon();
    return true;
}

// Thread c, at its turn with no interrupt to take: parked if where it stands is a loop it can only wait in.
bool core::wait_begin(PPC::core &c) {
    const u32 t = c.regs.pir;
    const u64 now = host_clock.counter();
    // Asked (wait_round): its interrupts land in one place. The one that brought the question is most likely being handled
    // now, so the looks begin a little later (40, 120, 280, 600 and 1240 us).
    if (wait_ask[t].exchange(0, std::memory_order_relaxed) && !wait_look_at[t]) {
        wait_from_ask[t] = true;
        wait_look_soon(t, now, 5, 40);
    }
    if (!wait_look_at[t] || now < wait_look_at[t]) return false;
    wait_look_at[t] = 0;
    if (wait_park(c, now, wait_loop::MOST_STEPS)) {
        if (wait_from_ask[t]) wait_nots[t][(wait_asked_for[t].load(std::memory_order_relaxed) >> 2) & 31].shift.store(0, std::memory_order_relaxed);
        return true;
    }
    if (wait_tries[t] > 1) {
        --wait_tries[t];
        wait_delay[t] *= 2;
        wait_look_at[t] = now + wait_delay[t];
        return false;
    }
    wait_tries[t] = 0;
    if (!wait_from_ask[t]) return false;
    // Asked, and never found in such a loop: its address left alone 4 ms, then twice as long each time, a quarter of a second
    // at most.
    const u64 pc = wait_asked_for[t].load(std::memory_order_relaxed);
    wait_not &no = wait_nots[t][(pc >> 2) & 31];
    const u32 shift = no.pc.load(std::memory_order_relaxed) == pc ? std::min(no.shift.load(std::memory_order_relaxed) + 1, 6u) : 0;
    no.pc.store(pc, std::memory_order_relaxed);
    no.shift.store(shift, std::memory_order_relaxed);
    no.until.store(now + ((host_clock.counter_hz / 250) << shift), std::memory_order_release);
    return false;
}

// The threads whose interrupts keep landing on the same few addresses, asked to look whether they only wait (the timeline's
// thread, once a millisecond: the kernel's clock interrupts every thread about that often).
void core::wait_round() {
    if (!wait_loops_on || !free_running.load(std::memory_order_acquire)) return;
    const u64 now = host_clock.counter();
    if (now < wait_round_at) return;
    wait_round_at = now + host_clock.counter_hz / 1000;
    for (u32 t = 0; t < THREADS; ++t) {
        wait_sample &s = wait_samples[t];
        u64 taken = 0;
        for (const auto &n : irq_taken[t]) taken += n.load(std::memory_order_relaxed);
        if (taken == s.taken) continue;
        s.taken = taken;
        if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) continue;
        // Parked in the last 4 ms: its loop's own call or its timed looks have it in hand.
        if (const u64 at = wait_parked_at[t].load(std::memory_order_relaxed); at && now - at < host_clock.counter_hz / 250) continue;
        const u64 pc = std::atomic_ref<u64>(threads[t].regs.srr0).load(std::memory_order_relaxed);
        if (idle_parking && idle_top_of(pc)) continue;
        const bool again = std::find(s.pcs.begin(), s.pcs.end(), pc) != s.pcs.end();
        s.pcs[s.next++ % s.pcs.size()] = pc;
        if (!again) continue;
        const wait_not &no = wait_nots[t][(pc >> 2) & 31];
        if (no.pc.load(std::memory_order_relaxed) == pc && now < no.until.load(std::memory_order_acquire)) continue;
        wait_asked_for[t].store(pc, std::memory_order_relaxed);
        wait_ask[t].store(1, std::memory_order_relaxed);
        free_wake(t);
    }
}

// The GPU wrote memory the CPU can see (a fence, its read pointer): the threads waiting in a loop look at their bytes.
void core::wait_gpu_wrote() {
    for (u32 m = wait_parked.load(std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
}

void core::wait_report() const {
    u64 parks = 0, looks = 0;
    for (u32 t = 0; t < THREADS; ++t) parks += wait_parks[t], looks += wait_looks[t];
    if (!looks) return;
    const double hz = static_cast<double>(host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] waiting loops: %llu looks, %llu parks; by thread", static_cast<unsigned long long>(looks), static_cast<unsigned long long>(parks));
    for (u32 t = 0; t < THREADS; ++t)
        std::fprintf(stderr, " t%u %.1f s (%llu parks, %llu looks)", t, static_cast<double>(wait_ticks[t]) / hz, static_cast<unsigned long long>(wait_parks[t]),
                     static_cast<unsigned long long>(wait_looks[t]));
    std::fprintf(stderr, "\n");
    std::vector<std::pair<u64, wait_count>> loops(wait_counts.begin(), wait_counts.end());
    std::sort(loops.begin(), loops.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    for (size_t n = 0; n < std::min<size_t>(loops.size(), 12); ++n) {
        const auto &[at, k] = loops[n];
        std::fprintf(stderr, "[xbox360]   loop %08llx: %llu parks, %.1f s, longest %.0f us; ended by a change %llu, an interrupt %llu, the limit %llu, else %llu\n",
                     static_cast<unsigned long long>(at), static_cast<unsigned long long>(k.parks), static_cast<double>(k.ticks) / hz, static_cast<double>(k.longest) * 1e6 / hz,
                     static_cast<unsigned long long>(k.changed), static_cast<unsigned long long>(k.interrupted), static_cast<unsigned long long>(k.limit),
                     static_cast<unsigned long long>(k.other));
    }
    for (u32 n = 0; n < wait_site_count.load(std::memory_order_relaxed); ++n) {
        const wait_site &k = wait_sites[n];
        std::fprintf(stderr, "[xbox360]   its own call %u at %08llx: met %llu times, parked %llu times, %.1f s%s\n", n, static_cast<unsigned long long>(k.ea),
                     static_cast<unsigned long long>(k.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(k.parks.load(std::memory_order_relaxed)),
                     static_cast<double>(k.ticks.load(std::memory_order_relaxed)) / hz, k.retired.load(std::memory_order_relaxed) ? ", taken out" : "");
    }
    std::vector<std::pair<u32, u64>> refused(wait_refusals.begin(), wait_refusals.end());
    std::sort(refused.begin(), refused.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[xbox360]   looks that found none, by the instruction that says so:");
    for (size_t n = 0; n < std::min<size_t>(refused.size(), 10); ++n) {
        char text[64] = "did not come round";
        if (refused[n].first) PPC::disassemble(refused[n].first, 0, text, sizeof text);
        std::fprintf(stderr, " %s%s %llu", n ? "; " : "", text, static_cast<unsigned long long>(refused[n].second));
    }
    std::fprintf(stderr, "\n");
}

namespace {
// Whether the words round a return address are a polling loop's: the call (bl) before it; at it a load
// (lwz, lbz, lhz, ld) from a base register; then a compare of the loaded register (cmpw/cmplw, cmpd/cmpld,
// cmpwi/cmplwi) and a conditional branch on that compare's field, no CTR, back to before the call, within
// 256 instructions: `while (*p > n) { ...; Sleep(0); }`.
bool poll_loop_words(u32 call, u32 load, u32 compare, u32 branch, u64 ra) {
    if ((call >> 26) != 18 || (call & 3) != 1) return false;
    const u32 lop = load >> 26;
    if (!(lop == 32 || lop == 34 || lop == 40 || (lop == 58 && (load & 3) == 0))) return false;
    const u32 rt = (load >> 21) & 31, rb = (load >> 16) & 31;
    if (!rb || rb == rt) return false;
    const u32 cop = compare >> 26;
    if (cop == 31) {
        const u32 xo = (compare >> 1) & 0x3ff;
        if ((xo != 0 && xo != 32) || (compare & 1)) return false;
    } else if (cop != 10 && cop != 11) {
        return false;
    }
    if (((compare >> 16) & 31) != rt || ((compare >> 22) & 1)) return false;
    const u32 crf = (compare >> 23) & 7;
    if ((branch >> 26) != 16 || (branch & 3) != 0) return false;
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    if (!(bo & 4) || (bo & 16) || (bi >> 2) != crf) return false;
    const i64 bd = static_cast<i16>(branch & 0xfffc);
    const u64 target = ra + 8 + static_cast<u64>(bd);
    return bd < 0 && target < ra - 4 && ra + 8 - target <= 1024;
}

// Whether the loop goes round again with the registers as they are: the compare's field as the compare
// sets it, the branch's condition on it.
bool poll_goes_round(const PPC::core &c, u32 compare, u32 branch) {
    const u32 op = compare >> 26, ra = (compare >> 16) & 31;
    const bool wide = (compare >> 21) & 1;
    u64 a = c.regs.gpr[ra], b;
    bool sign;
    if (op == 31) {
        b = c.regs.gpr[(compare >> 11) & 31];
        sign = ((compare >> 1) & 0x3ff) == 0;
    } else if (op == 11) {
        b = static_cast<u64>(static_cast<i64>(static_cast<i16>(compare & 0xffff)));
        sign = true;
    } else {
        b = compare & 0xffff;
        sign = false;
    }
    if (!wide) {
        a = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(a))) : static_cast<u32>(a);
        b = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(b))) : static_cast<u32>(b);
    }
    const bool lt = sign ? static_cast<i64>(a) < static_cast<i64>(b) : a < b;
    const bool gt = sign ? static_cast<i64>(a) > static_cast<i64>(b) : a > b;
    const u32 field = (lt ? 8u : 0u) | (gt ? 4u : 0u) | (a == b ? 2u : 0u) | ((c.regs.xer >> 31) & 1u);
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    return ((field >> (3 - (bi & 3))) & 1) == ((bo >> 3) & 1);
}

u32 poll_load_bytes(u32 load) {
    switch (load >> 26) {
    case 34: return 1;
    case 40: return 2;
    case 58: return 8;
    default: return 4;
    }
}
} // namespace

// Whether the 17559 kernel has another thread to run on this hardware thread's processor now: one standing as its next,
// or one ready at the running thread's priority, which NtYieldExecution or a zero-length delay switches to. The
// processor's block is r13; its queues' block at +0x100: +0 the running thread, +4 the next, +0x60 the priorities with
// ready threads; a thread's priority its byte at +0x70. Anything unreadable counts as a taker (no park).
bool core::yield_has_taker(const PPC::core &c) {
    if (!ram) return true;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea & ~3ull, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        const u8 *p = ram + t.physical;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    const u64 queues = static_cast<u32>(c.regs.gpr[13]) + 0x100;
    u32 running = 0, next = 0, ready = 0, at_priority = 0;
    if (!word(queues, running) || !word(queues + 4, next) || !word(queues + 0x60, ready) || !running) return true;
    if (next) return true;
    if (!word(running + 0x70, at_priority)) return true;
    const u32 priority = (at_priority >> (8 * (3 - ((running + 0x70) & 3)))) & 0xff;
    return priority >= 32 || ((ready >> priority) & 1);
}

// At a zero-length yield (KeDelayExecutionThread's host call): the return addresses on the back chain
// (the yield's caller, and five frames above), each in the title's image looked at once; one that is a
// polling loop's (poll_loop_words) gets the poll park's host call over its load.
void core::poll_find(PPC::core &c) {
    if (!ram) return;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::array<u64, 6> returns{};
    u32 count = 0;
    returns[count++] = static_cast<u32>(c.regs.lr);
    u64 frame = static_cast<u32>(c.regs.gpr[1]);
    while (count < returns.size()) {
        u32 caller = 0, saved = 0;
        if (!word(frame, caller) || !caller || caller <= frame || caller - frame > 0x10000 || !word(caller - 8, saved)) break;
        returns[count++] = saved;
        frame = caller;
    }
    for (u32 i = 0; i < count; ++i) {
        const u64 ra = returns[i];
        if (ra < 0x82000000ull || ra >= 0xa0000000ull || (ra & 3)) continue; // the title's image only
        {
            const std::lock_guard held(poll_lock);
            if (std::find(poll_looked.begin(), poll_looked.end(), ra) != poll_looked.end()) continue;
            if (poll_looked.size() >= 4096) return;
            poll_looked.push_back(ra);
        }
        u32 w[4];
        bool read = true;
        for (u32 k = 0; k < 4 && read; ++k) read = word(ra - 4 + 4 * k, w[k]);
        if (!read || !poll_loop_words(w[0], w[1], w[2], w[3], ra)) continue;
        const translation t = translate(ra, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        const u32 n = poll_count.load(std::memory_order_relaxed);
        if (n >= POLL_SITES) return;
        // Pure: no call (bl, bcl, bclrl, bcctrl) from the loop's head to the yield's call.
        const i64 bd = static_cast<i16>(w[3] & 0xfffc);
        const u64 head = ra + 8 + static_cast<u64>(bd);
        bool pure = true;
        for (u64 at = head; at < ra - 4 && pure; at += 4) {
            u32 x = 0;
            if (!word(at, x)) { pure = false; break; }
            const u32 op = x >> 26;
            if ((op == 18 || op == 16) && (x & 1)) pure = false;
            if (op == 19 && (x & 1) && (((x >> 1) & 0x3ff) == 16 || ((x >> 1) & 0x3ff) == 528)) pure = false;
        }
        poll_site &site = poll_sites[n];
        site.ea = ra;
        site.displaced = w[1];
        site.compare = w[2];
        site.branch = w[3];
        site.pure = pure;
        poll_count.store(n + 1, std::memory_order_release);
        const u32 call = PPC::HOST_CALL | (POLL_CALL_BASE + n);
        __atomic_store_n(reinterpret_cast<u32 *>(ram + t.physical), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        char load[64], compare[64], branch[64];
        PPC::disassemble(w[1], ra, load, sizeof load);
        PPC::disassemble(w[2], ra + 4, compare, sizeof compare);
        PPC::disassemble(w[3], ra + 8, branch, sizeof branch);
        std::fprintf(stderr, "[xbox360] poll park %u: the loop at %08llx (%s; %s; %s), %s, after a yield %u frames up, parks until its word changes\n",
                     n, static_cast<unsigned long long>(ra), load, compare, branch, pure ? "nothing else called in it" : "other calls in it", i);
        report_unmodelled("xbox360 poll park", "a polling loop after a yield parks its thread until a store to its word, an event or a change "
                                               "of the word (found by its yield, a host call over its load: XBOX360_POLL_PARK)");
    }
}

// The poll park's host call over site `n`'s load: the load as the loop's own; then, straight after this
// thread's zero-length yield on the same stack, where the loop would go round again, the thread parks
// until the word has a store-conditional, an event comes, the word changes or the limit; the load again.
bool core::poll_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= poll_count.load(std::memory_order_acquire)) return false;
    const poll_site &s = poll_sites[n];
    if (PPC::native_host_call) {
        // From native code: where the displaced load would raise a storage exception (a page not mapped yet), it is
        // not run here (the throw cannot pass native code: Mass Effect 2's abort at frame ~5,300); the interpreter
        // runs the call again and takes the exception.
        const u32 base = (s.displaced >> 16) & 31;
        const i64 disp = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
        if (translate(c.next_address((base ? c.regs.gpr[base] : 0) + static_cast<u64>(disp)), access::read).what == translation::kind::fault)
            return false;
    }
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 th = c.regs.pir;
    if (!poll_park || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || th >= THREADS || c.regs.pc != s.ea + 4)
        return true;
    const u64 now = host_clock.counter();
    const u64 sp = c.regs.gpr[1];
    const bool after_yield = poll_yield_at[th] && now - poll_yield_at[th] < poll_recent && sp > poll_yield_sp[th] &&
                             sp - poll_yield_sp[th] < 0x4000;
    poll_yield_at[th] = 0;
    if (!after_yield || !poll_goes_round(c, s.compare, s.branch)) return true;
    const u32 bytes = poll_load_bytes(s.displaced);
    const u32 rb = (s.displaced >> 16) & 31;
    const i64 d = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
    const u64 ea = c.next_address(c.regs.gpr[rb] + static_cast<u64>(d));
    const translation t = translate(ea, access::read);
    if (t.what != translation::kind::ram || t.physical + bytes > RAM_SIZE || (t.physical & (bytes - 1))) return true;
    const u8 *p = ram + t.physical;
    const auto value = [&] {
        u64 v = 0;
        for (u32 k = 0; k < bytes; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
        return v;
    };
    const u64 seen = park_events.load(std::memory_order_seq_cst);
    const u32 bit = 1u << th;
    if (core_mode) {
        // Three cores: no sleep here (its core's other thread runs on this host thread). The thread's turns pass it by (free_turn)
        // until the word changes (a store-conditional to it wakes it at once; anything else is seen at its next look, every
        // poll_check), an event comes or poll_most passes; then the load runs again, so the loop reads the word as it is. Mirror's
        // Edge's main thread, waiting on its workers' job counter through Sleep(0), had kept a host core busy (the park was six's
        // only: it slept the host thread).
        const u32 rt = (s.displaced >> 21) & 31;
        const u64 loaded = bytes == 8 ? c.regs.gpr[rt] : c.regs.gpr[rt] & ((1ull << (8 * bytes)) - 1);
        poll_physical[th] = t.physical;
        poll_bytes[th] = bytes;
        poll_site_of[th] = n;
        poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
        poll_parked.fetch_or(bit, std::memory_order_seq_cst);
        // Taken after the watch is up (a store-conditional from now on wakes it), and the park only if it is still what the loop
        // read: changed in between, the loop goes on.
        poll_initial[th] = value();
        if (poll_initial[th] != loaded) {
            poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
            poll_watch[th].store(~0ull, std::memory_order_relaxed);
            return true;
        }
        park_seen[th] = seen;
        park_began[th] = now;
        poll_limit[th] = now + poll_most;
        park_until[th] = std::min(poll_limit[th], now + poll_check);
        parked.fetch_or(bit, std::memory_order_seq_cst);
        c.regs.pc = s.ea; // this call again at its next turn: the load, and no park (its yield has been looked at)
        ci.leave_soon();
        cycles = 0;
        return true;
    }
    poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
    if (PPC::jit::cycle_tally) smt_mark(th, false, now);
    parked.fetch_or(bit, std::memory_order_seq_cst);
    poll_parked.fetch_or(bit, std::memory_order_seq_cst);
    const u64 initial = value(), end = now + poll_most;
    const u64 stores_before = poll_store_wakes.load(std::memory_order_relaxed);
    const u64 looping_from = host_clock.counter();
    u64 waits = 0, longest_wait = 0;
    bool changed = false;
    poll_site &site = poll_sites[n];
    for (;;) {
        if (park_events.load(std::memory_order_seq_cst) != seen) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (value() != initial) {
            changed = true;
            (poll_store_wakes.load(std::memory_order_relaxed) != stores_before ? site.by_store : site.by_change).fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 at = host_clock.counter();
        if (at >= end) {
            ++poll_timeouts[th];
            site.by_limit.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        // Its own decrementer due: the interrupt is the thread's to take (inside this call it cannot, and
        // the sleep would end at once, again and again, until the limit).
        if (dec_local && dec_counter(threads[th]) <= at) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 want = std::min(end, at + poll_check);
        const u64 asleep_from = host_clock.counter();
        free_wait(th, want);
        ++waits;
        longest_wait = std::max(longest_wait, host_clock.counter() - asleep_from);
        // A sleep far past its deadline (XBOX360_POLL_LATE=1 reports each, a few): what its timer was.
        if (const u64 woke = host_clock.counter(); woke > want + host_clock.counter_hz / 200) {
            static std::atomic<u32> told{0};
            static const bool tell = test_env("XBOX360_POLL_LATE") != nullptr;
            if (tell && told.fetch_add(1, std::memory_order_relaxed) < 12)
                std::fprintf(stderr, "[xbox360] poll park: thread %u slept %.1f ms past its deadline (asked %.0f us; timer_at %+.1f ms, "
                                     "dec %+.1f ms from the deadline; bell %u, frame %llu)\n",
                             th, static_cast<double>(woke - want) * 1e3 / host_clock.counter_hz,
                             static_cast<double>(want - at) * 1e6 / host_clock.counter_hz,
                             timer_at[th] ? (static_cast<double>(timer_at[th]) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             dec_local ? (static_cast<double>(dec_counter(threads[th])) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             free_bells[th].rung.load(std::memory_order_relaxed), static_cast<unsigned long long>(frames));
        }
    }
    poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
    parked.fetch_and(~bit, std::memory_order_seq_cst);
    poll_watch[th].store(~0ull, std::memory_order_relaxed);
    const u64 to = host_clock.counter();
    if (to - now > host_clock.counter_hz / 200 && test_env("XBOX360_POLL_LATE")) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 12)
            std::fprintf(stderr, "[xbox360] poll park: thread %u parked %.1f ms (%.1f ms before its loop; %llu waits, the longest %.1f ms; frame %llu)\n",
                         th, static_cast<double>(to - now) * 1e3 / host_clock.counter_hz,
                         static_cast<double>(looping_from - now) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(waits),
                         static_cast<double>(longest_wait) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(frames));
    }
    if (PPC::jit::cycle_tally) smt_mark(th, true, to);
    ++poll_parks[th];
    poll_park_ticks[th] += to - now;
    if (changed) ++poll_changed[th];
    site.parks.fetch_add(1, std::memory_order_relaxed);
    site.ticks.fetch_add(to - now, std::memory_order_relaxed);
    if (to - now > site.longest.load(std::memory_order_relaxed)) site.longest.store(to - now, std::memory_order_relaxed);
    // The sleep may have taken a ring meant for an interrupt or the thread's decrementer: the chain
    // leaves at its next block entry, and the thread's turn looks.
    ci.leave_soon();
    // From native code, a page that went while the thread slept (its TLB entry reloaded by another): declined as
    // before the park, the interpreter running the call again to take the exception (Mass Effect 2 at frame ~5,100,
    // 71f4f082e's check having passed before the park).
    if (PPC::native_host_call && translate(ea, access::read).what == translation::kind::fault) return false;
    PPC::decode(s.displaced)->exec(c, s.displaced); // the word as it is now, for the loop's compare
    cycles = slept(th, to - now);
    return true;
}

void core::arm_traps() {
    if (!trap_count) {
        const char *e = test_env("XBOX360_TRAP");
        trap_from = std::strtoull(e, nullptr, 0);
        for (const char *p = std::strchr(e, ','); p && trap_count < TRAPS; p = std::strchr(p + 1, ','))
            trap_sites[trap_count++].ea = std::strtoull(p + 1, nullptr, 16);
    }
    if (frames < trap_from) return;
    PPC::core *was = running;
    if (!tls_cpu) running = &threads[0];
    if (!(cpu().regs.msr & PPC::MSR_IR)) return void(running = was); // (its addresses are RAM's now: another frame's end)
    for (u32 n = 0; n < trap_count; ++n) {
        trap_site &s = trap_sites[n];
        const u32 call = PPC::HOST_CALL | (TRAP_CALL_BASE + n);
        if (s.armed) {
            // Still ours? A load may have written the image over it, or another program's page may be there now.
            const u8 *q = ram + s.physical;
            const translation now = translate(s.ea, access::fetch);
            const bool moved = now.what == translation::kind::ram && now.physical != s.physical;
            if (!moved && (u32{q[0]} << 24 | u32{q[1]} << 16 | u32{q[2]} << 8 | q[3]) == call) continue;
            s.armed = false;
        }
        const translation t = translate(s.ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        u8 *p = ram + t.physical;
        const u32 there = u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
        if (!there) continue;
        s.physical = t.physical;
        if (there == call) {
            s.armed = true;
            continue;
        }
        s.displaced = there;
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        s.armed = true;
        char text[64];
        PPC::disassemble(s.displaced, s.ea, text, sizeof text);
        std::fprintf(stderr, "[xbox360] trap %u armed at %08llx (physical %08llx, displaced: %s) frame %llu\n", n, static_cast<unsigned long long>(s.ea),
                     static_cast<unsigned long long>(t.physical), text, static_cast<unsigned long long>(frames));
    }
    running = was;
}

bool core::run_host_call(PPC::core &c, u32 n, u64 &cycles) {
    if (n >= POLL_CALL_BASE && n < POLL_CALL_BASE + POLL_SITES) return poll_call(c, n - POLL_CALL_BASE, cycles);
    if (n >= WAIT_CALL_BASE && n < WAIT_CALL_BASE + WAIT_SITES) return wait_call(c, n - WAIT_CALL_BASE, cycles);
    if (n >= TRAP_CALL_BASE && n < TRAP_CALL_BASE + TRAPS) {
        trap_site &s = trap_sites[n - TRAP_CALL_BASE];
        cycles = 0;
        // XBOX360_TRAP_IF=rN=value: report only hits where that register holds the value (low 32 bits).
        static const char *cond = test_env("XBOX360_TRAP_IF");
        static const u32 cond_reg = cond && cond[0] == 'r' ? static_cast<u32>(std::strtoul(cond + 1, nullptr, 10)) & 31 : 0;
        static const u32 cond_value = cond && std::strchr(cond, '=') ? static_cast<u32>(std::strtoull(std::strchr(cond, '=') + 1, nullptr, 16)) : 0;
        const bool wanted = !cond || static_cast<u32>(c.regs.gpr[cond_reg]) == cond_value;
        if (wanted && trap_hit_frame == ~0ull) trap_hit_frame = frames;
        // XBOX360_TRAP_HITS=n: each trap's hits reported (64).
        static const u64 most_hits = test_env("XBOX360_TRAP_HITS") ? std::strtoull(test_env("XBOX360_TRAP_HITS"), nullptr, 0) : 64;
        if (wanted && s.hits++ < most_hits) {
            const auto &r = c.regs;
            std::fprintf(stderr, "[xbox360] trap at %08llx: thread %u, lr %08llx, ctr %llx, r3 %llx r4 %llx r5 %llx r6 %llx r7 %llx r8 %llx r11 %llx (frame %llu)\n",
                         static_cast<unsigned long long>(s.ea), static_cast<unsigned>(r.pir), static_cast<unsigned long long>(r.lr),
                         static_cast<unsigned long long>(r.ctr), static_cast<unsigned long long>(r.gpr[3]), static_cast<unsigned long long>(r.gpr[4]),
                         static_cast<unsigned long long>(r.gpr[5]), static_cast<unsigned long long>(r.gpr[6]), static_cast<unsigned long long>(r.gpr[7]),
                         static_cast<unsigned long long>(r.gpr[8]), static_cast<unsigned long long>(r.gpr[11]), static_cast<unsigned long long>(frames));
            print_back_chain(r.gpr[1]);
            // XBOX360_TRAP_DUMP=path: RAM written there at the first hit of any trap (the code that called it resident).
            static bool dumped = false;
            if (const char *path = test_env("XBOX360_TRAP_DUMP"); path && !dumped && ram) {
                dumped = true;
                if (FILE *f = std::fopen(path, "wb")) {
                    const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                    std::fclose(f);
                    std::fprintf(stderr, "[xbox360] trap: RAM written to %s (%zu bytes)\n", path, written);
                }
            }
        }
        // XBOX360_TRAP_HOLD_US=n: the thread held there n us at each reported hit (a race between threads opened wide).
        static const u64 hold = test_env("XBOX360_TRAP_HOLD_US") ? std::strtoull(test_env("XBOX360_TRAP_HOLD_US"), nullptr, 0) : 0;
        if (hold && wanted && s.hits <= most_hits)
            for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(hold); std::chrono::steady_clock::now() < until;) {}
        PPC::decode(s.displaced)->exec(c, s.displaced);
        return true;
    }
    if (n >= BARRIER_CALL_BASE && n < BARRIER_CALL_BASE + barrier_count.load(std::memory_order_acquire)) {
        cycles = 0;
        const spin_barrier &b = barriers[n - BARRIER_CALL_BASE];
        const u64 at = c.cia;
        const u32 t = c.regs.pir;
        if (!shares_core(t) || !free_running.load(std::memory_order_relaxed) || &cpu() != &c) {
            PPC::decode(b.store)->exec(c, b.store);
            return true;
        }
        const u32 base = (b.store >> 16) & 31, value = (b.load >> 21) & 31, clear = (b.store >> 21) & 31, field = (b.compare >> 23) & 7;
        // The sibling, between turns of its own on this host thread: in the loop on this doubleword, wherever it stands in it
        // (even about to clear the doubleword itself)?
        PPC::core &other = threads[t ^ 1];
        const u64 pc = other.regs.pc, width = c.mode64() ? ~0ull : 0xffffffffull;
        const bool there = pc <= at && at - pc <= b.loop && !(pc & 3) && other.mode64() == c.mode64() &&
                           !((other.regs.gpr[base] ^ c.regs.gpr[base]) & width);
        // The doubleword's bytes go by hardware thread. The sibling's is set, and it stands elsewhere: on its way to the loop, or
        // in an interrupt out of it. It goes first, and this store waits for it: a turn at a time, 20 ms, and 16 turns at least. (By
        // time alone it gave up at once where this host thread stood outside the machine meanwhile, between two frames: the sibling
        // had not run, and missed the 0.)
        if (!there) {
            const translation d = translate((c.regs.gpr[base] + static_cast<u64>(static_cast<i64>(static_cast<i16>(b.store & 0xfffc)))) & width, access::read);
            const u64 now = host_clock.counter();
            if (d.what == translation::kind::ram && d.physical + 8 <= RAM_SIZE && ram[d.physical + (t ^ 1)]) {
                if (!barrier_since[t]) barrier_since[t] = now, barrier_turns[t] = 0;
                if (++barrier_turns[t] <= 16 || now - barrier_since[t] < host_clock.counter_hz / 50) {
                    c.regs.pc = at;
                    ci.leave_soon();
                    return true;
                }
                if (barriers_late.fetch_add(1, std::memory_order_relaxed) < 8)
                    std::fprintf(stderr, "[xbox360] a spin barrier at %08llx cleared without its other thread, %u: pc %08llx lr %08llx msr %llx, r%u %llx "
                                         "(here %llx), the doubleword %08x%08x\n",
                                 static_cast<unsigned long long>(at), t ^ 1, static_cast<unsigned long long>(pc), static_cast<unsigned long long>(other.regs.lr),
                                 static_cast<unsigned long long>(other.regs.msr), base, static_cast<unsigned long long>(other.regs.gpr[base]),
                                 static_cast<unsigned long long>(c.regs.gpr[base]), __builtin_bswap32(*reinterpret_cast<const u32 *>(ram + d.physical)),
                                 __builtin_bswap32(*reinterpret_cast<const u32 *>(ram + d.physical + 4)));
            }
        }
        if (barrier_since[t]) barriers_waited.fetch_add(1, std::memory_order_relaxed);
        barrier_since[t] = 0;
        PPC::decode(b.store)->exec(c, b.store);
        (there ? barriers_met : barriers_alone).fetch_add(1, std::memory_order_relaxed);
        if (there) { // it reads the 0 now, and returns
            other.regs.gpr[value] = other.regs.gpr[clear] = 0;
            other.regs.crf[field] = static_cast<u8>(2 | (other.regs.xer >> 31));
            other.regs.pc = at + 4;
        }
        return true;
    }
    const auto call = static_cast<native_call>(n);
    if (call == native_call::gpu_wait_park) {
        // Its time asleep credited at the wall clock's rate, as a turn's idle park is (the host call's
        // cycles come off the chain's budget, which the run loop counts as run).
        cycles = park_most && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS ? park(c.regs.pir) : 0;
        PPC::decode(GPU_WAIT_PARK_DISPLACED)->exec(c, GPU_WAIT_PARK_DISPLACED);
        return true;
    }
    if (call == native_call::halt_all) {
        std::fprintf(stderr, "[xbox360] the guest halts every processor (the kernel's 0x8006A8B0): asked by thread %u, from %08llx (msr %016llx)\n",
                     static_cast<unsigned>(c.regs.pir), static_cast<unsigned long long>(c.regs.lr), static_cast<unsigned long long>(c.regs.msr));
        for (u32 r = 0; r < 32; r += 8)
            std::fprintf(stderr, "[xbox360]   r%-2u %08llx %08llx %08llx %08llx %08llx %08llx %08llx %08llx\n", r,
                         static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
        print_back_chain(c.regs.gpr[1]);
        print_stack_code_words(c.regs.gpr[1]);
        PPC::decode(HALT_ALL_DISPLACED)->exec(c, HALT_ALL_DISPLACED);
        return true;
    }
    if (call == native_call::yield_now) {
        if (c.regs.pir < THREADS && static_cast<u32>(c.regs.lr) != YIELD_NOW_FROM_DELAY) ++yield_now_calls[c.regs.pir];
        // NtYieldExecution(): from the sixteenth this thread makes with less than a millisecond between them, each waits
        // first, an interrupt (its bell) ending the wait.
        // (Not the one a zero-length KeDelayExecutionThread makes itself: that delay has its own wait, delay_yield, and its
        // loop's park.)
        u64 yield_credit = 0;
        if (yield_now_ticks && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS &&
            static_cast<u32>(c.regs.lr) != YIELD_NOW_FROM_DELAY) {
            const u32 th = c.regs.pir;
            const u64 now = host_clock.counter();
            // From the sixteenth in a row: a few yields while another thread holds a lock are left as they are.
            // (A park's own length does not break the row: twice the wait where that is over a millisecond.)
            const u64 row = std::max<u64>(host_clock.counter_hz / 1000, 2 * yield_now_ticks);
            yield_run[th] = yield_last[th] && now - yield_last[th] < row ? yield_run[th] + 1 : 0;
            if (yield_run[th] >= 15 && core_mode) {
                // Three host threads: the chain leaves at its next block entry (the kernel's routine has taken no lock
                // yet) and the thread's turns pass it by (free_turn) until the wait's end, its decrementer or an
                // interrupt for it, its core's host thread running its sibling or asleep meanwhile. Not a park the
                // machine's events end (its bit is not in `parked`): they come by the ten thousand a second, and the
                // loop waits for a time, not for one of them. The time is credited as idle, as a park's is.
                // (Not while the kernel has another thread for this processor: the yield is about to hand it the core.)
                if (!park_until[th] && !yield_has_taker(c)) {
                    park_began[th] = now;
                    park_until[th] = now + yield_now_ticks;
                    yield_parked.fetch_or(1u << th, std::memory_order_seq_cst);
                    ci.leave_soon();
                    ++yield_sleeps[th];
                }
            } else if (yield_run[th] >= 15) {
                free_wait(th, now + yield_now_ticks);
                ++yield_sleeps[th];
                const u64 took = host_clock.counter() - now;
                yield_sleep_ticks[th] += took;
                yield_credit = slept(th, took);
            }
            yield_last[th] = host_clock.counter();
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = yield_credit;
        return true;
    }
    if (call == native_call::delay_yield) {
        // KeDelayExecutionThread(mode, alertable, interval at r5): a zero interval (Sleep(0)) this thread
        // made within a millisecond of its last waits first, an interrupt (its bell) ending the wait.
        u64 yield_credit = 0;
        if ((yield_ticks || poll_park) && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS) {
            const translation t = translate(c.regs.gpr[5], access::read);
            if (t.what == translation::kind::ram && !(t.physical & 7) && t.physical + 8 <= RAM_SIZE) {
                u64 interval;
                std::memcpy(&interval, ram + t.physical, 8);
                if (!interval) {
                    const u32 th = c.regs.pir;
                    ++delay_zero_calls[th];
                    const u64 now = host_clock.counter();
                    // The poll park: the loop this yield came from, its site found (or made) on the back chain.
                    if (poll_park) {
                        poll_yield_at[th] = now;
                        poll_yield_sp[th] = c.regs.gpr[1];
                        poll_find(c);
                    }
                    const bool looping = yield_ticks && !yield_by_default && !core_mode && yield_last[th] && now - yield_last[th] < host_clock.counter_hz / 1000;
                    if (looping) {
                        free_wait(th, now + yield_ticks);
                        ++yield_sleeps[th];
                        const u64 took = host_clock.counter() - now;
                        yield_sleep_ticks[th] += took;
                        yield_credit = slept(th, took);
                    }
                    // Three host threads: a Sleep(0) loop the poll park has no site for (its test is a call, or under a
                    // lock: BioShock 2's worker, three million zero-length delays a second) parks as a yield's
                    // loop does (yield_now), from the sixteenth in a row: the chain leaves at its next block entry
                    // (KeDelayExecutionThread has taken no lock yet) and the thread's turns pass it by until the
                    // wait's end, its decrementer or an interrupt for it. A loop the poll park took since this
                    // thread's last zero-length delay is the poll park's: its row starts again. And not while the
                    // kernel has another thread for this processor (yield_has_taker): Sleep(0) is about to run it.
                    // Only a loop that has spun for a while: a park and its wake cost about 40 us of host time here, so
                    // a wait that ends sooner is cheaper spun out (Metal Gear Solid V's workers between jobs: parked
                    // from the sixteenth alone, 2,000 more parks a second and 5% more CPU for nothing). The row is of
                    // delays less than delay_spin apart (after a park: the park's length), and it parks once it has
                    // lasted that long; from then on every round parks.
                    if (yield_ticks && core_mode) {
                        const u64 apart = delay_parked[th] ? std::max<u64>(host_clock.counter_hz / 1000, 2 * yield_ticks) : delay_spin;
                        const bool polled = poll_parks[th] != delay_polls[th];
                        delay_polls[th] = poll_parks[th];
                        if (!polled && yield_last[th] && now - yield_last[th] < apart) ++delay_run[th];
                        else delay_run[th] = 0, delay_began[th] = now;
                        delay_parked[th] = false;
                        if (delay_run[th] >= 15 && now - delay_began[th] >= delay_spin && !park_until[th] && !yield_has_taker(c)) {
                            park_began[th] = now;
                            park_until[th] = now + yield_ticks;
                            yield_parked.fetch_or(1u << th, std::memory_order_seq_cst);
                            ci.leave_soon();
                            ++yield_sleeps[th];
                            delay_parked[th] = true;
                        }
                    }
                    yield_last[th] = host_clock.counter();
                }
            }
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = yield_credit;
        return true;
    }
    if (call != native_call::sha_update && call != native_call::sha_transform) return false;
    const u64 state_ea = c.regs.gpr[3], data_ea = c.regs.gpr[4];
    const bool update = call == native_call::sha_update;
    const u32 state_bytes = update ? SHA_STATE_BYTES : 20, data_bytes = update ? static_cast<u32>(c.regs.gpr[5]) : 64;
    // The state's RAM: one run, or two across a page's end.
    std::pair<u64, u64> state_run[2]{};
    bool usable = ram && &cpu() == &c;
    if (usable) {
        u64 at = state_ea, left = state_bytes;
        for (u32 k = 0; k < 2 && left; ++k) {
            const translation t = translate(at, access::write);
            if (t.what != translation::kind::ram || !t.page_bytes) break;
            const u64 take = std::min(left, t.page_bytes - (at & (t.page_bytes - 1)));
            if (t.physical + take > RAM_SIZE) break;
            state_run[k] = {t.physical, take};
            at = c.next_address(at + take);
            left -= take;
        }
        usable = !left && ram_span(data_ea, data_bytes, access::read, state_run[0]) &&
                 (!state_run[1].second || ram_span(data_ea, data_bytes, access::read, state_run[1]));
    }
    if (!usable) {
        // The first few said in full: which part was not RAM, or the overlap.
        if (const u64 k = host_call_fallbacks.fetch_add(1, std::memory_order_relaxed); k < 8) {
            const translation ts = translate(state_ea, access::write), td = translate(data_ea, access::read);
            char why[256];
            std::snprintf(why, sizeof why,
                          "a SHA-1 host call the hypervisor's own code ran: state %016llx (%s %llx), %u bytes at %016llx "
                          "(%s %llx)%s",
                          static_cast<unsigned long long>(state_ea), ts.what == translation::kind::ram ? "RAM" : "not RAM",
                          static_cast<unsigned long long>(ts.physical), data_bytes, static_cast<unsigned long long>(data_ea),
                          td.what == translation::kind::ram ? "RAM" : "not RAM", static_cast<unsigned long long>(td.physical),
                          ts.what == translation::kind::ram && td.what == translation::kind::ram ? ", overlapping or crossing out of RAM" : "");
            report_unmodelled("xbox360 hypervisor", why);
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = 0;
        return true;
    }
    u8 state[SHA_STATE_BYTES];
    std::memcpy(state, ram + state_run[0].first, state_run[0].second);
    std::memcpy(state + state_run[0].second, ram + state_run[1].first, state_run[1].second);
    const guest_bytes data(*this, data_ea);
    if (update) {
        cycles = xecrypt_sha_update_cycles(u32{state[0]} << 24 | u32{state[1]} << 16 | u32{state[2]} << 8 | state[3], data_bytes, data_ea) - 1;
        u8 check[SHA_STATE_BYTES];
        if (host_calls_verify) std::memcpy(check, state, sizeof check);
        xecrypt_sha_update(state, data, data_bytes, data_ea);
        if (host_calls_verify) {
            xecrypt_sha_update(check, loaded_bytes(*this, data_ea), data_bytes, data_ea);
            if (std::memcmp(check, state, sizeof check) != 0) {
                char why[200];
                std::snprintf(why, sizeof why, "a native SHA-1 update differs from its bytes read by the guest's loads: state %016llx, %u bytes at %016llx",
                              static_cast<unsigned long long>(state_ea), data_bytes, static_cast<unsigned long long>(data_ea));
                report_unmodelled("xbox360 hypervisor", why);
                std::fprintf(stderr, "[xbox360] %s\n", why);
            }
        }
        host_sha_updates.fetch_add(1, std::memory_order_relaxed);
        host_sha_bytes.fetch_add(data_bytes, std::memory_order_relaxed);
    } else {
        u8 block[64];
        std::span<const u8> p = data.piece(0, 64);
        if (p.size() < 64) {
            std::memcpy(block, p.data(), p.size());
            const std::span<const u8> rest = data.piece(p.size(), 64 - p.size());
            std::memcpy(block + p.size(), rest.data(), rest.size());
            p = {block, 64};
        }
        cycles = xecrypt_sha_transform_cycles() - 1;
        xecrypt_sha_transform(state, p.data());
        host_sha_transforms.fetch_add(1, std::memory_order_relaxed);
    }
    std::memcpy(ram + state_run[0].first, state, state_run[0].second);
    std::memcpy(ram + state_run[1].first, state + state_run[0].second, state_run[1].second);
    jsm::g_ram_write_log.note(ram + state_run[0].first, state_run[0].second);
    if (state_run[1].second) jsm::g_ram_write_log.note(ram + state_run[1].first, state_run[1].second);
    c.regs.pc = c.next_address(c.regs.lr & ~3ull);
    return true;
}

void core::print_host_calls() const {
    if (!host_sha_updates && !host_sha_transforms && !host_call_fallbacks) return;
    std::fprintf(stderr, "[xbox360] host calls: SHA-1 %llu updates of %.1f MB, %llu blocks; %llu left to the guest's code\n",
                 static_cast<unsigned long long>(host_sha_updates.load()), static_cast<double>(host_sha_bytes.load()) / 1e6,
                 static_cast<unsigned long long>(host_sha_transforms.load()), static_cast<unsigned long long>(host_call_fallbacks.load()));
}

// The graphics interrupt (the display's vertical blank): the Xenos bridge's graphics routing
// (+0x104004C, the kernel's code 0x42: bit 31 on, the target threads' mask in bits 8-13, the vector
// divided by 4 in bits 0-5; 1888's 0x80000496, vector 0x58 at thread 2, its handler 0x8009DAC0).
bool core::graphics_interrupt(char *why, size_t why_size) {
    u32 route = 0;
    // Not yet written, the routing reads as power-on 0 (inferred), its enable off.
    xenos_bridge.peek(0x104004c, route);
    if (!(route >> 31)) {
        // The routing's enable (bit 31) off: the interrupt goes nowhere. Free running, the kernel's
        // mask and routing writes and a vertical blank can meet in any order; taking turns, they
        // never did.
        report_unmodelled("xbox360 Xenos", "the graphics interrupt raised while its routing (+0x104004C) is disabled or not yet written: dropped (inferred: bit 31 its enable, 0 at power-on)");
        return true;
    }
    interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    return true;
}

// Xenos's command processor interrupting the CPUs an INTERRUPT packet names (a bit per hardware
// thread): each through its own XPS routing on the Xenos bridge (+0x1040058 + 4n, the kernel's code
// 0x45 + n: bit 31 on, the target threads' mask in bits 8-13, the vector divided by 4 in bits 0-5;
// 1888's are vector 0x54 at thread n). The 1888 kernel connects its per-CPU handler there
// (0x8009DC50, from 0x800DE8AC), whose DPC calls Direct3D's callback with source 1 (the command
// stream's); its graphics handler (0x8009DAC0, vector 0x58 on thread 2, +0x104004C) calls it with 0.
bool core::gpu_interrupt(u32 cpu_mask, char *why, size_t why_size) {
    for (u32 n = 0; n < 6; ++n) {
        if (!(cpu_mask & (1u << n))) continue;
        u32 route = 0;
        if (!xenos_bridge.peek(0x1040058 + 4 * n, route) || !(route >> 31)) {
            std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) to thread %u, whose XPS interrupt is not routed (+0x%x %08x)", cpu_mask, n,
                          0x1040058 + 4 * n, route);
            return false;
        }
        interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    }
    report_unmodelled("xbox360 Xenos", "the command processor's INTERRUPT: each named thread's XPS routing (+0x1040058 + 4n) raised");
    return true;
}

void core::profile_start() {
    // On the host (at EL1 the machine cannot start a thread, nor free what the sampler allocates).
    host_call(+[](void *self) {
        static_cast<core *>(self)->profile_begin();
        return 0;
    }, this);
}

void core::profile_begin() {
    if (profile_thread.joinable()) return;
    if (g_vcpu_sampling) g_vcpu_sampling(true);
    for (auto &p : profile_samples) p = {};
    for (u32 i = 0; i < 16; ++i) irq_hist_printed[i] = irq_hist[i].load(std::memory_order_relaxed);
    // Each thread's interrupts by vector from here (the profile's rates had divided every one since the machine
    // started by the profile's seconds: Red Dead's town showed ~8 times the interrupts it took).
    for (u32 t = 0; t < THREADS; ++t)
        for (u32 v = 0; v <= 32; ++v) irq_taken_printed[t][v] = irq_taken[t][v].load(std::memory_order_relaxed);
    profile_capture_ticks = xenos_gpu.cp.capture_ticks.load(std::memory_order_relaxed);
    for (u32 t = 0; t < THREADS; ++t) profile_waits[t] = waits_of(t);
    profile_capture_bytes = xenos_gpu.cp.capture_bytes.load(std::memory_order_relaxed);
    for (u32 k = 0; k < 8; ++k) profile_capture_parts[k] = xenos_gpu.cp.capture_part_ticks[k].load(std::memory_order_relaxed);
    {
        const auto &ti = xenos_gpu.cp.texture_counts();
        profile_keys = {ti.key_calls, ti.key_chunks, ti.key_ticks};
    }
    profile_write_wait = gpu_write_wait_ticks.load(std::memory_order_relaxed);
    profile_write = gpu_write_ticks.load(std::memory_order_relaxed);
    profile_renderer_wait = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
    xenos_gpu.cp.clear_wait_reasons();
    xenos_gpu.cp.print_interrupt_waits(0);
    profile_device = {device_runs.load(std::memory_order_relaxed), device_polls.load(std::memory_order_relaxed),
                      device_steps.load(std::memory_order_relaxed)};
    {
        const auto &s = ci.stats;
        profile_ci = {s.blocks_built, s.invalidated_blocks, s.contexts, s.misses, s.interp_exits, s.native_blocks,
                      s.native_queued, s.native_stale, s.native_window_maps, s.interpreted, s.io_specs_forgotten, s.io_specs_blocks, s.cover_pages};
        const auto l = PPC::host_mmu::counters();
        profile_layer = {l.faults, l.read_maps, l.write_maps, l.evictions, l.publishes, l.dispatch_faults, l.code_invalidates,
                         l.revoked_pages, l.log_protections, l.log_stores};
        if (xenos_gpu.cp.renderer.times)
            xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, profile_renderer[0], profile_renderer[1], profile_renderer[2]);
        profile_tlb_precise = precise_tlb_changes;
        for (u32 k = 0; k < 3; ++k) profile_fold_gate[k] = fold_gate_counts[k].load(std::memory_order_relaxed);
        for (u32 t = 0; t < 8; ++t) {
            for (u32 k = 0; k < 4; ++k) profile_thread_calls[t * 6 + k] = ci.stats.calls_by_thread[t][k];
            profile_thread_calls[t * 6 + 4] = ci.stats.exits_by_thread[t];
            profile_thread_calls[t * 6 + 5] = ci.stats.switches_by_thread[t];
        }
        profile_tlb_events = {PPC::tlb_counts.commits.load(), PPC::tlb_counts.commits_of_victims.load(), PPC::tlb_counts.invalidations.load(),
                              PPC::tlb_counts.class_invalidations.load(), PPC::tlb_counts.commits_by_size[0].load(),
                              PPC::tlb_counts.commits_by_size[1].load(), PPC::tlb_counts.commits_by_size[2].load(),
                              PPC::tlb_counts.commits_by_size[3].load()};
        profile_generations = mapping_changes;
        profile_generation_causes = generation_causes;
        for (u32 k = 0; k < 3; ++k) {
            profile_hook_calls[k] = xenos_gpu.cp.renderer_calls[k].load(std::memory_order_relaxed);
            profile_hook_ticks[k] = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
        }
    }
    profile_began = std::chrono::steady_clock::now();
    profile_running.store(true, std::memory_order_release);
    profile_thread = std::thread([this] {
        const auto every = std::chrono::microseconds(profile_us);
        auto next = std::chrono::steady_clock::now() + every;
        const char *const line = test_env("XBOX360_TIMELINE");
        if (line) profile_line.reserve(400'000);
        const auto &r = xenos_gpu.cp.renderer;
        u64 done = 0;
        while (profile_running.load(std::memory_order_acquire)) {
            // (A sleep this short ends at the host's next timer tick, many samples then taken at once: no matter for the counts, but
            // the timeline's are taken on time, at the cost of a host thread.)
            if (line) while (std::chrono::steady_clock::now() < next) std::this_thread::yield();
            else std::this_thread::sleep_until(next);
            next += every;
            if (line && profile_line.size() < profile_line.capacity()) {
                line_sample &s = profile_line.emplace_back();
                s.ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - profile_began).count());
                for (u32 t = 0; t < 8; ++t) s.where[t] = static_cast<u8>(free_where[t == 7 ? GPUT : t].load(std::memory_order_relaxed));
                // (A held ring's poll that passes goes on with the ring's commands: at work then, not held.)
                if (s.where[7] == 14 && !xenos_gpu.cp.held()) s.where[7] = 12;
                if (s.where[7] == 3 && xenos_gpu.cp.held()) s.where[7] = 14;
                for (u32 t = 0; t < THREADS; ++t) s.pc[t] = std::atomic_ref<u32>(threads[t].profile_pc).load(std::memory_order_relaxed);
                s.flips = static_cast<u32>(perf_flips.load(std::memory_order_relaxed));
                s.frame = static_cast<u32>(frames);
                u64 busy = 0, jobs = 0, queue = 0;
                if (r.times) r.times(r.context, busy, jobs, queue);
                const u64 handed = xenos_gpu.cp.jobs_handed();
                if (!done && r.finished) done = handed > 64 ? handed - 64 : 0;
                while (r.finished && done < handed && r.finished(r.context, done + 1)) ++done;
                s.handed = static_cast<u32>(handed), s.recorded = static_cast<u32>(jobs), s.done = static_cast<u32>(done);
                s.busy_us = static_cast<u32>(busy / 1000);
            }
            for (u32 t = 0; t < (device_thread ? HOST_THREADS : THREADS); ++t) {
                const u32 where = std::min<u32>(free_where[t].load(std::memory_order_relaxed), 15);
                auto &p = profile_samples[t];
                ++p.states[where];
                if (where == 2 && t < THREADS) ++p.blocks[std::atomic_ref<u32>(threads[t].profile_pc).load(std::memory_order_relaxed)];
            }
        }
    });
    PPC::jit::exit_window(true);
    std::fprintf(stderr, "[xbox360 profile] sampling every %llu us from frame %llu\n", static_cast<unsigned long long>(profile_us),
                 static_cast<unsigned long long>(frames));
    std::fprintf(stderr, "[xbox360 profile] (a thread's blocks below are where its last stored pc stood at each sample, not the code running then: "
                         "time in code that stores none counts for the block before it; EL1_VCPU_SAMPLE=hz,dir with XBOX360_JIT_MAP samples the code itself)\n");
}

void core::profile_stop() {
    if (!profile_thread.joinable()) return;
    host_call(+[](void *self) {
        static_cast<core *>(self)->profile_end();
        return 0;
    }, this);
}

void core::profile_end() {
    PPC::jit::exit_window(false);
    profile_running.store(false, std::memory_order_release);
    profile_thread.join();
    if (g_vcpu_sampling) g_vcpu_sampling(false);
    // XBOX360_TIMELINE=path: the samples one by one (line_sample), for who runs and who waits within a picture.
    if (const char *line = test_env("XBOX360_TIMELINE"); line && !profile_line.empty())
        if (FILE *f = std::fopen(line, "wb")) {
            std::fwrite(profile_line.data(), sizeof(line_sample), profile_line.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360 profile] XBOX360_TIMELINE: %zu samples of %zu bytes\n", profile_line.size(), sizeof(line_sample));
        }
    // XBOX360_JIT_MAP=path: the JIT's native blocks as the profile ends (code, bytes, guest address),
    // for the host sampler's addresses.
    if (const char *map = test_env("XBOX360_JIT_MAP")) ci.dump_native_map(map);
    {
        u64 hz;
        hz = emu_rdtsc_hz();
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - profile_began).count();
        const u64 ticks = xenos_gpu.cp.capture_ticks.load(std::memory_order_relaxed) - profile_capture_ticks;
        if (!XENOS::CAPTURE_TIMES)
            std::fprintf(stderr, "[xbox360 profile] (the command processor's recording and its parts not timed: XENOS::CAPTURE_TIMES)\n");
        const u64 bytes = xenos_gpu.cp.capture_bytes.load(std::memory_order_relaxed) - profile_capture_bytes;
        std::fprintf(stderr, "[xbox360 profile] %.1f s: the command processor's recording %.1f ms a second, copying %.1f MB a second\n",
                     secs, 1000.0 * ticks / hz / secs, bytes / 1e6 / secs);
        // XBOX360_SPIN_CENSUS: the spin hints met, by address, each thread's a second.
        if (spin_census) {
            std::unordered_map<u64, std::array<u64, THREADS>> by_pc;
            for (u32 t = 0; t < THREADS; ++t)
                for (const auto &[pc, n] : spin_hits[t]) by_pc[pc][t] += n;
            std::vector<std::pair<u64, std::array<u64, THREADS>>> rows(by_pc.begin(), by_pc.end());
            const auto total = [](const std::array<u64, THREADS> &a) {
                u64 sum = 0;
                for (u64 n : a) sum += n;
                return sum;
            };
            std::sort(rows.begin(), rows.end(), [&](const auto &a, const auto &b) { return total(a.second) > total(b.second); });
            std::fprintf(stderr, "[xbox360 profile] spin hints met a second, by the address after them (threads 0-5), %zu addresses:\n", rows.size());
            for (size_t k = 0; k < rows.size() && k < 24; ++k) {
                std::fprintf(stderr, "[xbox360 profile]   %08llx:", static_cast<unsigned long long>(rows[k].first));
                for (u64 n : rows[k].second) std::fprintf(stderr, " %.0f", static_cast<double>(n) / secs);
                std::fprintf(stderr, "\n");
            }
        }
        // Each guest thread's waits a second over the profile (read without locks: a diagnostic).
        for (u32 t = 0; t < THREADS; ++t) {
            const auto now_of = waits_of(t);
            std::array<double, 11> d{};
            for (u32 k = 0; k < 11; ++k) d[k] = static_cast<double>(now_of[k] - profile_waits[t][k]) / secs;
            const double ms = 1000.0 / static_cast<double>(host_clock.counter_hz);
            std::fprintf(stderr, "[xbox360 profile]   thread %u a second: %.0f yields (NtYieldExecution), %.0f zero-length delays, %.0f yield sleeps (%.0f ms); "
                                 "%.0f GPU-wait parks (%.0f ms), %.0f poll parks (%.0f ms), %.0f waiting-loop parks (%.0f ms); %.0f ms with a spin hint\n",
                         t, d[0], d[1], d[2], d[3] * ms, d[4], d[5] * ms, d[6], d[7] * ms, d[8], d[9] * ms, d[10]);
        }
        std::array<double, 8> part{};
        for (u32 k = 0; k < 8; ++k)
            part[k] = 1000.0 * static_cast<double>(xenos_gpu.cp.capture_part_ticks[k].load(std::memory_order_relaxed) - profile_capture_parts[k]) / hz / secs;
        std::fprintf(stderr, "[xbox360 profile]   of it, ms a second: vertex buffers %.1f, textures %.1f, index buffers %.1f, resolves' destinations %.1f\n",
                     part[0], part[1], part[2], part[3]);
        std::fprintf(stderr, "[xbox360 profile]   set-up %.1f, constants %.1f, draws whole %.1f (the rest of them %.1f), resolves whole %.1f\n", part[4],
                     part[5], part[6], part[6] - part[0] - part[1], part[7]);
        {
            const auto &ti = xenos_gpu.cp.texture_counts();
            std::fprintf(stderr, "[xbox360 profile]   keys (textures' and vertex buffers'): %.0f a second, %.0f chunks, %.1f ms a second\n",
                         static_cast<double>(ti.key_calls - profile_keys[0]) / secs, static_cast<double>(ti.key_chunks - profile_keys[1]) / secs,
                         1000.0 * static_cast<double>(ti.key_ticks - profile_keys[2]) / hz / secs);
        }
        std::fprintf(stderr, "[xbox360 profile] GPU register writes: %.1f ms a second waiting for the GPU's lock, %.1f ms inside; "
                             "the renderer's hooks %.1f ms a second\n",
                     1000.0 * (gpu_write_wait_ticks.load(std::memory_order_relaxed) - profile_write_wait) / hz / secs,
                     1000.0 * (gpu_write_ticks.load(std::memory_order_relaxed) - profile_write) / hz / secs,
                     1000.0 * (xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed) - profile_renderer_wait) / hz / secs);
        xenos_gpu.cp.print_wait_reasons(secs);
        xenos_gpu.cp.print_interrupt_waits(secs);
        for (u32 k = 0; k < 3; ++k) {
            static const char *const HOOK[3] = {"waits", "hand-overs", "writes after"};
            const u64 n = xenos_gpu.cp.renderer_calls[k].load(std::memory_order_relaxed);
            const u64 t = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
            const u64 wn = n - profile_hook_calls[k], wt = t - profile_hook_ticks[k];
            std::fprintf(stderr, "[xbox360 profile]   %s: %.0f a second, %.1f us each (since the start: %llu, %.1f us each)\n", HOOK[k],
                         wn / secs, wn ? 1e6 * wt / hz / wn : 0.0, static_cast<unsigned long long>(n), n ? 1e6 * t / hz / n : 0.0);
        }
        if (device_thread)
            std::fprintf(stderr, "[xbox360 profile] the device thread: %.0f runs of the ring a second, %.0f polls of a held ring, %.0f GPU steps\n",
                         (device_runs.load(std::memory_order_relaxed) - profile_device[0]) / secs,
                         (device_polls.load(std::memory_order_relaxed) - profile_device[1]) / secs,
                         (device_steps.load(std::memory_order_relaxed) - profile_device[2]) / secs);
        {
            const auto &s = ci.stats;
            const std::array<u64, 13> now = {s.blocks_built, s.invalidated_blocks, s.contexts, s.misses, s.interp_exits, s.native_blocks,
                                             s.native_queued, s.native_stale, s.native_window_maps, s.interpreted, s.io_specs_forgotten,
                                             s.io_specs_blocks, s.cover_pages};
            const auto d = [&](size_t i) { return static_cast<double>(now[i] - profile_ci[i]) / secs; };
            std::fprintf(stderr, "[xbox360 profile] the CI a second: %.0f blocks built, %.0f invalidated (%.0f by %.0f translation changes "
                                 "forgetting device specializations; %.0f pages for traces through a changed page), %.0f context switches, "
                                 "%.0f misses, %.0f exits to the interpreter (%.0f instructions interpreted); %u device-specialized pages\n",
                         d(0), d(1), d(11), d(10), d(12), d(2), d(3), d(4), d(9), ci.spec_ea_count.load(std::memory_order_relaxed));
            std::fprintf(stderr, "[xbox360 profile] the JIT a second: %.0f compiled, %.0f queued, %.0f stale, %.0f native faults mapping a page\n",
                         d(5), d(6), d(7), d(8));
            // Each thread's transitions out of native code a second: its calls into C by kind (counted
            // only with XBOX360_JIT_CENSUS), its exits to the interpreter, its context switches.
            for (u32 t = 0; t < THREADS; ++t) {
                const auto r = [&](u32 k, u64 v) { return static_cast<double>(v - profile_thread_calls[t * 6 + k]) / secs; };
                std::fprintf(stderr, "[xbox360 profile]   hardware thread %u a second: calls into C: device %.0f, time base %.0f, interpreter %.0f, "
                                     "host call %.0f; exits to the interpreter %.0f; context switches %.0f\n",
                             t, r(0, s.calls_by_thread[t][0]), r(1, s.calls_by_thread[t][1]), r(2, s.calls_by_thread[t][2]),
                             r(3, s.calls_by_thread[t][3]), r(4, s.exits_by_thread[t]), r(5, s.switches_by_thread[t]));
            }
            // Each thread's interrupts a second: the decrementer (the kernel's time slices), then each
            // external vector it took.
            for (u32 t = 0; t < THREADS; ++t) {
                char line[400];
                int at = std::snprintf(line, sizeof line, "[xbox360 profile]   hardware thread %u interrupts a second: decrementer %.0f;", t,
                                       static_cast<double>(irq_taken[t][32].load(std::memory_order_relaxed) - irq_taken_printed[t][32]) / secs);
                irq_taken_printed[t][32] = irq_taken[t][32].load(std::memory_order_relaxed);
                for (u32 v = 0; v < 32; ++v) {
                    const u64 now_v = irq_taken[t][v].load(std::memory_order_relaxed), n = now_v - irq_taken_printed[t][v];
                    irq_taken_printed[t][v] = now_v;
                    if (n && at > 0 && at < static_cast<int>(sizeof line) - 24)
                        at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at), " %02x %.0f", v << 2, static_cast<double>(n) / secs);
                }
                std::fprintf(stderr, "%s\n", line);
            }
            if (ci.exit_census) ci.print_exit_census();
            const auto l = PPC::host_mmu::counters();
            const std::array<u64, 10> lnow = {l.faults, l.read_maps, l.write_maps, l.evictions, l.publishes, l.dispatch_faults, l.code_invalidates,
                                               l.revoked_pages, l.log_protections, l.log_stores};
            const auto e = [&](size_t i) { return static_cast<double>(lnow[i] - profile_layer[i]) / secs; };
            if (xenos_gpu.cp.renderer.times) {
                u64 busy = 0, jobs = 0, queue_wait = 0;
                xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, busy, jobs, queue_wait);
                std::fprintf(stderr, "[xbox360 profile] the render worker: drawing %.0f ms a second, %.0f jobs a second; hand-overs waited for its queue %.0f ms a second\n",
                             (busy - profile_renderer[0]) / 1e6 / secs, (jobs - profile_renderer[1]) / secs, (queue_wait - profile_renderer[2]) / 1e6 / secs);
            }
            if (irq_latency) {
                std::array<u64, 16> d{};
                for (u32 i = 0; i < 16; ++i) d[i] = irq_hist[i].load(std::memory_order_relaxed) - irq_hist_printed[i], irq_hist_printed[i] += d[i];
                for (u32 asleep = 0; asleep < 2; ++asleep)
                    std::fprintf(stderr, "[xbox360 profile] interrupts taken (%s when raised) a second, under 5/10/25/50/100/250/1000 us, more: "
                                         "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n",
                                 asleep ? "asleep" : "awake", d[8 * asleep] / secs, d[8 * asleep + 1] / secs, d[8 * asleep + 2] / secs,
                                 d[8 * asleep + 3] / secs, d[8 * asleep + 4] / secs, d[8 * asleep + 5] / secs, d[8 * asleep + 6] / secs,
                                 d[8 * asleep + 7] / secs);
            }
            std::fprintf(stderr, "[xbox360 profile] translation changes a second: %.0f TLB entries page by page, %.0f new generations\n",
                         (precise_tlb_changes - profile_tlb_precise) / secs, (mapping_changes - profile_generations) / secs);
            {
                const std::array<u64, 8> now_tlb = {PPC::tlb_counts.commits.load(), PPC::tlb_counts.commits_of_victims.load(),
                                                    PPC::tlb_counts.invalidations.load(), PPC::tlb_counts.class_invalidations.load(),
                                                    PPC::tlb_counts.commits_by_size[0].load(), PPC::tlb_counts.commits_by_size[1].load(),
                                                    PPC::tlb_counts.commits_by_size[2].load(), PPC::tlb_counts.commits_by_size[3].load()};
                const auto t = [&](size_t i) { return static_cast<double>(now_tlb[i] - profile_tlb_events[i]) / secs; };
                std::fprintf(stderr, "[xbox360 profile] real mode's chains a second: %.0f with keys folded, %.0f not (HRMOR outside RAM's "
                                     "hashed and encrypted views), %.0f not (a TLB entry of VSID 0 held)\n",
                             (fold_gate_counts[0].load() - profile_fold_gate[0]) / secs, (fold_gate_counts[1].load() - profile_fold_gate[1]) / secs,
                             (fold_gate_counts[2].load() - profile_fold_gate[2]) / secs);
                std::fprintf(stderr, "[xbox360 profile] the TLB a second: %.0f commits (4 KB %.0f, 64 KB %.0f, 1 MB %.0f, 16 MB %.0f; of a page its "
                                     "victims still held %.0f), %.0f invalidations (%.0f of a whole class)\n",
                             t(0), t(4), t(5), t(6), t(7), t(1), t(2), t(3));
            }
            print_generation_causes(&profile_generation_causes, secs);
            std::fprintf(stderr, "[xbox360 profile] the memory layer a second: %.0f faults (%.0f read maps, %.0f write maps), %.0f contexts evicted, "
                                 "%.0f dispatch publishes, %.0f dispatch faults, %.0f code invalidations; %.0f context pages revoked; "
                                 "the RAM write log's %.0f protections, %.0f stores caught\n",
                         e(0), e(1), e(2), e(3), e(4), e(5), e(6), e(7), e(8), e(9));
        }
        const auto &ti = xenos_gpu.cp.texture_counts();
        std::fprintf(stderr, "[xbox360 profile] textures since the start: %llu hashed, %llu kept by the RAM write log, %llu it missed; "
                             "vertex buffers %llu hashed, %llu kept by the log, %zu held by the renderer (%.1f MB); draws' fetched index ranges %llu scanned, "
                             "%llu kept by the log\n",
                     static_cast<unsigned long long>(ti.hashed), static_cast<unsigned long long>(ti.log_kept),
                     static_cast<unsigned long long>(ti.log_missed), static_cast<unsigned long long>(ti.buffers_hashed),
                     static_cast<unsigned long long>(ti.buffers_kept), ti.held_buffers.size(), ti.held_buffer_bytes / 1048576.0,
                     static_cast<unsigned long long>(ti.extents_scanned), static_cast<unsigned long long>(ti.extents_kept));
    }
    // free_where's values: thread 0's timeline is 4 (advancing the machine's events), 10 (the GPU's
    // owed steps), 11 (audio) and 5 (collecting, then waiting for the next event).
    static const char *const STATES[16] = {"none", "turn", "guest", "waiting", "timeline events", "timeline collect+wait",
                                           "compiling", "interrupts", "interrupts'", "its core's other thread's turn", "timeline GPU steps", "timeline audio",
                                           "command processor", "GPU steps", "held ring's poll", "15"};
    std::vector<std::pair<u64, u32>> hottest; // (samples, block) over all threads
    std::unordered_map<u32, u64> all;
    // The hypervisor's share: its code is the only code whose address's low word is below 1 MB (its
    // image at RAM 0-0x40000, run at key 0 or through a keyed view, 0x4_0002_27xx; the kernel, XAM and
    // titles are at 0x80000000 and up).
    constexpr u32 HV_TOP = 0x100000;
    u64 hv_all = 0, guest_all = 0;
    double hv_cores = 0;
    for (u32 t = 0; t < HOST_THREADS; ++t) {
        const auto &p = profile_samples[t];
        u64 total = 0;
        for (u64 n : p.states) total += n;
        if (!total) continue;
        if (t == HELPER || t == COMPILER) continue;
        // Microsoft's numbering: hardware thread t of core t/2.
        if (t == DEVICE) std::fprintf(stderr, "[xbox360 profile] the device thread: %llu samples:", static_cast<unsigned long long>(total));
        else if (t == GPUT) std::fprintf(stderr, "[xbox360 profile] the command processor's thread: %llu samples:", static_cast<unsigned long long>(total));
        else std::fprintf(stderr, "[xbox360 profile] hardware thread %u (core %u): %llu samples:", t, t / 2, static_cast<unsigned long long>(total));
        for (u32 s = 0; s < 16; ++s)
            if (p.states[s]) std::fprintf(stderr, " %s %.1f%%", STATES[s], 100.0 * p.states[s] / total);
        std::fprintf(stderr, "\n");
        if (t != DEVICE && p.states[2]) {
            u64 hv = 0;
            for (const auto &[pc, n] : p.blocks)
                if (pc < HV_TOP) hv += n;
            std::fprintf(stderr, "[xbox360 profile]   the hypervisor: %.1f%% of its guest samples, %.1f%% of its time\n",
                         100.0 * hv / p.states[2], 100.0 * hv / total);
            hv_all += hv;
            guest_all += p.states[2];
            hv_cores += static_cast<double>(hv) / static_cast<double>(total);
        }
        std::vector<std::pair<u64, u32>> blocks;
        for (const auto &[pc, n] : p.blocks) {
            blocks.push_back({n, pc});
            all[pc] += n;
        }
        std::sort(blocks.rbegin(), blocks.rend());
        // XBOX360_GUEST_PROFILE_TOP=n: as many of them (40), to be summed by function outside.
        static const size_t top = test_env("XBOX360_GUEST_PROFILE_TOP") ? std::strtoull(test_env("XBOX360_GUEST_PROFILE_TOP"), nullptr, 0) : 40;
        for (size_t i = 0; i < blocks.size() && i < top; ++i)
            std::fprintf(stderr, top > 40 ? "[xbox360 profile]   %08x %8.4f%%\n" : "[xbox360 profile]   %08x %6.2f%%\n", blocks[i].second, 100.0 * blocks[i].first / total);
    }
    if (guest_all)
        std::fprintf(stderr, "[xbox360 profile] the hypervisor: %.1f%% of the guest's samples over every thread, %.2f host cores' worth\n",
                     100.0 * hv_all / guest_all, hv_cores);
    for (const auto &[pc, n] : all) hottest.push_back({n, pc});
    std::sort(hottest.rbegin(), hottest.rend());
    // The code round the hottest blocks: 1 KB before each (where its function starts, usually) and
    // 256 bytes after, as the CPU fetches it now.
    if (const char *folder = test_env("XBOX360_GUEST_PROFILE_CODE"))
        for (size_t i = 0; i < hottest.size() && i < 24; ++i) {
            // Where the 1 KB before it does not translate (a page not in the TLB now), from its
            // own 4 KB page's start.
            const u32 pc = hottest[i].second & ~3u, to = pc + 256;
            u32 from = pc - 1024;
            std::vector<u8> bytes;
            for (u32 ea = from; ea < to; ea += 4) {
                const translation tr = translate(ea, access::fetch);
                if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                    if (ea >= pc || from == std::max(pc - 1024, pc & ~0xfffu)) break;
                    from = std::max(pc - 1024, pc & ~0xfffu);
                    bytes.clear();
                    ea = from - 4;
                    continue;
                }
                bytes.insert(bytes.end(), ram + tr.physical, ram + tr.physical + 4);
            }
            if (bytes.size() < to - from) continue;
            char path[512];
            std::snprintf(path, sizeof path, "%s/%08x.bin", folder, from);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(bytes.data(), 1, bytes.size(), f);
                std::fclose(f);
            }
        }
}

// A thread's decrementer, in microseconds of machine time from the time base the machine has given it (-1: none). Read as a
// diagnostic does, nothing moved: dec_counter reads the thread's live time base, which never goes back (tb_seen), and the stall
// watcher reading it through a pause had every thread's time 18 s ahead at play (the clock's anchor the old one till then).
long long core::dec_us(const PPC::core &c) const {
    const u64 deadline = __atomic_load_n(&c.dec_deadline, __ATOMIC_RELAXED);
    if (deadline == ~0ull) return -1;
    const u64 tb = __atomic_load_n(&c.shared->tb, __ATOMIC_RELAXED);
    return deadline > tb ? static_cast<long long>((deadline - tb) * 64 / 3200) : 0; // a tick: 64 machine cycles at 3.2 GHz
}

// Where each thread is and what it was asked, and the deadlines that end turns and sleeps (the stall reports': rt_hitch's and
// XBOX360_STALL_WATCH's), read without locks: a diagnostic.
void core::stall_report(u64 now) {
    // Where each thread is and what it was asked, as this thread sees it (native code keeps most in registers; the block's
    // address only with XBOX360_GUEST_PROFILE).
    for (u32 t = 0; t < THREADS; ++t) {
        const PPC::core &c = threads[t];
        std::fprintf(stderr, "[xbox360 hitch]   t%u at %u, pc %010llx lr %010llx msr %016llx block %08x, ran %llu; asked %d hint %u rung %u asleep %u, "
                             "pending %08x priority %02x, spin %u, slice end %lld us\n",
                     t, free_where[t].load(std::memory_order_relaxed), static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                     static_cast<unsigned long long>(c.regs.msr), c.profile_pc, static_cast<unsigned long long>(c.cycles), PPC::jit::leave_waits(const_cast<PPC::core &>(c)) ? 1 : 0,
                     c.irq_hint, free_bells[t].rung.load(std::memory_order_relaxed), free_bells[t].sleeping.load(std::memory_order_relaxed),
                     IIC::pending(iic.blocks[t]), static_cast<u32>(IIC::priority(iic.blocks[t]) & 0xff), c.spin_yield,
                     core_slice_end[t / 2] ? static_cast<long long>((static_cast<i64>(core_slice_end[t / 2]) - static_cast<i64>(now)) * 1'000'000 / static_cast<i64>(host_clock.counter_hz)) : -1);
        // In the idle loop: the byte it polls (its processor block's +8), which another processor's store hands it work by,
        // and whether this thread is parked on it.
        if (idle_top_of(c.regs.pc) && ram) {
            const u64 ea = c.regs.gpr[13] + 8;
            const translation tr = translate(c.mode64() ? ea : ea & 0xffffffffu, access::read);
            if (tr.what == translation::kind::ram && tr.physical < RAM_SIZE)
                std::fprintf(stderr, "[xbox360 hitch]     t%u's idle byte (r13 %llx + 8, physical %llx) = %02x, parked %d\n", t,
                             static_cast<unsigned long long>(c.regs.gpr[13]), static_cast<unsigned long long>(tr.physical), ram[tr.physical],
                             free_parked[t] ? 1 : 0);
        }
    }
    // Each SATA port's drive: its status, a read the host has not finished (late), a transfer staged and how far it moved, its
    // interrupt line, the bus master's command and status, the transfer's hold (sata_delays); the disc reader's reads asked
    // and over. (Whether a stall is a read stuck in the machine or an interrupt the guest never acted on.)
    for (u32 n = 0; n < 2; ++n) {
        SATA::port &p = n ? sata_hdd : sata_dvd;
        const ATA::core &d = p.drive;
        u32 asked = 0, done = 0;
        if (!n) disc_reads.counts(asked, done);
        std::fprintf(stderr, "[xbox360 hitch]   %s: status %02x late %u, dma pending %d at %zu of %zu, irq %d taken %d seen %d; bus master command %02x "
                             "status %02x; hold due %lld us released %d; interrupt due %lld us; reader asked %u done %u\n",
                     p.name, d.status, static_cast<u32>(d.late), d.dma_pending, d.dma_position, d.dma_data.size(), d.irq, d.irq_taken, p.irq_seen,
                     p.dma.command, p.dma.status,
                     sata_delays[n].due ? static_cast<long long>((static_cast<i64>(sata_delays[n].due) - static_cast<i64>(machine_cycles)) / 3200) : -1,
                     sata_delays[n].released,
                     sata_lines[n].due ? static_cast<long long>((static_cast<i64>(sata_lines[n].due) - static_cast<i64>(machine_cycles)) / 3200) : -1,
                     asked, done);
    }
    // The waits that end a turn or a sleep, as microseconds from now (-1: none): each core's timer and slice end, each
    // thread's decrementer and park; the timeline against the frame's end; the device and GPU threads' places.
    const auto us = [&](u64 at) -> long long {
        return at && at != ~0ull ? static_cast<long long>((static_cast<i64>(at) - static_cast<i64>(now)) * 1'000'000 / static_cast<i64>(host_clock.counter_hz)) : -1;
    };
    const u64 mc = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), fe = free_end.load(std::memory_order_acquire);
    std::fprintf(stderr, "[xbox360 hitch]   timeline %llu, frame end %lld us of machine time away, real time %lld us ahead; device at %u, GPU at %u; "
                         "kicks %llu, taken in place %llu, steps %llu\n",
                 static_cast<unsigned long long>(mc), static_cast<long long>((static_cast<i64>(fe) - static_cast<i64>(mc)) / 3200),
                 static_cast<long long>((static_cast<i64>(rt_machine_at(now)) - static_cast<i64>(mc)) / 3200), free_where[DEVICE].load(std::memory_order_relaxed),
                 free_where[GPUT].load(std::memory_order_relaxed), static_cast<unsigned long long>(free_kicks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(asked_taken.load(std::memory_order_relaxed)), static_cast<unsigned long long>(free_steps.load(std::memory_order_relaxed)));
    for (u32 w = 0; w < CORES; ++w)
        std::fprintf(stderr, "[xbox360 hitch]   core %u: timer %lld us, slice end %lld us; t%u decrementer %lld us park %lld us runnable %d; t%u decrementer %lld us park %lld us runnable %d\n",
                     w, us(core_timer_at[w]), us(core_slice_end[w]), 2 * w, dec_us(threads[2 * w]), us(park_until[2 * w]), core_runnable[2 * w] ? 1 : 0,
                     2 * w + 1, dec_us(threads[2 * w + 1]), us(park_until[2 * w + 1]), core_runnable[2 * w + 1] ? 1 : 0);
}

void core::stall_start() {
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(true, std::memory_order_release);
        m.stall_thread = std::thread([&m] {
            u64 seen = ~0ull, since = m.host_clock.counter(), said = 0;
            while (m.stall_running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const u64 now = m.host_clock.counter(), f = std::atomic_ref<u64>(m.frames).load(std::memory_order_relaxed);
                if (f != seen) {
                    seen = f, since = now, said = 0;
                    continue;
                }
                const u64 ms = (now - since) * 1000 / m.host_clock.counter_hz;
                if (ms < m.stall_watch_ms || (said && now - said < 5 * m.host_clock.counter_hz)) continue;
                said = now;
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xbox360 stall] %s frame %llu has not ended for %llu ms\n", stamp, static_cast<unsigned long long>(f),
                             static_cast<unsigned long long>(ms));
                m.stall_report(now);
            }
        });
        return 0;
    }, this);
}

void core::stall_stop() {
    if (!stall_thread.joinable()) return;
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(false, std::memory_order_release);
        m.stall_thread.join();
        return 0;
    }, this);
}

// A gap between the game's pictures of XBOX360_HITCH_MS or more, logged at the end of the display's frame the next came in: its
// wall-clock time and its length, from switch to switch by the host's clock. (Not from frame end to frame end: a game that
// switches just after the vertical blank would seem to come a refresh late, then a refresh early, with no picture late.) Then what
// was done from the frame's end after the picture before to this one's, whole refreshes: the machine's time, each thread's share of
// it running guest code and its speed (cycles emulated, asleep at 3.2 GHz), the time waiting idle or dropped behind the clock, and
// the render worker's time drawing, jobs, and hand-overs' waits for room in its queue.
void core::rt_hitch(u64 now) {
    const u64 at = switch_at.load(std::memory_order_acquire);
    const u64 fronts = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    const bool switched = at != hitch_switch;
    // A resolve into the surface shown is a picture only where no switch has come for a second.
    const bool resolved = !switched && fronts != hitch_fronts && (!at || (now > at && now - at > host_clock.counter_hz));
    if (!switched && !resolved) {
        // A stall that goes on: said every 5 s, so a hang shows before (or without) the next picture.
        const u64 seconds = hitch_counter && now > hitch_at ? (now - hitch_at) / host_clock.counter_hz : 0;
        if (seconds >= 5 && seconds / 5 > hitch_still && hitch_lines < 2000) {
            hitch_still = seconds / 5;
            ++hitch_lines;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: still no picture after %llu s\n", stamp,
                         static_cast<unsigned long long>(frames), static_cast<unsigned long long>(seconds));
            stall_report(now);
        }
        return;
    }
    hitch_still = 0;
    u64 busy = 0, jobs = 0, queue = 0;
    if (xenos_gpu.cp.renderer.times) xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, busy, jobs, queue);
    const u64 gpu = xenos_gpu.cp.renderer.gpu_busy ? xenos_gpu.cp.renderer.gpu_busy(xenos_gpu.cp.renderer.context) : 0;
    const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), ring_wait = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
    const double hz = static_cast<double>(host_clock.counter_hz);
    const u64 came = switched ? at : now;
    // (Taken only with its switch: one that comes between the two reads is said a frame later, not lost.)
    const u64 longest = switch_gap.exchange(0, std::memory_order_relaxed);
    const u64 ticks = switched && !hitch_by_front ? longest : came > hitch_at ? came - hitch_at : 0;
    const u64 gap = hitch_counter ? static_cast<u64>(static_cast<double>(ticks) / hz * 1e9) : 0;
    // XBOX360_HITCH_FROM=frame: none before it, and 20,000 lines in place of 2,000.
    static const u64 hitch_from = test_env("XBOX360_HITCH_FROM") ? std::strtoull(test_env("XBOX360_HITCH_FROM"), nullptr, 0) : 0;
    if (hitch_counter && gap >= hitch_ns && frames >= hitch_from && hitch_lines < (hitch_from ? 20000u : 2000u)) {
        ++hitch_lines;
        char stamp[16];
        wall_stamp(stamp);
        const double wall = static_cast<double>(now - hitch_counter) / hz;
        std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: no picture for %.0f ms%s; in the %.0f ms of whole frames: machine %.0f ms, idle %.0f ms; render %.0f ms "
                             "busy, %llu jobs, %.0f ms queue waits, ring put off %llu times; threads busy/GHz",
                     stamp, static_cast<unsigned long long>(frames), static_cast<double>(gap) / 1e6, switched ? "" : " (by the frames' ends)", wall * 1e3, static_cast<double>(machine_cycles - hitch_machine) / 3.2e6,
                     static_cast<double>(rt_wait_ticks - hitch_wait) / hz * 1e3,
                     static_cast<double>(busy - hitch_render_busy) / 1e6, static_cast<unsigned long long>(jobs - hitch_render_jobs),
                     static_cast<double>(queue - hitch_render_queue) / 1e6,
                     static_cast<unsigned long long>(xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed) - hitch_holds));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u %.0f%%/%.1f", t,
                         100.0 * static_cast<double>(perf_run_ticks[t].load(std::memory_order_relaxed) - hitch_run[t]) / hz / std::max(wall, 1e-9),
                         PPC::jit::cycle_tally ? static_cast<double>(rt_tally(t, now) - hitch_cycles[t]) / std::max(wall, 1e-9) / 1e9 : 0.0);
        std::fprintf(stderr, "; GPU %.0f ms, ring %.0f ms (%.0f waiting for the renderer); %llu draws, the picture before %llu, %llu of a scene in a row; %.0f ms compiling guest code (%.0f of them blocks at their first run), %llu memory faults (%llu pages mapped)\n", static_cast<double>(gpu - hitch_gpu) / 1e6,
                     static_cast<double>(ring - hitch_ring) / hz * 1e3, static_cast<double>(ring_wait - hitch_ring_wait) / hz * 1e3,
                     static_cast<unsigned long long>(xenos_gpu.cp.draws_done.load(std::memory_order_relaxed) - hitch_draws), static_cast<unsigned long long>(hitch_draws_before),
                     static_cast<unsigned long long>(hitch_scene_run), static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed) - hitch_compile) / 1e6,
                     static_cast<double>(ci.build_ns.load(std::memory_order_relaxed) - hitch_build) / 1e6,
                     static_cast<unsigned long long>(PPC::host_mmu::counters().faults - hitch_faults),
                     static_cast<unsigned long long>(PPC::host_mmu::counters().read_maps + PPC::host_mmu::counters().write_maps - hitch_maps));
    }
    {
        const u64 draws = xenos_gpu.cp.draws_done.load(std::memory_order_relaxed);
        hitch_scene_run = hitch_draws_before >= 150 ? hitch_scene_run + 1 : 0; // (the pictures before the one that ends here)
        hitch_compile = ci.compile_ns.load(std::memory_order_relaxed);
        hitch_build = ci.build_ns.load(std::memory_order_relaxed);
        const auto mmu = PPC::host_mmu::counters();
        hitch_faults = mmu.faults, hitch_maps = mmu.read_maps + mmu.write_maps;
        hitch_draws_before = draws - hitch_draws, hitch_draws = draws;
    }
    hitch_gpu = gpu;
    hitch_ring = ring;
    hitch_ring_wait = ring_wait;
    hitch_counter = now;
    hitch_at = came;
    hitch_switch = at;
    hitch_fronts = fronts;
    hitch_by_front = !switched;
    hitch_machine = machine_cycles;
    hitch_wait = rt_wait_ticks;
    hitch_render_busy = busy;
    hitch_render_jobs = jobs;
    hitch_render_queue = queue;
    hitch_holds = xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed);
    for (u32 t = 0; t < THREADS; ++t) {
        hitch_run[t] = perf_run_ticks[t].load(std::memory_order_relaxed);
        if (PPC::jit::cycle_tally) hitch_cycles[t] = rt_tally(t, now);
    }
}

u32 core::finish_frame() {
    // One frame of the display's: the machine runs to the start of the display's next frame
    // (xenos_gpu.frame_end_after), the schedule its vertical blanks fall on, at the programmed mode's
    // rate or the one set (NTSC's 60000/1001 Hz: 160,160,000 cycles every three frames). The
    // frontend's frame work and its pause happen here, at the frame's end; the frontend is told
    // the rate.
    const u64 period = xenos_gpu.frame_period.load(std::memory_order_acquire);
    if (period != frame_period_ran) {
        frame_period_ran = period;
        pios.display.display.set_fps(3.2e9 * static_cast<double>(period & 0xffff) / static_cast<double>(period >> 16));
    }
    const u64 at = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    run_to = xenos_gpu.frame_end_after(clock_runs_on && frame_at && frame_at < at ? frame_at : at);
    run_cpu(run_to > at ? run_to - at : 0);
    frame_at = run_to;
    run_to = 0;
    ++frames;
    xenos_gpu.cp.frame.store(frames, std::memory_order_relaxed);
    if (xenos_gpu.cp.dumper) xenos_gpu.cp.dumper->frame_ended(frames);
    // XBOX360_RAM_DUMP_AT=trigger,path (a debugging aid): once the trigger file appears, RAM as this frame's end
    // leaves it written to path (once): a frame a watcher picks from the stills, the guest's and resolves' bytes.
    if (static const char *dump_at = test_env("XBOX360_RAM_DUMP_AT"); dump_at && ram) {
        static bool done = false;
        static const std::string trigger = std::string(dump_at).substr(0, std::string(dump_at).find(','));
        static const std::string out = std::string(dump_at).find(',') == std::string::npos ? std::string()
                                                                                         : std::string(dump_at).substr(std::string(dump_at).find(',') + 1);
        if (!done && !out.empty())
            if (FILE *t = std::fopen(trigger.c_str(), "rb")) {
                std::fclose(t);
                done = true;
                if (FILE *f = std::fopen(out.c_str(), "wb")) {
                    const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                    std::fclose(f);
                    std::fprintf(stderr, "[xbox360] frame %llu: RAM written to %s (%zu bytes)\n", static_cast<unsigned long long>(frames), out.c_str(), written);
                }
            }
    }
    if (!title_fixes.empty() && frames == title_fixes_from + 7200 && !title_fixes_made.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xbox360] title %08X: none of its fixes is in its code two minutes after its disc came: another version of it, or that code has not run\n", disc_title_id);
    if (test_env("XBOX360_TRAP")) arm_traps();
    // XBOX360_DROP_AT=frame,address (a test's): the native code that holds the instruction there dropped once, as where the machine
    // puts a call of its own into the guest's code; the word stays. (What a wait loop found at a bad moment costs, at the same moment
    // in every run.)
    if (static const char *const drop = test_env("XBOX360_DROP_AT"); drop) {
        static bool dropped = false;
        const char *const comma = std::strchr(drop, ',');
        if (comma && !dropped && frames >= std::strtoull(drop, nullptr, 0)) {
            PPC::core *const was = running;
            if (!tls_cpu) running = &threads[0];
            const translation t = translate(std::strtoull(comma + 1, nullptr, 16), access::fetch);
            running = was;
            if (t.what == translation::kind::ram && t.physical + 4 <= RAM_SIZE) {
                dropped = true;
                ci.invalidate_word(static_cast<u32>(t.physical));
                std::fprintf(stderr, "[xbox360] frame %llu: the native code of %s dropped (XBOX360_DROP_AT)\n", static_cast<unsigned long long>(frames), comma + 1);
            }
        }
    }
    // XBOX360_PEEK=frame,address:bytes[,address:bytes...] (a debugging aid): at that frame's end each range of guest virtual
    // memory, translated as thread 0 sees it, written to XBOX360_PEEK_DIR (or the working folder) as <address>.bin, to read
    // the code a back chain names (big-endian words, as RAM holds them). A word that does not translate is written as zero
    // (offsets kept). A frame of "trap" peeks at the end of the frame in which XBOX360_TRAP's first reported hit came.
    if (static const char *peek = test_env("XBOX360_PEEK"); peek && ram) {
        static bool done = false;
        static const u64 at = std::strtoull(peek, nullptr, 0);
        if (!done && frames >= (peek[0] == 't' ? trap_hit_frame : at)) {
            done = true;
            const char *dir = test_env("XBOX360_PEEK_DIR");
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            for (const char *p = std::strchr(peek, ','); p; p = std::strchr(p + 1, ',')) {
                char *end{};
                const u64 ea = std::strtoull(p + 1, &end, 16);
                const u64 bytes = end && *end == ':' ? std::strtoull(end + 1, nullptr, 0) : 0x400;
                std::vector<u8> out;
                u64 missing = 0;
                for (u64 a = ea; a < ea + bytes; a += 4) {
                    // Through the page table as the guest's code sees it (its MSR's IR, which a frame's end finds set
                    // more often than DR), then the data side's page walk for pages that refuse a fetch (no-execute data).
                    translation tr = translate(a, access::fetch);
                    if (tr.what == translation::kind::fault) {
                        PPC::core::segment seg;
                        PPC::core::tlb_hit hit;
                        if (cpu().segment_lookup(a, false, seg) && cpu().tlb_translate(seg.vsid, a, seg.shift, false, hit))
                            tr.what = translation::kind::ram, tr.physical = hit.physical;
                    }
                    if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                        out.insert(out.end(), 4, u8{0});
                        missing += 4;
                        continue;
                    }
                    out.insert(out.end(), ram + tr.physical, ram + tr.physical + 4);
                }
                if (missing == out.size()) out.clear();
                char path[600];
                std::snprintf(path, sizeof path, "%s%s%08llx.bin", dir ? dir : "", dir ? "/" : "", static_cast<unsigned long long>(ea));
                if (FILE *f = std::fopen(path, "wb")) {
                    std::fwrite(out.data(), 1, out.size(), f);
                    std::fclose(f);
                }
                std::fprintf(stderr, "[xbox360] frame %llu: peeked %zu bytes at %08llx (%llu not mapped)\n", static_cast<unsigned long long>(frames),
                             out.size(), static_cast<unsigned long long>(ea), static_cast<unsigned long long>(missing));
            }
            running = was;
        }
    }
    // XBOX360_POKE=frame,address:byte[,address:byte...] (a debugging aid, the write beside XBOX360_PEEK): at that frame's
    // end each byte is written to guest virtual memory, translated as thread 0 sees it: an experiment's "what if this
    // flag were set". Straight into RAM, past the write log: for a title's own data, not for what the GPU reads, and
    // not for code that has run (what the JIT compiled from the old bytes runs on: a loop patched at frame 3,000 that
    // had been running since 2,500 went on as it was).
    if (static const char *poke = test_env("XBOX360_POKE"); poke && ram) {
        static bool done = false;
        static const u64 at = std::strtoull(poke, nullptr, 0);
        if (!done && frames >= at) {
            done = true;
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            for (const char *p = std::strchr(poke, ','); p; p = std::strchr(p + 1, ',')) {
                char *end{};
                const u64 ea = std::strtoull(p + 1, &end, 16);
                const u8 value = end && *end == ':' ? static_cast<u8>(std::strtoull(end + 1, nullptr, 0)) : u8{1};
                translation tr = translate(ea, access::read);
                if (tr.what == translation::kind::fault) {
                    PPC::core::segment seg;
                    PPC::core::tlb_hit hit;
                    if (cpu().segment_lookup(ea, false, seg) && cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit))
                        tr.what = translation::kind::ram, tr.physical = hit.physical;
                }
                const bool mapped = tr.what == translation::kind::ram && tr.physical < RAM_SIZE;
                const u8 before = mapped ? ram[tr.physical] : u8{0};
                if (mapped) ram[tr.physical] = value;
                std::fprintf(stderr, "[xbox360] frame %llu: poked %08llx: %02x -> %02x%s\n", static_cast<unsigned long long>(frames),
                             static_cast<unsigned long long>(ea), before, value, mapped ? "" : " (not mapped: nothing written)");
            }
            running = was;
        }
    }
    if (!profile_trigger.empty() && profile_from == ~0ull - 1)
        if (FILE *f = std::fopen(profile_trigger.c_str(), "rb")) {
            std::fclose(f);
            profile_from = frames + 1;
            profile_to = profile_from + profile_count;
        }
    if (!gpu_trace_trigger.empty() && gpu_trace_from == ~0ull - 1)
        if (FILE *f = std::fopen(gpu_trace_trigger.c_str(), "rb")) {
            std::fclose(f);
            gpu_trace_from = frames + 1;
            gpu_trace_to = gpu_trace_from + gpu_trace_count;
            std::fprintf(stderr, "[xbox360] GPU trace from frame %llu\n", static_cast<unsigned long long>(gpu_trace_from));
        }
    if (gpu_trace_to) xenos_gpu.cp.tracing.store(frames >= gpu_trace_from && frames < gpu_trace_to, std::memory_order_relaxed);
    if (stall_watch_ms && frames == 1 && !stall_thread.joinable()) stall_start();
    if (profile_to) {
        if (frames == profile_from) profile_start();
        if (frames == profile_to) profile_stop();
    }
    if (tlb_census_to) {
        if (frames == tlb_census_from) {
            // The census's stack walks read through the calling thread's translation.
            static core *census_machine;
            census_machine = this;
            PPC::tlb_census_peek = [](u64 ea, bool &ok) -> u32 {
                ok = false;
                core &m = *census_machine;
                const translation t = m.translate(ea, access::read);
                if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE || !m.ram) return 0;
                ok = true;
                const u8 *p = m.ram + t.physical;
                return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
            };
            PPC::tlb_census_start();
        }
        if (frames == tlb_census_to) PPC::tlb_census_report();
    }
    // Resolves not waited for in real time; the fixed clock waits at each (its order exact).
    // XBOX360_SYNC_RESOLVES=1: waited for in real time too.
    xenos_gpu.cp.async_resolves.store(real_time && !(sync_resolves && frames >= sync_resolves_from), std::memory_order_relaxed);
    if (real_time && hitch_ns) rt_hitch(host_clock.counter());
    if (real_time && rt_stats_every && frames % rt_stats_every == 0) {
        const u64 now = host_clock.counter();
        // The yield sleeps' and parks' counts at the last stretch's end: taken at the first (which
        // prints nothing), so the first printed stretch counts its own, not those since power-on.
        static std::array<u64, THREADS> yield_ticks_seen{}, yield_sleeps_seen{}, park_ticks_seen{}, park_sleeps_seen{}, park_quick_seen{},
            park_out_seen{};
        if (!rt_stats_counter)
            for (u32 t = 0; t < THREADS; ++t) {
                yield_ticks_seen[t] = yield_sleep_ticks[t], yield_sleeps_seen[t] = yield_sleeps[t];
                park_ticks_seen[t] = park_ticks[t], park_sleeps_seen[t] = park_sleeps[t], park_quick_seen[t] = park_quick[t];
                park_out_seen[t] = park_timeouts[t];
            }
        if (rt_stats_counter) {
            const double wall = static_cast<double>(now - rt_stats_counter) / static_cast<double>(host_clock.counter_hz);
            const double machine = static_cast<double>(machine_cycles - rt_stats_machine) / 3.2e9;
            const double waited = static_cast<double>(rt_wait_ticks - rt_stats_wait) / static_cast<double>(host_clock.counter_hz);
            // The game's frames: the scan-out's surface changing (a flip), or a resolve into the surface
            // it shows (a game that copies each frame into one front buffer), a second of wall time.
            const double flips = static_cast<double>(perf_flips.load(std::memory_order_relaxed) - rt_stats_flips);
            const double fronts = static_cast<double>(xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed) - rt_stats_fronts);
            std::fprintf(stderr,
                         "[xbox360 real time] frame %llu: %.2f s wall, %.2f s machine (%.0f%%), %.2f s waiting idle; %.1f flips a second, "
                         "%.1f resolves into the front buffer\n",
                         static_cast<unsigned long long>(frames), wall, machine, 100.0 * machine / std::max(wall, 1e-9), waited,
                         flips / std::max(wall, 1e-9), fronts / std::max(wall, 1e-9));
            // XBOX360_SHOW_PA=ea[,ea...] (a debugging aid): each address's translation now, as thread 0 would make it (for
            // XBOX360_HW_WATCH, which takes physical addresses), and the doubleword there.
            if (const char *show = test_env("XBOX360_SHOW_PA"); show && *show && ram) {
                for (const char *p = show; *p;) {
                    char *end{};
                    const u64 ea = std::strtoull(p, &end, 16);
                    if (end == p) break;
                    // As each thread would make it (each core's TLB its own).
                    char line[512];
                    int at = std::snprintf(line, sizeof line, "[xbox360] show pa: %08llx:", static_cast<unsigned long long>(ea));
                    for (u32 t = 0; t < THREADS && at < static_cast<int>(sizeof line) - 48; ++t) {
                        PPC::core *was = running, *was_tls = tls_cpu;
                        running = tls_cpu = &threads[t];
                        const translation tr = translate(ea, access::read);
                        running = was, tls_cpu = was_tls;
                        if (tr.what == translation::kind::ram && tr.physical + 4 <= RAM_SIZE)
                            at += std::snprintf(line + at, sizeof line - at, " t%u %08llx=%02x%02x%02x%02x", t, static_cast<unsigned long long>(tr.physical),
                                                ram[tr.physical], ram[tr.physical + 1], ram[tr.physical + 2], ram[tr.physical + 3]);
                        else at += std::snprintf(line + at, sizeof line - at, " t%u none", t);
                    }
                    std::fprintf(stderr, "%s\n", line);
                    p = *end == ',' ? end + 1 : end;
                }
            }
            // The frame-time ring's pictures over the stretch (perf_report's, as the overlay's graph
            // takes them): how many, their mean and longest machine time.
            {
                const u64 seq = shown_seq.load(std::memory_order_acquire);
                const u64 n = std::min<u64>(seq - std::min(rt_stats_shown, seq), perf_report::FRAME_RING);
                double sum = 0, worst = 0;
                // And how many scan-outs each took (1, 2, 3, 4, 5 or more): a game presenting every nth vblank
                // never shows one in fewer (Far Cry 3's cage: 3, so 20 a second at most).
                u64 by[5]{};
                const u64 period = xenos_gpu.frame_period.load(std::memory_order_relaxed);
                const double scan_ms = static_cast<double>(period >> 16) / static_cast<double>(std::max<u64>(period & 0xffff, 1)) / 3.2e6;
                for (u64 i = seq - n; i < seq; ++i) {
                    const double ms = std::bit_cast<float>(shown_ms[i % perf_report::FRAME_RING].load(std::memory_order_relaxed));
                    sum += ms;
                    worst = std::max(worst, ms);
                    if (scan_ms > 0) ++by[std::min<u64>(4, static_cast<u64>(std::max(1.0, ms / scan_ms + 0.5)) - 1)];
                }
                if (n)
                    std::fprintf(stderr, "[xbox360 real time]   shown frames: %llu, mean %.1f ms, longest %.1f ms; by scan-outs: 1 %llu, 2 %llu, 3 %llu, 4 %llu, 5+ %llu\n",
                                 static_cast<unsigned long long>(n), sum / static_cast<double>(n), worst, static_cast<unsigned long long>(by[0]),
                                 static_cast<unsigned long long>(by[1]), static_cast<unsigned long long>(by[2]), static_cast<unsigned long long>(by[3]),
                                 static_cast<unsigned long long>(by[4]));
                rt_stats_shown = seq;
                // The hard disk's use over the stretch (disk_use).
                static u64 disk_was[6]{};
                const u64 disk_now[6] = {disk_used.commands[0].load(), disk_used.commands[1].load(), disk_used.sectors[0].load(),
                                         disk_used.sectors[1].load(), disk_used.accesses.load(), disk_used.ticks.load()};
                if (disk_now[4] != disk_was[4])
                    std::fprintf(stderr, "[xbox360 real time]   hard disk: %llu reads (%.1f MB), %llu writes (%.1f MB), %llu register accesses, %.1f ms in them\n",
                                 static_cast<unsigned long long>(disk_now[0] - disk_was[0]), (disk_now[2] - disk_was[2]) / 2048.0,
                                 static_cast<unsigned long long>(disk_now[1] - disk_was[1]), (disk_now[3] - disk_was[3]) / 2048.0,
                                 static_cast<unsigned long long>(disk_now[4] - disk_was[4]), 1e3 * static_cast<double>(disk_now[5] - disk_was[5]) / static_cast<double>(emu_rdtsc_hz()));
                std::copy(std::begin(disk_now), std::end(disk_now), std::begin(disk_was));
                static u64 disc_was[3]{};
                const u64 disc_now[3] = {disc_used.commands[0].load(), disc_used.sectors[0].load(), disc_used.ticks.load()};
                if (disc_now[0] != disc_was[0])
                    std::fprintf(stderr, "[xbox360 real time]   disc: %llu reads (%.1f MB), %.1f ms in them\n",
                                 static_cast<unsigned long long>(disc_now[0] - disc_was[0]), (disc_now[1] - disc_was[1]) / 2048.0,
                                 1e3 * static_cast<double>(disc_now[2] - disc_was[2]) / static_cast<double>(emu_rdtsc_hz()));
                std::copy(std::begin(disc_now), std::end(disc_now), std::begin(disc_was));
            }
            // Every way out of native code (and the cached interpreter's chains) into C a second, by why, and those that went on in place.
            if (ci_enabled) {
                static u64 ended_was[16]{}, stayed_was[16]{};
                static const char *const names[12] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
                double all = 0;
                char text[2][400]{};
                for (u32 way = 0; way < 2; ++way) {
                    const u64 *const now = way ? ci.stats.went_on : ci.stats.chains_ended;
                    u64 *const was = way ? stayed_was : ended_was;
                    size_t used = 0;
                    for (u32 k = 0; k < 12; ++k) {
                        const double rate = static_cast<double>(now[k] - was[k]) / std::max(wall, 1e-9);
                        was[k] = now[k];
                        if (!way) all += rate;
                        if (rate >= 1 && used < sizeof text[way]) used += static_cast<size_t>(std::snprintf(text[way] + used, sizeof text[way] - used, " %s %.0f", names[k], rate));
                    }
                }
                static u64 modes_was = 0;
                const u64 modes_now = ci.stats.native_modes;
                std::fprintf(stderr, "[xbox360 real time]   left for C, a second: %.0f:%s; went on in place:%s; modes changed natively: %.0f\n", all, text[0],
                             text[1], static_cast<double>(modes_now - modes_was) / std::max(wall, 1e-9));
                modes_was = modes_now;
                if (ci.exit_census) {
                    static u64 ticks_was[2]{};
                    const u64 ticks_now[2] = {ci.stats.go_on_ticks, ci.stats.between_ticks};
                    const auto ms = [&](u32 k) { return 1e3 * static_cast<double>(ticks_now[k] - ticks_was[k]) / static_cast<double>(emu_rdtsc_hz()) / std::max(wall, 1e-9); };
                    std::fprintf(stderr, "[xbox360 real time]   that took, ms a second over the threads: going on in place %.1f, the loop between chains %.1f\n", ms(0), ms(1));
                    std::copy(std::begin(ticks_now), std::end(ticks_now), std::begin(ticks_was));
                }
            }
            // Queued work taken on the hosts that run guest threads (host_work_one): how much, and the longest one piece kept its
            // threads waiting.
            {
                static u64 count_was[THREADS]{}, ticks_was[THREADS]{};
                static double longest_ever = 0;
                static bool longest_ever_job = false;
                static u64 longest_ever_frame = 0;
                char text[400]{};
                size_t used = 0;
                for (u32 w = 0; w < THREADS; ++w) {
                    const u64 count = host_work_count[w].load(std::memory_order_relaxed), ticks = host_work_ticks[w].load(std::memory_order_relaxed);
                    const u64 most = host_work_longest[w].exchange(0, std::memory_order_relaxed);
                    const double longest = 1e3 * static_cast<double>(most >> 1) / static_cast<double>(host_clock.counter_hz);
                    if (count != count_was[w] && used < sizeof text)
                        used += static_cast<size_t>(std::snprintf(text + used, sizeof text - used, " %s %u: %llu, %.2f ms in all, the longest %.2f ms (a %s);", core_mode ? "core" : "thread", w,
                                                                  static_cast<unsigned long long>(count - count_was[w]),
                                                                  1e3 * static_cast<double>(ticks - ticks_was[w]) / static_cast<double>(host_clock.counter_hz), longest,
                                                                  most & 1 ? "shared job" : "compile"));
                    if (longest > longest_ever) longest_ever = longest, longest_ever_job = most & 1, longest_ever_frame = frames;
                    count_was[w] = count;
                    ticks_was[w] = ticks;
                }
                if (used)
                    std::fprintf(stderr, "[xbox360 real time]   queued work on the guest threads' hosts:%s the run's longest %.2f ms (a %s, by frame %llu)\n", text, longest_ever,
                                 longest_ever_job ? "shared job" : "compile", static_cast<unsigned long long>(longest_ever_frame));
                // What the three cores' turn-taking costs: each core's time in its turns less its threads' time in their runs.
                if (core_mode) {
                    static u64 turn_was[CORES]{}, turns_was[CORES]{}, run_was[THREADS]{};
                    char cost[300]{};
                    size_t at = 0;
                    for (u32 w = 0; w < CORES; ++w) {
                        const u64 turn = core_turn_ticks[w].load(std::memory_order_relaxed), turns = core_turns[w].load(std::memory_order_relaxed);
                        u64 run = 0;
                        for (u32 t = 2 * w; t < 2 * w + 2; ++t) {
                            const u64 now = perf_run_ticks[t].load(std::memory_order_relaxed);
                            run += now - run_was[t];
                            run_was[t] = now;
                        }
                        const double in_turns = static_cast<double>(turn - turn_was[w]), outside = std::max(0.0, in_turns - static_cast<double>(run));
                        const double n = static_cast<double>(turns - turns_was[w]);
                        if (at < sizeof cost)
                            at += static_cast<size_t>(std::snprintf(cost + at, sizeof cost - at, " core %u %.0f turns a second, %.2f ms a second outside their runs (%.0f ns a turn);", w,
                                                                    n / std::max(wall, 1e-9), 1e3 * outside / static_cast<double>(host_clock.counter_hz) / std::max(wall, 1e-9),
                                                                    n ? 1e9 * outside / static_cast<double>(host_clock.counter_hz) / n : 0.0));
                        turn_was[w] = turn;
                        turns_was[w] = turns;
                    }
                    std::fprintf(stderr, "[xbox360 real time]   the cores' turns:%s\n", cost);
                }
            }
            // XBOX360_BLOCK_COUNT=1: the instructions each thread got through, the share counted outside native code (what a device
            // access or a yield is charged as well as what is interpreted), and its speed while it ran.
            if (PPC::jit::block_count) {
                static u64 was[THREADS][3]{};
                double all = 0;
                std::fprintf(stderr, "[xbox360 real time]   guest instructions, M/s (cycles counted outside native code, waits and device accesses too; GHz while running):");
                for (u32 t = 0; t < THREADS; ++t) {
                    const u64 is[3] = {threads[t].cycles, threads[t].native_count, perf_run_ticks[t].load(std::memory_order_relaxed)};
                    const double ran = static_cast<double>(is[0] - was[t][0]), native = static_cast<double>(is[1] - was[t][1]);
                    const double seconds = static_cast<double>(is[2] - was[t][2]) / static_cast<double>(host_clock.counter_hz);
                    std::fprintf(stderr, " t%u %.0f (%.1f%%; %.2f)", t, ran / std::max(wall, 1e-9) / 1e6, ran > 0 ? 100.0 * (ran - native) / ran : 0.0,
                                 seconds > 0 ? ran / seconds / 1e9 : 0.0);
                    all += ran;
                    std::copy(std::begin(is), std::end(is), std::begin(was[t]));
                }
                std::fprintf(stderr, "; all %.0f\n", all / std::max(wall, 1e-9) / 1e6);
            }
            // The cycle tally: each thread's cycles emulated over the stretch (its instructions, each
            // device access at its cost, time asleep at the wall clock's rate), GHz of wall against
            // the Xenon's 3.2.
            if (PPC::jit::cycle_tally) {
                std::fprintf(stderr, "[xbox360 real time]   GHz (3.2 keeping up):");
                for (u32 t = 0; t < THREADS; ++t)
                    std::fprintf(stderr, " t%u %.2f", t, static_cast<double>(rt_tally(t, now) - rt_stats_cycles[t]) / std::max(wall, 1e-9) / 1e9);
                std::fprintf(stderr, "\n");
                // The cores' sharing: each thread's share of wall time running guest code (not parked
                // or asleep), each core's with both its threads running (each then has half the core,
                // 1.6 GHz), and each thread's speed against that capacity (the GUI's per-thread figure:
                // 3.2 GHz alone, 1.6 sharing; asleep counts as keeping up).
                const double hz = static_cast<double>(host_clock.counter_hz);
                std::fprintf(stderr, "[xbox360 real time]   SMT: busy");
                for (u32 t = 0; t < THREADS; ++t)
                    std::fprintf(stderr, " t%u %.0f%%", t,
                                 100.0 * static_cast<double>(perf_run_ticks[t].load(std::memory_order_relaxed) - rt_stats_run[t]) / hz / std::max(wall, 1e-9));
                std::fprintf(stderr, "; both busy");
                for (u32 k = 0; k < THREADS / 2; ++k)
                    std::fprintf(stderr, " c%u %.0f%%", k, 100.0 * static_cast<double>(smt_both(k, now) - rt_stats_both[k]) / hz / std::max(wall, 1e-9));
                std::fprintf(stderr, "; speed");
                const u64 whole = static_cast<u64>(static_cast<unsigned __int128>(now) * 3'200'000'000ull / host_clock.counter_hz);
                for (u32 t = 0; t < THREADS; ++t) {
                    const u64 capacity = whole - static_cast<u64>(static_cast<unsigned __int128>(smt_both(t / 2, now)) * 1'600'000'000ull / host_clock.counter_hz);
                    const double share = capacity > rt_stats_capacity[t] ? 100.0 * static_cast<double>(rt_tally(t, now) - rt_stats_cycles[t]) /
                                                                            static_cast<double>(capacity - rt_stats_capacity[t]) : 0.0;
                    std::fprintf(stderr, " t%u %.0f%%", t, share);
                }
                std::fprintf(stderr, "\n");
                // The chip's priority hints (three cores): of each thread's running time, the share at low and at high
                // priority, and its ms a second at low priority in turns whose sibling had work.
                if (core_mode) {
                    std::fprintf(stderr, "[xbox360 real time]   by the chip's priority hints:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        u64 d[3], dw[3], all = 0;
                        for (u32 k = 0; k < 3; ++k) {
                            const u64 v = smt_ticks[t][k].load(std::memory_order_relaxed), vw = smt_wait_ticks[t][k].load(std::memory_order_relaxed);
                            d[k] = v - rt_stats_smt[t][k], dw[k] = vw - rt_stats_smt_wait[t][k];
                            rt_stats_smt[t][k] = v, rt_stats_smt_wait[t][k] = vw;
                            all += d[k];
                        }
                        std::fprintf(stderr, " t%u low %.0f%% high %.0f%% of %.0f ms a second, low with its sibling waiting %.1f ms;", t,
                                     all ? 100.0 * static_cast<double>(d[0]) / static_cast<double>(all) : 0.0,
                                     all ? 100.0 * static_cast<double>(d[2]) / static_cast<double>(all) : 0.0,
                                     1000.0 * static_cast<double>(all) / hz / std::max(wall, 1e-9),
                                     1000.0 * static_cast<double>(dw[0]) / hz / std::max(wall, 1e-9));
                    }
                    std::fprintf(stderr, "\n");
                }
                // The yield sleep: each thread's share of wall time in it, and its sleeps.
                if (yield_ticks || yield_now_ticks) {
                    auto &ticks_seen = yield_ticks_seen, &sleeps_seen = yield_sleeps_seen;
                    std::fprintf(stderr, "[xbox360 real time]   yield sleeps:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        std::fprintf(stderr, " t%u %.0f%% (%llu)", t,
                                     100.0 * static_cast<double>(yield_sleep_ticks[t] - ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(yield_sleeps[t] - sleeps_seen[t]));
                        ticks_seen[t] = yield_sleep_ticks[t];
                        sleeps_seen[t] = yield_sleeps[t];
                    }
                    std::fprintf(stderr, "\n");
                }
                // Poll parks: each thread's share of wall time in them, and their count.
                if (poll_park && poll_count.load(std::memory_order_relaxed)) {
                    std::fprintf(stderr, "[xbox360 real time]   poll parks:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        std::fprintf(stderr, " t%u %.0f%% (%llu)", t,
                                     100.0 * static_cast<double>(poll_park_ticks[t] - poll_park_ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(poll_parks[t] - poll_parks_seen[t]));
                        poll_park_ticks_seen[t] = poll_park_ticks[t];
                        poll_parks_seen[t] = poll_parks[t];
                    }
                    u64 changed = 0, timeouts = 0;
                    for (u32 t = 0; t < THREADS; ++t) changed += poll_changed[t], timeouts += poll_timeouts[t];
                    std::fprintf(stderr, "; %u sites; since the start %llu woken by a store-conditional, %llu by a change, %llu at the limit\n",
                                 poll_count.load(std::memory_order_relaxed),
                                 static_cast<unsigned long long>(poll_store_wakes.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(changed), static_cast<unsigned long long>(timeouts));
                    for (u32 i = 0; i < poll_count.load(std::memory_order_relaxed); ++i) {
                        poll_site &p = poll_sites[i];
                        if (!p.parks.load(std::memory_order_relaxed)) continue;
                        std::fprintf(stderr, "[xbox360 real time]     site %u %08llx%s: %llu parks, %.1f s, ended by store %llu change %llu event %llu limit %llu, longest %.0f us\n",
                                     i, static_cast<unsigned long long>(p.ea), p.pure ? " (pure)" : "", static_cast<unsigned long long>(p.parks.load()),
                                     static_cast<double>(p.ticks.load()) / hz, static_cast<unsigned long long>(p.by_store.load()),
                                     static_cast<unsigned long long>(p.by_change.load()), static_cast<unsigned long long>(p.by_event.load()),
                                     static_cast<unsigned long long>(p.by_limit.load()), static_cast<double>(p.longest.load()) * 1e6 / hz);
                    }
                }
                // Parks (gpu_wait_park): each thread's share of wall time parked, its parks, those that
                // returned at once (an event since it last looked), and those its limit ended.
                if (park_most && park_sites.load(std::memory_order_relaxed)) {
                    auto &ticks_seen = park_ticks_seen, &sleeps_seen = park_sleeps_seen, &quick_seen = park_quick_seen, &out_seen = park_out_seen;
                    std::fprintf(stderr, "[xbox360 real time]   parked:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        if (park_sleeps[t] == sleeps_seen[t] && park_quick[t] == quick_seen[t]) continue;
                        std::fprintf(stderr, " t%u %.0f%% (%llu parks, %llu at once, %llu to the limit)", t,
                                     100.0 * static_cast<double>(park_ticks[t] - ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(park_sleeps[t] - sleeps_seen[t]),
                                     static_cast<unsigned long long>(park_quick[t] - quick_seen[t]),
                                     static_cast<unsigned long long>(park_timeouts[t] - out_seen[t]));
                        ticks_seen[t] = park_ticks[t];
                        sleeps_seen[t] = park_sleeps[t];
                        quick_seen[t] = park_quick[t];
                        out_seen[t] = park_timeouts[t];
                    }
                    std::fprintf(stderr, " (GPU writes: %llu read pointer, %llu packets', %llu late)",
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[0].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[1].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[2].load(std::memory_order_relaxed)));
                    std::fprintf(stderr, " (%llu events: %llu the GPU's memory writes, %llu ends of interrupt, %llu interrupts raised)\n",
                                 static_cast<unsigned long long>(park_events.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[0].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[1].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[2].load(std::memory_order_relaxed)));
                }
            }
        }
        if (PPC::jit::cycle_tally) {
            const u64 whole = static_cast<u64>(static_cast<unsigned __int128>(now) * 3'200'000'000ull / host_clock.counter_hz);
            for (u32 t = 0; t < THREADS; ++t) {
                rt_stats_cycles[t] = rt_tally(t, now);
                rt_stats_run[t] = perf_run_ticks[t].load(std::memory_order_relaxed);
                rt_stats_capacity[t] = whole - static_cast<u64>(static_cast<unsigned __int128>(smt_both(t / 2, now)) * 1'600'000'000ull / host_clock.counter_hz);
            }
            for (u32 k = 0; k < THREADS / 2; ++k) rt_stats_both[k] = smt_both(k, now);
        }
        rt_stats_flips = perf_flips.load(std::memory_order_relaxed);
        rt_stats_fronts = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
        rt_stats_counter = now;
        rt_stats_machine = machine_cycles;
        rt_stats_wait = rt_wait_ticks;
    }
    // XBOX360_PC_SAMPLE=frame: from that frame on, each frame's end prints every thread that is not
    // in the kernel's idle loop (1888: 0x8005F2A0-0x8005F2C0; 17559: 0x8007588C), with its LR and
    // stack pointer. XBOX360_PC_SAMPLE_CHAIN=1 adds each one's back chain, read through that
    // thread's translation while it may be running (a test's: racy, its words may be stale).
    // XBOX360_PARK_STATS=N: every N frames, each thread's slices run and parked, and the machine time
    // skipped with every thread parked.
    if (park_stats_every && frames % park_stats_every == 0) {
        std::fprintf(stderr, "[xbox360 park] frame %llu: skipped %.1f%%;", static_cast<unsigned long long>(frames),
                     100.0 * static_cast<double>(park_skipped) / static_cast<double>(machine_cycles - park_from));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u %llu/%llu", t, static_cast<unsigned long long>(park_stats[t].ran),
                         static_cast<unsigned long long>(park_stats[t].ran + park_stats[t].parked));
        std::fprintf(stderr, " (slices run/started)\n");
        park_stats = {};
        park_skipped = 0;
        park_from = machine_cycles;
    }
    if (hv_trace_from && frames >= hv_trace_from)
        for (auto &c : threads) c.hv_trace = true;
    if (pc_sample_from && frames >= pc_sample_from) {
        static const bool chain = test_env("XBOX360_PC_SAMPLE_CHAIN") != nullptr;
        for (auto &c : threads)
            if ((c.regs.pc < 0x8005f2a0 || c.regs.pc > 0x8005f2c0) && c.regs.pc != 0x8007588c) {
                std::fprintf(stderr, "[xbox360 sample] frame %llu thread %u pc %08llx lr %08llx r1 %08llx\n", static_cast<unsigned long long>(frames),
                             c.regs.pir, static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                             static_cast<unsigned long long>(c.regs.gpr[1]));
                if (chain) {
                    PPC::core *const was = tls_cpu;
                    tls_cpu = &c;
                    print_back_chain(c.regs.gpr[1]);
            print_stack_code_words(c.regs.gpr[1]);
                    tls_cpu = was;
                }
            }
    }
    // Free running, the threads write the GPU's registers meanwhile: scan_out reads them under the
    // machine's lock and draws the picture after it (XBOX360_SCAN_OUT_LOCKED=1: all of it locked).
    static const bool locked = test_env("XBOX360_SCAN_OUT_LOCKED") != nullptr;
    auto &display = pios.display.display;
    // Free running, the picture is drawn by a pool job (a parked worker's, or the machine thread's
    // if none took it by the next frame's end): drawing it on the machine thread held the timeline
    // back (with the threads' own decrementers, 81% of real time against 100% without the drawing).
    // The frontend shows the buffer not being drawn (active_draw_buffer ^ 1): flipped when the
    // job is done, so it sees a picture a frame late, never a half-drawn one.
    // XBOX360_SCAN_OUT_SYNC=1: drawn here, as before.
    static const bool sync = test_env("XBOX360_SCAN_OUT_SYNC") != nullptr;
    if (free_running.load(std::memory_order_acquire) && pool.started && !sync && !locked) {
        // The last picture still being drawn: shown when done, this frame's not drawn (the machine
        // thread does not wait for it). Untaken for four frames (every worker busy): drawn here.
        if (scan_busy.load(std::memory_order_acquire)) {
            if (scan_taken.load(std::memory_order_acquire) || ++scan_waited < 4) return display.active_draw_buffer;
            while (scan_busy.load(std::memory_order_acquire))
                if (!work_one()) emu_cpu_relax();
        }
        if (scan_started) display.active_draw_buffer ^= 1;
        scan_started = true;
        scan_waited = 0;
        scan_taken.store(false, std::memory_order_relaxed);
        scan_busy.store(true, std::memory_order_release);
        submit_shared([this] {
            scan_taken.store(true, std::memory_order_release);
            scan_out();
            scan_busy.store(false, std::memory_order_release);
        });
        return display.active_draw_buffer;
    }
    // Not free running: any job still drawing finished first.
    while (scan_busy.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    if (scan_started) {
        // The last job's picture shown, as the flip after it would have.
        display.active_draw_buffer ^= 1;
        scan_started = false;
    }
    if (locked) {
        const machine_guard guard(*this);
        scan_out();
    } else scan_out();
    display.active_draw_buffer ^= 1;
    return display.active_draw_buffer;
}

// The picture: the scan-out's primary surface as its registers stand at the frame's end. Its pixels
// are 32 bits, B, G, R, A in memory, tiled in 32x32 blocks as the GPU's 2D textures are (libxenon's
// console writes its framebuffer so: console.c console_pset32, used as documentation; its layout is
// XENOS::tiled_offset_2d's). The picture is the CRTC's active area (the output mode: 640x480 in the
// 1888 kernel's boot mode), its pixels from the viewport into the surface's window, through the
// scaler where it is enabled (GPU::core::surface). Not modelled: the colour matrix and gamma, the
// overlay, and when in the frame a flip takes effect.
namespace {
// One output pixel's source taps along an axis: the first source index and the weights (sum 1).
struct taps {
    u32 first{};
    std::vector<float> weight;
};
// The scaler along one axis: `out` pixels from `avail` source pixels, `ratio` source pixels per
// output pixel (2.24 fixed point). Centred, as the 1888 kernel's init values say: +0x65B8 and
// +0x65C8 are (ratio + taps + 1) / 2 in 16.16 for its 10 horizontal and 6 vertical taps
// (+0x6594 0x905: taps less one in bits 8-11 and 0-2), the centred phase for a filter of that many
// taps. Its own filter, the polyphase coefficients written through +0x6578/+0x657C, is not
// applied (their layout has no source): a tent as wide as a source pixel or the ratio, whichever
// is wider, stands in, so a reduction averages what it covers.
std::vector<taps> scale_axis(u32 out, u32 avail, u32 ratio) {
    std::vector<taps> t(out);
    const double r = ratio / 16777216.0, radius = std::max(1.0, r);
    for (u32 o = 0; o < out; ++o) {
        const double centre = (o + 0.5) * r - 0.5;
        const i64 lo = static_cast<i64>(std::floor(centre - radius)) + 1, hi = static_cast<i64>(std::floor(centre + radius));
        std::vector<float> w;
        double sum = 0;
        const i64 first = std::clamp<i64>(lo, 0, avail - 1);
        for (i64 i = lo; i <= hi; ++i) {
            const double weight = std::max(0.0, 1.0 - std::abs(static_cast<double>(i) - centre) / radius);
            const i64 at = std::clamp<i64>(i, 0, avail - 1) - first;
            if (at < 0) continue;
            if (static_cast<size_t>(at) >= w.size()) w.resize(static_cast<size_t>(at) + 1, 0.0f);
            w[static_cast<size_t>(at)] += static_cast<float>(weight);
            sum += weight;
        }
        if (sum > 0)
            for (auto &x : w) x = static_cast<float>(x / sum);
        t[o] = {static_cast<u32>(first), std::move(w)};
    }
    return t;
}
} // namespace

void core::scan_out() {
    auto &display = pios.display.display;
    u32 *out = static_cast<u32 *>(display.output[display.active_draw_buffer]);
    GPU::core::surface s{};
    // The scan-out's registers, which the threads write: under the GPU's lock. The picture is
    // drawn from RAM after it, unlocked (a frame the guest writes meanwhile may tear, as a real
    // scan-out of a buffer being drawn would).
    bool shown;
    {
        // (The registers are under the display's own lock; the GPU's is held through waits for the renderer.)
        std::optional<gpu_guard> guard;
        if (!pictures_at_flip()) guard.emplace(*this);
        picture_flips = flips.load(std::memory_order_acquire), picture_flip_at = flip_at.load(std::memory_order_relaxed);
        shown = ram && xenos_gpu.scanout(s) && s.width && s.height && s.pitch;
    }
    // The picture's size: the CRTC's active area once programmed (a mode of at least 320x240);
    // before that, the surface's window. A mode larger than the output buffer is cut.
    if (shown) {
        u32 w = s.out_width, h = s.out_height;
        if (w < 320 || h < 240) w = s.width, h = s.height;
        w = std::min(w, MAX_PICTURE_WIDTH);
        h = std::min(h, MAX_PICTURE_HEIGHT);
        if (w != display.cur_output_width || h != display.cur_output_height) {
            display.set_visible_area(w, h);
            display.cur_output_width = w;
            display.cur_output_height = h;
            std::fprintf(stderr, "[xbox360] picture now %ux%u (frame %llu)\n", w, h, static_cast<unsigned long long>(frames));
        }
    }
    const u32 out_w = display.cur_output_width, out_h = display.cur_output_height;
    if (shown) {
        xenos_gpu.cp.front_address.store(s.address & 0x1ffff000u, std::memory_order_relaxed);
        xenos_gpu.cp.front_bytes.store(((s.pitch + 31) & ~31u) * ((s.y + s.height + 31) & ~31u) * 4, std::memory_order_relaxed);
        // A new picture: a flip, or a resolve into the buffer on screen (a game that does not flip);
        // one a scan-out however it came. Its machine time since the last: the scan-outs between, each
        // the display's period (cycles at 3.2 GHz).
        bool fresh = false;
        if (s.address != perf_scan_address) {
            perf_scan_address = s.address;
            perf_flips.fetch_add(1, std::memory_order_relaxed);
            fresh = true;
        }
        if (const u64 r = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed); r != shown_front_resolves) {
            shown_front_resolves = r;
            fresh = true;
        }
        if (fresh) {
            const u64 period = xenos_gpu.frame_period.load(std::memory_order_relaxed);
            const double cycles = static_cast<double>(period >> 16) / static_cast<double>(std::max<u64>(period & 0xffff, 1));
            // The first picture only starts the count (no time before it).
            if (shown_started) {
                const u64 seq = shown_seq.load(std::memory_order_relaxed);
                const float ms = static_cast<float>(static_cast<double>(frames - shown_at_frame) * cycles / 3.2e6);
                shown_ms[seq % perf_report::FRAME_RING].store(std::bit_cast<u32>(ms), std::memory_order_relaxed);
                shown_seq.store(seq + 1, std::memory_order_release);
                xenos_gpu.cp.pictures_shown.store(seq + 1, std::memory_order_relaxed);
            }
            shown_started = true;
            shown_at_frame = frames;
        }
    }
    // A test: no picture drawn (the frame counts above kept).
    static const bool no_picture = test_env("XBOX360_NO_SCAN_OUT") != nullptr;
    if (no_picture) return;
    for (u32 y = 0; y < out_h; ++y) std::fill_n(out + static_cast<size_t>(y) * MAX_PICTURE_WIDTH, out_w, 0xff000000u);
    if (!shown) return;
    if ((s.control & 3) != 2) {
        report_unmodelled("xbox360 Xenos GPU", "the scan-out's surface depth (D1GRPH_CONTROL bits 0-1) not 32 bits: not drawn", s.control);
        return;
    }
    // The surface's 32-bit format (D1GRPH_CONTROL bits 8-10; AVIVO's numbering, the Radeon register
    // documentation's): 0 ARGB8888, 1 ARGB2101010 (Halo 3's front buffer, control 0x102). Its 10-bit
    // channels through the 8-bit-indexed lookup table, between neighbouring entries by their low two
    // bits (inferred). The others drawn as ARGB8888, reported.
    const u32 scan_format = (s.control >> 8) & 7;
    if (scan_format == 1)
        report_unmodelled("xbox360 Xenos GPU", "an ARGB2101010 scan-out: each 10-bit channel through the lookup table between its "
                                               "neighbouring 8-bit entries (inferred)");
    else if (scan_format)
        report_unmodelled("xbox360 Xenos GPU", "a scan-out surface format other than ARGB8888 and ARGB2101010 (D1GRPH_CONTROL bits 8-10): "
                                               "drawn as ARGB8888", scan_format);
    report_unmodelled("xbox360 Xenos GPU",
                      "the scan-out: the primary surface (+0x6110) drawn at each frame's end, 32 bits a pixel, tiled (libxenon's layout), "
                      "through the viewport and the scaler (a tent filter, not its own coefficients), inside black borders (+0x6044-0x6050: "
                      "inferred, their colour not modelled); no colour matrix, gamma or overlay");
    if (s.border_top != s.border_bottom || s.border_left || s.border_right)
        report_unmodelled("xbox360 Xenos GPU", "scan-out borders other than equal above and below (+0x6044, +0x6048): which is the top, and +0x604C/+0x6050 "
                          "as left and right, are guesses", s.border_left | s.border_right << 16);
    // Printed where the surface's shape changes, or its address is neither of the last two shown (a
    // double buffer's flips are not).
    if ((s.address != shown_surface.address && s.address != flipped_from) || s.pitch != shown_surface.pitch || s.width != shown_surface.width ||
        s.height != shown_surface.height || s.x != shown_surface.x || s.y != shown_surface.y || s.view_x != shown_surface.view_x ||
        s.view_y != shown_surface.view_y || s.scaled != shown_surface.scaled || s.h_ratio != shown_surface.h_ratio ||
        s.v_ratio != shown_surface.v_ratio || s.out_width != shown_surface.out_width || s.out_height != shown_surface.out_height ||
        s.border_left != shown_surface.border_left || s.border_right != shown_surface.border_right || s.border_top != shown_surface.border_top ||
        s.border_bottom != shown_surface.border_bottom)
        std::fprintf(stderr,
                     "[xbox360] scan-out: surface %08x, pitch %u, %ux%u at (%u, %u), control %08x; viewport at (%u, %u); %s %.4f x %.4f; "
                     "mode %ux%u, borders %u %u %u %u (frame %llu)\n",
                     s.address, s.pitch, s.width, s.height, s.x, s.y, s.control, s.view_x, s.view_y, s.scaled ? "scaled" : "unscaled",
                     s.h_ratio / 16777216.0, s.v_ratio / 16777216.0, s.out_width, s.out_height, s.border_left, s.border_right, s.border_top,
                     s.border_bottom, static_cast<unsigned long long>(frames));
    if (s.address != shown_surface.address) flipped_from = shown_surface.address;
    shown_surface = s;
    // The picture's shape: the source's (its pixels square) where the scaler is on, else the mode's.
    {
        u64 aw = out_w, ah = out_h;
        if (s.scaled && s.h_ratio && s.v_ratio) aw = u64{out_w} * s.h_ratio >> 12, ah = u64{out_h} * s.v_ratio >> 12;
        const u64 g = std::gcd(aw, ah);
        if (g && aw / g <= 0xffff && ah / g <= 0xffff) display.set_physical_aspect(static_cast<u32>(aw / g), static_cast<u32>(ah / g));
    }
    const u64 base = s.address & (RAM_SIZE - 1);
    // The picture: the active area less the borders (none where they leave no picture); black round it.
    u32 pic_x = 0, pic_y = 0, pic_w = out_w, pic_h = out_h;
    if (s.border_left + s.border_right < out_w && s.border_top + s.border_bottom < out_h) {
        pic_x = s.border_left, pic_y = s.border_top;
        pic_w = out_w - s.border_left - s.border_right, pic_h = out_h - s.border_top - s.border_bottom;
    }
    // Composed on the GPU where a renderer is attached (XENOS::present_request), from the renderer's
    // own copy of the surface's memory where it holds one, else RAM's bytes: a frontend that shows
    // the renderer's image takes nothing here; one that wants pixels gets the newest composed
    // picture (free running not waited for: a frame or two behind; else this frame's).
    // XBOX360_CPU_SCAN_OUT=1: drawn from RAM here, as before.
    static const bool cpu_scan = test_env("XBOX360_CPU_SCAN_OUT") != nullptr;
    if (!cpu_scan && xenos_gpu.cp.renderer.present) {
        XENOS::present_request r{};
        picture_request(s, r);
        r.flips = picture_flips, r.flip_at = picture_flip_at;
        // Every picture is a flip's, by one rule (flip_catcher). What the surface shows now is one of: its flip's picture,
        // unchanged (nothing to do); something else in a field that has its picture (the next field's: looked at again then,
        // where no flip has come); a picture of its own made without a flip, the same memory through another colour table or
        // window (a fade): that change is a flip, and its picture kept as a flip's is; or a surface in RAM, whose writes are not
        // followed: composed for the field, not known to be new, so it takes no flip's place.
        bool there = false;
        if (pictures_at_flip()) {
            bool changed = false;
            {
                const std::lock_guard held(swaps_lock);
                for (auto &k : swaps) {
                    if (!k.bytes || k.address != r.address) continue;
                    const bool same = k.r.same_picture(r), current = swap_current(k);
                    there |= same && current;
                    changed |= !same;
                }
            }
            if (flip_catcher::field f{}; !there && xenos_gpu.field_at(rt_machine_at(host_clock.counter()), f)) {
                const std::lock_guard held(catcher_lock);
                there = catcher.has_picture(f);
                if (there) left_to_flip.fetch_add(1, std::memory_order_relaxed);
                else r.due = steady_at(std::max(rt_machine_at(host_clock.counter()), catcher.soft(f)));
            }
            if (!there && changed) {
                flipped(r, false);
                const std::lock_guard held(swaps_lock);
                for (auto &k : swaps)
                    if (k.bytes && k.address == r.address) {
                        const bool current = swap_current(k);
                        k.r = r;
                        r.ticket = k.ticket = current ? ++tickets : 0;
                    }
                shown_changed.fetch_add(1, std::memory_order_relaxed);
            } else if (!there) shown_from_ram.fetch_add(1, std::memory_order_relaxed);
        }
        // (Where the renderer is so far behind that it has no room for another picture, the last one stays shown. Drawn from RAM
        // instead until 2026-12-27, the kept resolve waited for with every batch before it: Just Cause 2's opening stood still
        // for 230-280 ms at its cuts. So still on a fixed clock, where each frame's own picture is what counts.)
        const auto made = there ? XENOS::present_result::queued : xenos_gpu.cp.renderer.present(xenos_gpu.cp.renderer.context, r);
        if (made == XENOS::present_result::queued || (made == XENOS::present_result::full && free_running.load(std::memory_order_acquire))) {
            if (!frontend_shows_renderer_display.load(std::memory_order_relaxed))
                xenos_gpu.cp.renderer.take_picture(xenos_gpu.cp.renderer.context, out, MAX_PICTURE_WIDTH, out_w, out_h,
                                                   !free_running.load(std::memory_order_acquire));
            return;
        }
    }
    // From RAM here: a resolve kept on the GPU there put in first.
    settle_kept(static_cast<u32>(base), static_cast<u32>(std::min<u64>(u64{(s.pitch + 31) & ~31u} * ((s.y + s.height + 31) & ~31u) * 4, RAM_SIZE)));
    u32 *const picture = out + static_cast<size_t>(pic_y) * MAX_PICTURE_WIDTH + pic_x;
    // The source: the window from the viewport's start to its end.
    const u32 src_x = s.view_x, src_y = s.view_y;
    const u32 avail_w = s.width > src_x ? s.width - src_x : 0, avail_h = s.height > src_y ? s.height - src_y : 0;
    if (!avail_w || !avail_h) return;
    // Each pixel through the display's lookup table (xbox360_gpu.h core::lut), 10 bits to 8.
    std::array<u32, GPU::core::LUT_ENTRIES> lut{};
    xenos_gpu.lut_copy(lut);
    std::array<u8, 3 * GPU::core::LUT_ENTRIES> lut8{};
    for (u32 n = 0; n < GPU::core::LUT_ENTRIES; ++n)
        for (u32 c = 0; c < 3; ++c) lut8[3 * n + c] = static_cast<u8>((((lut[n] >> (20 - 10 * c)) & 1023) * 255 + 511) / 1023);
    // ARGB2101010: each 10-bit value between its two entries.
    std::vector<u8> lut10;
    if (scan_format == 1) {
        lut10.resize(3 * 1024);
        for (u32 v = 0; v < 1024; ++v)
            for (u32 c = 0; c < 3; ++c) {
                const u32 i = v >> 2, j = std::min<u32>(i + 1, GPU::core::LUT_ENTRIES - 1), f = v & 3;
                const u32 a = (lut[i] >> (20 - 10 * c)) & 1023, b = (lut[j] >> (20 - 10 * c)) & 1023;
                lut10[3 * v + c] = static_cast<u8>(((a * (4 - f) + b * f) * 255 + 2046) / 4092);
            }
    }
    const auto pixel = [this, base, &s, &lut8, &lut10](u32 x, u32 y) -> u32 {
        const u64 at = base + 4ull * XENOS::tiled_offset_2d(s.x + x, s.y + y, s.pitch, 2);
        if (at + 4 > RAM_SIZE) return 0xff000000u;
        const u8 *p = ram + at;
        if (!lut10.empty()) {
            const u32 w = u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24;
            return 0xff000000u | u32{lut10[3 * ((w >> 20) & 1023)]} << 16 | u32{lut10[3 * ((w >> 10) & 1023) + 1]} << 8 | lut10[3 * (w & 1023) + 2];
        }
        return 0xff000000u | u32{lut8[3 * p[2]]} << 16 | u32{lut8[3 * p[1] + 1]} << 8 | lut8[3 * p[0] + 2];
    };
    std::vector<std::function<void()>> jobs;
    if (!s.scaled || !s.h_ratio || !s.v_ratio) {
        // 1:1 from the viewport's start.
        const u32 width = std::min(pic_w, avail_w), height = std::min(pic_h, avail_h);
        for (u32 y = 0; y < height; y += 48)
            jobs.push_back([&, y] {
                for (u32 r = y; r < std::min(y + 48, height); ++r)
                    for (u32 x = 0; x < width; ++x) picture[static_cast<size_t>(r) * MAX_PICTURE_WIDTH + x] = pixel(src_x + x, src_y + r);
            });
        run_shared(std::move(jobs));
        return;
    }
    // Scaled: the source the taps reach, read once; then across, then down.
    const std::vector<taps> across = scale_axis(pic_w, avail_w, s.h_ratio), down = scale_axis(pic_h, avail_h, s.v_ratio);
    const u32 used_w = std::min(avail_w, across.back().first + static_cast<u32>(across.back().weight.size()));
    const u32 used_h = std::min(avail_h, down.back().first + static_cast<u32>(down.back().weight.size()));
    scan_source.resize(static_cast<size_t>(used_w) * used_h);
    scan_across.resize(static_cast<size_t>(pic_w) * used_h * 3);
    for (u32 y = 0; y < used_h; y += 48)
        jobs.push_back([&, y] {
            for (u32 r = y; r < std::min(y + 48, used_h); ++r) {
                u32 *row = scan_source.data() + static_cast<size_t>(r) * used_w;
                for (u32 x = 0; x < used_w; ++x) row[x] = pixel(src_x + x, src_y + r);
                float *to = scan_across.data() + static_cast<size_t>(r) * pic_w * 3;
                for (u32 o = 0; o < pic_w; ++o) {
                    const taps &t = across[o];
                    float c[3]{};
                    for (size_t k = 0; k < t.weight.size(); ++k) {
                        const u32 v = row[std::min<u32>(t.first + static_cast<u32>(k), used_w - 1)];
                        c[0] += t.weight[k] * static_cast<float>((v >> 16) & 255);
                        c[1] += t.weight[k] * static_cast<float>((v >> 8) & 255);
                        c[2] += t.weight[k] * static_cast<float>(v & 255);
                    }
                    to[3 * o] = c[0], to[3 * o + 1] = c[1], to[3 * o + 2] = c[2];
                }
            }
        });
    run_shared(std::move(jobs));
    jobs.clear();
    for (u32 y = 0; y < pic_h; y += 48)
        jobs.push_back([&, y] {
            for (u32 o = y; o < std::min(y + 48, pic_h); ++o) {
                const taps &t = down[o];
                u32 *row = picture + static_cast<size_t>(o) * MAX_PICTURE_WIDTH;
                for (u32 x = 0; x < pic_w; ++x) {
                    float c[3]{};
                    for (size_t k = 0; k < t.weight.size(); ++k) {
                        const float *from = scan_across.data() + (static_cast<size_t>(std::min<u32>(t.first + static_cast<u32>(k), used_h - 1)) * pic_w + x) * 3;
                        c[0] += t.weight[k] * from[0], c[1] += t.weight[k] * from[1], c[2] += t.weight[k] * from[2];
                    }
                    const auto byte = [](float v) { return static_cast<u32>(std::clamp(v + 0.5f, 0.0f, 255.0f)); };
                    row[x] = 0xff000000u | byte(c[0]) << 16 | byte(c[1]) << 8 | byte(c[2]);
                }
            }
        });
    run_shared(std::move(jobs));
}

u32 core::step_master(u32 cycles) {
    run_cpu(cycles);
    return 0;
}

void core::get_framevars(framevars &out) {
    out = {};
    out.master_frame = frames;
    out.master_cycle = machine_cycles;
}

// A wired controller in the first front USB port from power-on, as a console is played: the
// dashboard's first-run setup waits for one.
bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    const hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller = catalog.find_device_type({"xbox360.controller"});
    if (!controller) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "xbox360.controller";
        error.message = "Xbox 360 controller type is not registered";
        return false;
    }
    device_instance *pad = session.create_independent_device(*controller, 0, error);
    return pad && session.attach(root_device_id, {"usb.front.1"}, pad->id, {"usb"}, DR_attached, error);
}

// The settings options, applied at power-on (core::reset) and when changed before the first frame.
void core::option_changed(const char *key, i32 value) {
    if (!std::strcmp(key, "xbox360_timing")) {
        if (timing_forced) return;
        const bool wanted = value == 1;
        if (wanted != real_time) {
            if (!wanted) free_stop();
            real_time = wanted;
            if (real_time) real_time_start();
            std::fprintf(stderr, "[xbox360] timing now %s (frame %llu)\n", real_time ? "real time" : "fixed",
                         static_cast<unsigned long long>(frames));
        }
        return;
    }
    if (!std::strcmp(key, "xbox360_refresh")) {
        refresh_choice = value;
        apply_refresh();
        return;
    }
    if (!std::strcmp(key, "xbox360_drive_timing")) {
        if (value >= 0 && value <= 2) drive_timing_option = value;
        apply_drive_timing();
        return;
    }
    if (!std::strcmp(key, "xbox360_unready_draws")) {
        if (value >= 0 && value <= 1) xenos_gpu.cp.leave_out_unready.store(value == 1, std::memory_order_relaxed);
        return;
    }
    if (!std::strcmp(key, "xbox360_poll_park")) {
        if (value >= 0 && value <= 1) poll_park_option = value;
        apply_poll_park();
        return;
    }
    static constexpr struct { const char *key; i32 console_settings::*field; i32 last; } settings[] = {
        {"xbox360_settings", &console_settings::apply, 1},
        {"xbox360_language", &console_settings::language, 10},
        {"xbox360_time_zone", &console_settings::time_zone, 1},
        {"xbox360_video", &console_settings::video, 2},
        {"xbox360_sign_in", &console_settings::sign_in, 1},
        {"xbox360_start_up", &console_settings::start_up, 2}};
    for (const auto &setting : settings)
        if (!std::strcmp(key, setting.key) && value >= 0 && value <= setting.last) {
            console_options.*setting.field = value;
            if (!frames && firmware_ready) apply_console_options();
        }
}

// The poll park on or off (its option, and what this machine allows). On: the store-conditional wake
// wired, before any code is built where it is on from the start (code built while it was off has no wake
// call: its parks end at their word's look, every poll_check, until the machine starts again). Off: no
// thread parks from then on; native code's wake calls stay, inert (nothing parked).
void core::apply_poll_park() {
    const bool was = poll_park;
    poll_park = poll_park_allowed && poll_park_option;
    if (poll_park && PPC::store_wake_ctx != this) {
        PPC::store_wake_ctx = this;
        PPC::store_wake = [](void *self, u64 ea) { static_cast<core *>(self)->poll_store_wake(ea); };
        PPC::store_wake_mask = &poll_parked;
    } else if (!poll_park && !frames && PPC::store_wake_ctx == this) {
        // Off before the machine runs: no wake calls built at all (a test of the machine without them).
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    if (was != poll_park && frames) std::fprintf(stderr, "[xbox360] poll park %s\n", poll_park ? "on" : "off");
}

void core::apply_drive_timing() {
    const i32 was = drive_timing_mode;
    drive_timing_mode = title_drive_timing >= 0 ? title_drive_timing : drive_timing_option;
    static const char *const names[3] = {"instant", "fast", "realistic"};
    if (drive_timing_mode != was)
        std::fprintf(stderr, "[xbox360] DVD timing %s%s\n", names[drive_timing_mode], title_drive_timing >= 0 ? " (the title's)" : "");
}

// The display's rate ("xbox360_refresh"): 0 the programmed mode's (NTSC's 60000/1001 Hz, PAL's 50),
// 1 59.94 Hz (60000/1001), 2 60 Hz, 3 50 Hz, in frame lengths of 3.2 GHz cycles; set at once, the
// display's frames restarted there. XBOX360_REFRESH (Hz, a decimal or a fraction such as 60000/1001)
// sets any rate in its place.
void core::apply_refresh() {
    u64 num = 0, den = 0;
    switch (refresh_choice) {
    case 1: num = GPU::core::NTSC_FRAME_NUM, den = GPU::core::NTSC_FRAME_DEN; break;
    case 2: num = 160'000'000, den = 3; break;
    case 3: num = GPU::core::PAL_FRAME_NUM, den = GPU::core::PAL_FRAME_DEN; break;
    default: break;
    }
    if (const char *env = test_env("XBOX360_REFRESH")) {
        // Hz as a fraction a/b (b 1 for a decimal, its digits after the point as a power of ten):
        // a frame of 3.2e9 * b / a cycles, reduced.
        char *end{};
        u64 a = std::strtoull(env, &end, 10), b = 1;
        if (*end == '/') b = std::strtoull(end + 1, &end, 10);
        else if (*end == '.')
            for (const char *d = end + 1; *d >= '0' && *d <= '9' && b < 1'000'000; ++d) a = a * 10 + static_cast<u64>(*d - '0'), b *= 10;
        if (a && b && a <= 1000 * b) {
            num = 3'200'000'000ull * b;
            den = a;
            const u64 g = std::gcd(num, den);
            num /= g, den /= g;
            while (den >= 65536) num = (num + 1) / 2, den /= 2; // too fine a fraction: near enough
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: a frame of %llu/%llu cycles, %.6f Hz\n", env,
                         static_cast<unsigned long long>(num), static_cast<unsigned long long>(den), 3.2e9 * den / num);
        } else {
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: not a rate in Hz (a number up to 1000, or a fraction a/b): ignored\n", env);
        }
    }
    xenos_gpu.set_rate(num, den);
}

// The options' settings written into the flash's MobileB.dat (xbox360_settings.cpp), where the
// kernel reads them, with the dashboard's first-run setup marked done.
void core::apply_console_options() {
    // The cable: component (HD) or composite (libxenon's codes 0Ch and 57h; the kernel's type in
    // bits 2-4), whatever the settings choice.
    smc.av_pack = console_options.video == 0 ? 0x0c : 0x57;
    host_time_zone zone{};
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const bool zone_known = query_host_time_zone(local.tm_year + 1900, zone);
    char language[3]{};
    const bool language_known = query_host_language(language);
    console_options.profile = console_options.sign_in == 1 ? drive_profile() : 0;
    char why[200];
    if (!apply_console_settings(nand_physical, nand, console_options, zone_known ? &zone : nullptr,
                                language_known ? language : nullptr, why, sizeof why) &&
        why[0])
        std::fprintf(stderr, "[xbox360] settings not written: %s\n", why);
}

} // namespace XBOX360
