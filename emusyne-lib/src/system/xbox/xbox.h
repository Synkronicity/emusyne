#pragma once
#include <functional>
#include <array>
#include <cstdio>
#include <condition_variable>
#include <mutex>
#include <atomic>
#include <string_view>
#include <thread>
#include "helpers/console_diagnostics.h"
#include "xbox_ht.h"
#include "xbox_ide.h"
#include "xbox_ata.h"
#include "component/misc/ata/optical_timing.h"
#include "xbox_net.h"
#include "component/net/link.h"
#include "xbox_usb.h"
#include "component/usb/ohci.h"
#include "usb/controller.h"
#include "xbox_audio.h"
#include "apu/apu.h"
#include "xbox_aci.h"
#include "xbox_agp.h"
#include "helpers/sys_interface.h"
#include "component/gpu/nvxx/nvxx.h"
#include "component/timing/dynamic_clock.h"
#include "component/timing/dynamic_host.h"
#include "component/timing/dynamic_service.h"
#include "component/timing/split_clock.h"
#include "xbox_nv2a_pci.h"
#include "xbox_smc.h"
#include "xbox_eeprom.h"
#include "xbox_titles.h"
#include "component/cpu/x86/x86.h"
#include "component/misc/uart8250/uart8250.h"
#include "component/misc/pic8259/pic8259.h"
#include "component/misc/mc146818/mc146818.h"
#include "component/misc/pit8254/pit8254.h"
#include "helpers/better_irq_multiplexer.h"
#include <array>
#include <span>
#include <vector>

#ifndef XBOX_BOOT_DIAG
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#define XBOX_BOOT_DIAG 1
#else
#define XBOX_BOOT_DIAG 0
#endif
#endif

namespace XBOX {
enum class access_kind : u8 { memory_read, memory_write, io_read, io_write, device_transfer, smc_boot, cpu_config, pm_event, dsp_execution, voice_execution };
struct stop_record {
    bool valid{};
    access_kind kind{};
    u32 address{}, value{}, eip{}, cr0{}, cr3{}, cr4{};
    u16 cs{};
    u8 width{};
};
#if XBOX_BOOT_DIAG
enum class event_kind : u8 { reset, io_read, io_write, post, serial, unsupported, checkpoint, fault };
struct boot_event {
    u64 cycle{}, repeats{1};
    u32 eip{}, address{}, value{};
    u16 cs{};
    u8 width{};
    event_kind kind{};
};
struct boot_capture {
    static constexpr size_t capacity = 2048;
    std::array<boot_event, capacity> events{};
    size_t size{};
    u64 dropped{};
    std::array<u8, 16384> serial{};
    size_t serial_size{};
    u64 serial_dropped{};
    const boot_event &at(size_t index) const { return events[(dropped + index) % capacity]; }
    void append(boot_event event);
    void transmit(u8 byte);
};
#endif

struct core final : jsm_system {
    explicit core(const system_config &config);
    ~core() override;
    bool install_aperture();
    void (*media_inserted)(core &){};
    u8 *ram_data() { return shared_ram ? shared_ram : ram.data(); }
    const u8 *ram_data() const { return shared_ram ? shared_ram : ram.data(); }
    u8 *host_ram_data() { return host_ram ? host_ram : ram_data(); }
    alignas(4096) u8 service_checkpoint[4096]{};
    X86::core<X86::v80686_p3> cpu;
    [[nodiscard]] u8 *checkpoint_page() {
        return service_checkpoint + sizeof service_checkpoint == reinterpret_cast<u8 *>(&cpu) ? service_checkpoint : nullptr;
    }
    static constexpr u32 ram_size = 64 * 1024 * 1024;
    static constexpr u32 dram_window_size = 128 * 1024 * 1024;
    // Unpopulated upper bank: no storage.
    static constexpr u8 absent_ram_byte = 0xff;
    std::vector<u8> ram;
    std::vector<u8> flash;
    std::array<u8, 512> mcpx{};
    bool firmware_ready{}, mcpx_visible{true};
    bool chain_unavailable{};
    bool serial_enabled{};
    bool honest_fences{};
    u8 forced_fences{};
    void apply_fence_policy();
    UART8250::core uart;
    std::array<PIC8259::core, 2> pic;
    PIT8254::core pit;
    std::array<u64, 3> pit_observed{};
    static constexpr u64 pit_hz = 1'125'000;
    void advance_pit(u64 now);
    u64 pit_deadline() const;
    MC146818::core rtc;
    struct { u64 epoch{}, observed{}, update_due{32768}; bool nmi_disabled{}; } rtc_clock;
    // The CPU counts its own ticks, hundredths of a 733 MHz cycle.
    static constexpr u64 timing_hz = TIMING::split_clock::board_hz;
    static constexpr u64 cpu_tick_hz = 73'300'000'000ull;
    void advance_gpu(u64 now);
    u64 gpu_deadline() const;
    void advance_rtc(u64 now);
    u64 rtc_deadline() const;
    void set_irq(u8 irq, bool asserted); // IRQ2 is internal cascade
    u8 acknowledge_irq();
    enum class irq_source : u8 { gpu, usb0, usb1, nic, apu, aci, ide, sci, smbus, count };
    void set_device_irq(irq_source source, bool asserted);
    void latch_pm_event(u16 events);
    void latch_pm_fixed_event(u16 events);
    // The SMC's interrupt: its reasons latch and EXTSMI# (GPE0 status bit 1) raises SCI.
    void raise_smc_interrupt(u8 reasons);
    void move_tray(bool open);
    static constexpr u64 pm_timer_hz = 3'375'000;
    void advance_pm_timer(u64 now);
    u64 pm_deadline() const;
    struct { u32 external{}, internal{}, system{}; } irq_routes;
    IRQ_multiplexer_b device_irqs{static_cast<u8>(irq_source::count)};
    u64 irq_source_asserts[static_cast<u8>(irq_source::count)]{};
    struct irq_pin { IRQ_multiplexer_b mux{1 + static_cast<u8>(irq_source::count)}; };
    std::array<irq_pin, 16> irq_pins;
    u32 pci_address{};
    u32 lpc_bar{1};
    u16 lpc_command{};
    struct { u8 value{}; bool written{}; } lpc_control81;
    HT::endpoint host_link, lpc_link;
    // AT-compatible NMI source controls.
    struct { u8 disable{}, status{}; } legacy_nmi;

    struct { u32 control_6c{}, aperture_control{}; u8 written{}; } host_boot;
    // 60/B4 are read before being written.
    static constexpr std::array<u8, 5> lpc_boot_offsets{0x4c, 0x60, 0x9c, 0xb4, 0x8c};
    struct { std::array<u32, 5> controls{}; u8 written{}; } lpc_boot;
    static constexpr std::array<u8, 4> dram_boot_offsets{0x40, 0x44, 0x5c, 0x6c};
    struct { std::array<u32, 4> controls{}; u8 written{}; } dram_pci;
    // Firmware uses these ordinary PCI interrupt-line bytes as RAM-test
    // scratch storage before the live OHCI functions are configured.
    std::array<USB::pci_config, 2> usb_pci;
    std::array<::USB::OHCI::core, 2> usb;
    bool usb_memory_offset(u32 address, u32 width, u8 &unit, u32 &offset) const;
    void update_usb_irq(u8 unit);
    // Each operational controller runs a frame every millisecond.
    static bool bus_master_read(void *opaque, u32 address, void *data, u32 size);
    static bool bus_master_write(void *opaque, u32 address, const void *data, u32 size);
    ::USB::OHCI::memory usb_memory();
    u64 usb_deadline() const;
    void advance_usb(u64 now);
    // Its HcControl may start or stop the controller's frames.
    void usb_state_changed(u8 unit, bool was_operational);
    // The launch console's internal USB daughterboard: a four-port hub on USB0's root port 1,
    // whose ports 3, 4, 1 and 2 are the front controller ports 1-4.
    ::USB::hub internal_hub{0x045e, 0x0287, 4, 0, false};
    static constexpr std::array<std::string_view, 4> controller_port_ids{"controller.1", "controller.2", "controller.3", "controller.4"};
    std::array<USB::controller_port, 4> controller_ports{};
    bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) override;
    struct { std::array<u32, 3> bars{1, 1, 1}; u16 command{}; } smbus_pci;
    IDE::pci_config ide_pci;
    IDE::channel ata;
    NVNET::pci_config net_pci;
    NVNET::mac net;
    NET::link nic_link;
    NET::link *network_link() override { return &nic_link; }
    std::atomic<i32> network_request{-1};
    u8 network_mode{};
    NVNET::mac::memory nic_memory();
    void nic_transmit();
    void advance_nic();
    void apply_network_request();
    AUDIO::aci_pci_config aci_pci;
    AUDIO::apu_pci_config apu_pci;
    APU::core apu;
    ACI::core aci;
    bool aci_memory_offset(u32 address, u32 width, u32 &offset) const;
    bool aci_io_offset(u16 port, u32 width, u32 &offset) const;
    void update_aci_irq();
    bool service_aci();
    void advance_aci(u64 now);
    u64 aci_deadline() const;
    bool aci_apu_fed{};
    struct { i16 left{}; bool have_left{}; } aci_tap_pair;
    void aci_tap(u32 physical, const u8 *bytes, u32 count);
    [[nodiscard]] bool aci_pcm_ring_contains(u32 physical, u32 bytes) const;
    bool service_apu();
    bool service_front_end(u64 now);
    bool front_end_pass();
    bool process_voice_frame();
    void publish_voice_frame();
    bool apu_hold_frame(u64 step);
    u64 apu_frame_deadline() const;
    bool walk_idle_voices(bool fresh);
    struct { std::FILE *bins{}, *out{}; u64 first{}, last{}, pushed{}; bool checked{}; } bin_dump;
    void dump_voice_frame();
    void dump_audio(f32 left, f32 right);
    bool bootstrap_apu();
    void advance_apu(u64 now);
    bool service_apu_dma(APU::DSP::core &dsp, u64 now);
    u64 apu_deadline() const;
    bool apu_memory_offset(u32 address, u32 width, u32 &offset) const;
    struct apu_thread_t {
        std::atomic<bool> async{};
        std::atomic<bool> walking{};
        u64 halt_waits{}, halt_wait_ticks{}, broken_lists{}, fe_syncs{}, fe_sync_ticks{}, fe_sync_gave_up{};
        u32 fe_deepest{};
        bool async_at_stop{};
        bool native_getter{true};
        struct queued_store { u32 offset{}, value{}; u8 width{}, kind{}; };
        std::array<queued_store, 256> stores{};
        u32 store_head{};
        std::atomic<u32> store_published{}, store_tail{};
        u32 store_effect_head{};
        u64 queued_stores{}, store_syncs{}, store_sync_ticks{}, reads_from_queue{};
        struct hold_t {
            u64 limit_ms{50}, began{};
            bool spent{};
            std::atomic<bool> holding{};
        } hold;
        bool enabled{};
        std::atomic_flag lock = ATOMIC_FLAG_INIT;
        std::atomic_flag state_lock = ATOMIC_FLAG_INIT;
        std::atomic<bool> cpu_wants_lock{};
        // 2: both locks, the CPU's claim on `lock` (cpu_wants_lock) and the poll window. TEMP XBOX_APU_LOCK's other
        // modes: 0 one unfair lock; 1 that lock made fair, with the poll window; 3, 4, 5 DSP memory under the whole lock
        // (apu_access_free): all of its accesses, its stores only, its reads only.
        u32 lock_mode{2};
        std::atomic<u64> horizon{};
        std::atomic<u64> done{};
        u64 service_at{};
        std::atomic<u64> urgent{}, signal{};
        std::atomic<u64> epoch{};
        // Forza's DirectSound tests EP P:0006 for its sentinel on each call, about 85 times
        // a second.
        struct { u32 offset{~0u}, value{}; u64 at{}; } recent[4];
        u32 recent_next{};
        bool poll_detected{};
        u64 syncs{}, sync_ticks{}, lock_ticks{}, contended_dsps{};
        std::atomic<bool> quit{};
        std::atomic<bool> apu_line{}, aci_line{}, irq_dirty{};
        struct request_t { u32 physical{}, bytes{}; const void *data{}; bool write{}; };
        std::atomic<request_t *> request{};
        request_t request_slot{};
        std::vector<u8> request_bytes;
        struct code_store { u32 physical, bytes; };
        std::array<code_store, 256> code_stores{};
        std::atomic<u32> code_store_head{}, code_store_tail{};
        struct { access_kind kind{}; u32 address{}, value{}; u8 width{}; } failure;
        std::atomic<bool> failed{};
        void (*wait)(const volatile u64 *word, u64 seen, u32 us){};
        void (*setup)(){};
        std::atomic<bool> ready{};
        bool (*nap)(u64 ticks){};
        u32 nap_after_us{1000};
        std::thread worker;
        u64 steps{}, requests{}, contended{}, naps{};
        u64 request_kinds[4]{};
        u64 lost_stores{};
    } apu_thread;
    void set_apu_thread_host(void (*wait)(const volatile u64 *word, u64 seen, u32 us), void (*setup)() = nullptr,
                             bool (*nap)(u64 ticks) = nullptr);
    static bool apu_gets_thread(bool say);
    void start_apu_thread();
    void stop_apu_thread();
    void finish_apu_thread_work();
    void rebase_apu_thread();
    void reset_dsp_code();
    void apu_thread_main();
    [[nodiscard]] static bool on_apu_thread();
    void serve_apu_thread();
    void lock_apu();
    void unlock_apu();
    struct apu_lock {
        core &board;
        explicit apu_lock(core &b) : board(b) { board.lock_apu(); }
        ~apu_lock() { board.unlock_apu(); }
    };
    void lock_apu_state();
    void unlock_apu_state();
    struct apu_state_lock {
        core &board;
        explicit apu_state_lock(core &b) : board(b) { board.lock_apu_state(); }
        ~apu_state_lock() { board.unlock_apu_state(); }
    };
    [[nodiscard]] bool apu_access_free(u32 offset, bool write) const;
    [[nodiscard]] bool apu_write_stops_dsps(u32 offset) const;
    void apu_settle(u32 physical, u32 bytes, bool write);
    void apu_poll_sync();
    [[nodiscard]] bool apu_async() const { return apu_thread.async.load(std::memory_order_relaxed); }
    [[nodiscard]] bool apu_read_needs_no_sync(u32 offset) const;
    [[nodiscard]] static bool apu_store_reads_back(u32 offset);
    [[nodiscard]] bool apu_stores_with_effects_pending() const;
    [[nodiscard]] bool apu_read_queued(u32 offset, u8 width, u32 &value);
    void apu_sync_stores();
    void apu_sync_front_end();
    void apu_kick();
    void apu_push_store(u8 kind, u32 offset, u8 width, u32 value);
    void aci_store_async(u32 offset, u8 width, u32 value);
    bool apu_store_async(u32 offset, u8 width, u32 value);
    void apu_thread_service(u64 at);
    void apu_set_async(bool on);
    void apu_poll_note(u32 key, u32 value);
    void apu_publish_horizon(u64 now);    void apu_store(u32 physical, const void *data, u32 bytes);
    void apu_store_now(u32 physical, const void *data, u32 bytes);
    void apu_store_back(u32 physical, u32 seen, u32 value);
    [[nodiscard]] i32 apu_store_kind(u32 physical, u32 bytes) const;
    bool apu_post_code_store(u32 physical, u32 bytes);
    void apu_irq_changed();
    void publish_apu_lines(bool from_thread);
    void apu_fail(access_kind kind, u32 address, u32 value, u8 width);
    [[nodiscard]] bool apu_stopped() const { return stopped.valid || apu_thread.failed.load(std::memory_order_relaxed); }
    u64 apu_event() const;
    u64 aci_event() const;
    void advance_apu_work(u64 now);
    bool net_memory_offset(u32 address, u32 width, u32 &offset) const;
    struct {
        u8 status{}, control{}, address{}, command{}, bar2_control{};
        u16 data{};
        bool bar2_written{}, pending{};
        u64 due{}, transactions{}, completed_at{}, address_at{};
        struct { u8 address{}, command{}, type{}; u16 data{}, port{}; } request;
    } smbus;
    static constexpr u64 smbus_bit_ticks = timing_hz / 100'000;
    // SMBus Xcalibur video encoder: a 256-byte register file.
    struct { std::array<u8, 256> registers{}; } encoder;
    SMC::core smc;
    eeprom_device eeprom;
#if XBOX_BOOT_DIAG
    // What the boot's wait loops poll: the notifier at 3FB3000h, PFIFO GET at FD0032A4h
    // and FD800044h.
    struct { u32 address{}, value{}, eip{}; u8 width{}; bool write{}; } recent_access[256]; u32 recent_access_count{};
    struct { u32 value{}, eip{}; u64 cycle{}; } wait_watch[64]; u32 wait_watch_count{};
    struct { u32 value{}, eip{}; } get_watch[64]; u32 get_watch_count{};
    u32 irq3_count{}, irq6_count{};
    void get_watch_record(u32 value) {
        if (get_watch_count < 64) get_watch[get_watch_count++] = {value, cpu.regs.EIP};
    }
    void access_trace(u32 address, u32 value, u8 width, bool write) {
        recent_access[recent_access_count++ & 255] = {address, value, cpu.regs.EIP, width, write};
        if (address >= 0x03fb3000 && address < 0x03fb3040 && wait_watch_count < 64) {
            wait_watch[wait_watch_count++] = {value, cpu.regs.EIP, 0};
        }
        if ((address == 0xfd0032a4 || address == 0xfd800044) && !write && get_watch_count < 64) {
            get_watch[get_watch_count++] = {value, cpu.regs.EIP};
        }
    }
    void count_irq(u8 line) {
        if (line == 3) ++irq3_count;
        if (line == 6) ++irq6_count;
    }
#else
    void get_watch_record(u32) {}
    void access_trace(u32, u32, u8, bool) {}
    void count_irq(u8) {}
#endif
    void advance_devices(u64 now);
    void advance_devices_to(u64 now);
    [[nodiscard]] u64 device_deadline() const;
    struct { bool on{}; u64 by[11]{}, usb_frames[2]{}, usb_events{}; } event_census;
    void note_event_source(u64 event);
    void complete_smbus(u64 now);
    AGP::bridge agp;
    AGP::port host_agp, gpu_agp;
    NV2A::pci_config gpu_pci;
    u32 host_dram_84{};
    u8 provisional_pci{};
    NVxx::core gpu{NVxx::nv2a, ram_size};
    u64 master_cycles{}, frames{};
    u64 cpu_ticks{};
    TIMING::split_clock cpu_clock{.cpu_hz = cpu_tick_hz};
    TIMING::cpu_slice cpu_slice;
    void skip_board_time(u64 board) {
        master_cycles = board;
        cpu_clock.rebase(board, cpu_ticks);
    }
    struct dynamic_timing : DYNAMIC::service {
        bool enabled{};
        bool live{};
        bool slice_active{};
        DYNAMIC::host_timer host;
        DYNAMIC::clock clock;
        u64 slice_idle_start{};
        u64 cpu_cycles{};
        u64 idle_wait_ticks{};
        u64 pace_wait_ticks{};
        bool in_place{true};
        bool timer_stop{};
        u64 lateness_sum{}, lateness_max{}, served{}, served_then_stopped{};
        u64 charge_pending{}, charged_cycles{};
        u64 parks{}, park_voids{}, park_wait_ticks{}, park_board{}, slice_served{};
        u64 park_waited{};
        u32 last_park_eip{};
        u64 park_wakes{};
        bool park_woke_early{};
        bool woken{};
        u64 slice_gap_board{};
        bool idle_at_gap{}, gap_after_park{};
        u64 gap_charge_start{};
        i64 behind_code{}, behind_gaps{}, behind_frame_base{}, behind_at_idle{};
        u64 cpu_time{}, slice_serve_board{};
        u64 serve_total{};
        bool count_cycles{true};
        [[nodiscard]] bool cycles_counted() const { return paced || count_cycles; }
    } dynamic;
    [[nodiscard]] u64 cpu_time_now() const {
        if (!dynamic.slice_active) return dynamic.cpu_time;
        const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
        const u64 in = board > dynamic.slice_board ? board - dynamic.slice_board : 0;
        return dynamic.cpu_time + in - std::min(in, dynamic.slice_serve_board);
    }
    std::atomic<i32> cpu_cycles_request{-1};
    void apply_cpu_cycles_request();
    static constexpr i64 dynamic_unbounded_deadline = DYNAMIC::service::unbounded_deadline;
    bool skip_frame_output{};
    bool exact_frame_output{true};
    std::atomic<bool> frontend_shows_renderer_display{false};
    // mach_absolute_time on an Apple host ticks as the guest's counter does, an offset apart.
    const std::atomic<u64> *host_vsync{}, *host_vsync_period{};
    u64 frontend_host_counter{};
    i64 host_counter_offset{};
    bool host_counter_paired{};
    [[nodiscard]] u64 board_at(u64 counter) const { return dynamic.clock.board_at(counter); }
    [[nodiscard]] u64 counter_at(u64 board) const { return dynamic.clock.counter_at(board); }
    [[nodiscard]] u64 now() const {
        if (dynamic.enabled) return dynamic.live ? std::max(master_cycles, board_at(dynamic.host.counter())) : master_cycles;
        return cpu_slice.now(cpu_clock, master_cycles, cpu.cpu_clock());
    }
    void schedule_deadline(u64 due);
    void dynamic_stop_now();
    void dynamic_refresh_tsc();
    void dynamic_host_work(u64 began);
    void dynamic_charge(u64 began);
    void dynamic_resume();
    void dynamic_suspend();
    void begin_dynamic_slice(u64 event_board);
    [[nodiscard]] bool pace_dynamic_slice();
    void end_dynamic_slice(bool idle, u64 idle_from = 0);
    bool park_wait_loop();
    u64 serve_in_place();
    void schedule_dynamic_slice();
    void print_dynamic_census() const;
    template<class Registers>
    u64 dynamic_timer_interrupt(u64 host_pc, u64 counter_now, bool generated_code, const Registers &registers,
                                bool guest_code = false) {
        dynamic.timer_stop = false;
        dynamic.woken = true;
        if (eip_census.enabled && frames >= eip_census.from_frame) [[unlikely]]
            eip_census.note(guest_code ? cpu.native_block_eip(host_pc) : generated_code ? 1u : 0u);
        if (!dynamic.slice_active || dynamic.pacing_wait) return 0;
        dynamic.interrupts++;
        if (guest_code && dynamic.in_place)
            if (const u64 next = serve_in_place()) return next;
        dynamic.timer_stop = true;
        using forced_exit = X86::core<X86::v80686_p3>::forced_exit;
        const forced_exit forced = cpu.force_scheduler_deadline(host_pc, generated_code, registers);
        if (forced == forced_exit::memory) next_deadline = 0;
        if (forced == forced_exit::retry) dynamic.retries++;
        else if (forced != forced_exit::already) dynamic.forced++;
#if defined(EMUSYNE_X64_PARA)
        if (!generated_code) return counter_now + dynamic.host.watchdog_ticks * 16;
#endif
        return counter_now + dynamic.host.watchdog_ticks;
    }
    [[nodiscard]] bool dynamic_in_place_wanted() const {
        return dynamic.in_place && dynamic.slice_active && !dynamic.pacing_wait && !cpu.dynamic_break_pending &&
               !stopped.valid;
    }
    template<class Registers>
    u64 dynamic_in_place(u64 host_pc, const Registers &registers) {
        return dynamic_timer_interrupt(host_pc, dynamic.host.counter(), true, registers, true);
    }
    void dynamic_checkpoint(u32 page_offset, u64 host_pc, u64 *gprs) {
        dynamic.checkpoints++;
        cpu.dynamic_checkpoint(page_offset, host_pc, gprs);
    }
    i64 next_deadline{};
    // Free-running scanout; PCRTC delivers the vblank interrupt.
    u64 gpu_vblank_at{};
    // When a bus-master transfer's interrupt comes. Instant: inside the store that started it,
    // where the thread that started a read finds it finished before it waits and never gives way:
    // Morrowind draws nothing through a load. 10 us alone was sooner than True Crime: New York
    // City's loader allowed, which never issued its next read. The hard disk a 5400 rpm IDE disk,
    // the DVD a 5x CAV drive that spins up before it reads a disc.
    enum class drive_timing : u8 { instant, fast, realistic };
    drive_timing drive_timing_mode{drive_timing::fast};
    drive_timing drive_timing_option{drive_timing::fast};
    i8 title_drive_timing{-1};
    u32 title_flip_interval{};
    void keep_title_flip_interval();
    static constexpr u64 ide_done_ticks = timing_hz / 100'000;
    u64 ide_done_at{};
    u64 ide_done_cpu{};
    ATA::disk_timing hdd_timing{0, ATA::disk_5400rpm};
    ATA::optical_timing dvd_timing;
    u64 ide_service_ticks(const ATA::core &drive, size_t first, size_t bytes);
    static constexpr u64 ide_cpu_wait_ticks = timing_hz / 50'000;
    void hold_ide_for_cpu();
    // The SMC's boot challenge window: a kernel that never answers times out.
    u64 smc_challenge_cpu{};
    u64 optical_ready_at{};
    static constexpr u64 optical_spin_up_ticks = timing_hz * 8;
    void advance_smc(u64 now);
    void hold_smc_for_cpu();
    u64 gpu_renderer_poll_at{};
    u64 gpu_present_at{};
    static constexpr u64 renderer_poll_ns = 50'000, renderer_fallback_ns = 10'000'000;
    [[nodiscard]] bool dynamic_renderer_woke(bool guest_code) {
        dynamic.woken = true;
        const bool job_done = pull_job.on && pull_job.state.load(std::memory_order_acquire) == 3; // TEMP
        if (!job_done && (!gpu_renderer_poll_at || pull_job_busy() || !gpu.renderer_wake_due())) return false;
        if (guest_code && dynamic.slice_active)
            dynamic.event_board = std::min(device_deadline(), dynamic.clock.target_board);
        return true;
    }
    u64 frame_event_at{};
    static constexpr u64 frame_cycles = timing_hz / 60;
    stop_record stopped{};
    struct { physical_io_device chassis{}, display{}, audio{}, optical_drive{}, hard_disk{}, rtc{}; } pios;
#if XBOX_BOOT_DIAG
    boot_capture capture;
    struct gpu_write_sample { u32 offset{}, value{}, get{}, put{}, state{}; };
    std::array<gpu_write_sample, 128> gpu_writes{};
    u32 gpu_write_count{};
    struct { u32 instance{}, object{}, limit{}, frame{}, address{}, get{}, put{}, word{}; bool valid{}; } gpu_command_fault;
    u32 diagnostic_step();
    void checkpoint(u32 id);
#endif
    bool load_firmware(std::span<const u8> bios, std::span<const u8> boot);
    void load_BIOS(multi_file_set &files) override;
    void setup_media();
    void reset() override;
    audio_output_ring *audio_ring{};
    void set_audio_ring(audio_output_ring *ring) override { audio_ring = ring; }
    void audio_rings_ready() override { audio_ring = pios.audio.audio_channel.ring; attach_surround_tap(); }
    void push_audio(f32 left, f32 right) {
        if (bin_dump.out) dump_audio(left, right);
        ++bin_dump.pushed;
        if (audio_ring->channels == 2) { audio_ring->push(left, right); return; }
        if (surround.age <= 2 && apu.se_control == 0x0f) return;
        const f32 frame[6]{left, 0.0f, right, 0.0f, 0.0f, 0.0f};
        audio_ring->push_frames(frame, 1);
    }
    // The 5.1 DirectSound's GP mixes for the encoder DSP: each APU frame the GP sends 32 words of
    // each channel to a ring of its own in scratch memory, one DMA node each, buffer 14, format 6,
    // ring size 7FFh, bases 800h apart, in AC-3 order L C R Ls Rs LFE; the EP reads them back.
    struct surround_tap {
        std::array<std::array<f32, 32>, 6> words{};
        std::array<u32, 6> base{};
        u32 nodes{}, age{~0u};
        std::array<std::array<std::array<f64, 4>, 4>, 6> filter{};
    } surround;
    void attach_surround_tap();
    enum class timing : u8 { fixed, paced, uncapped };
    std::atomic<i32> timing_request{-1};
    u8 lockstep{};
    bool dynamic_host_ready{};
    i32 (*host_call)(i32 (*fn)(void *context), void *context){};
    std::atomic<u32> timing_generation{};
    void option_changed(const char *key, i32 value) override;
    void apply_timing_request();
    // The SMC's power command, 02h: a reset or power cycle restarts the machine.
    void apply_power_request();
    bool guest_power_off{};
    // The dashboard's console settings, written into the EEPROM, where the kernel reads it; the
    // SMC's AV pack code, 6 composite, 4 S-Video, 1 component HDTV.
    console_settings console_options;
    host_time_zone host_zone;
    bool host_zone_known{};
    u8 av_pack{6};
    void apply_console_options();
    // The game disc in the drive, default.xbe's certificate, and the x87 precision its title asks
    // for: FP32, the Xbox's own.
    u32 disc_title{};
    char disc_title_name[96]{};
    std::atomic<u32> disc_title_serial{};
    std::atomic<i32> x87_precision_request{-1};
    std::atomic<u32> title_fixes_request{};
    struct title_fix_state {
        struct site { u32 address; std::vector<u8> was, now; };
        std::string what;
        std::vector<site> sites;
        bool applied{}, refused{};
    };
    u32 title_fixes_for{~0u};
    bool title_entered{};
    // The kernel's animation runs a frame a Present.
    std::atomic<i32> frame_limit{0};
    u64 title_entry_frame{~static_cast<u64>(0)};
    bool title_entry_unwatched{};
    void enter_title(bool watched);
    u32 title_eip_watch{};
    std::vector<title_fix_state> title_fixes;
    void apply_title_fixes();
    bool title_runs(u32 title_id, bool watched);
    bool title_loaded();
    bool linear_physical(u32 linear, u32 &physical);
    void set_disc_title(const title_info &title);
    void apply_x87_precision_request();
    std::atomic<bool> disc_widescreen{true};
    std::atomic<u32> disc_regions{};
    void update_display_aspect();
    std::atomic<i32> sse_exact_request{-1};
    std::atomic<u32> gpu_speed{1};
    void apply_sse_exact_request();
    // The GP and the EP: each runs its setup after every boot, the driver waits for it and
    // reads its state back.
    std::atomic<bool> dsp_off_request{false};
    std::atomic<bool> dsps_off{};
    std::array<bool, 2> dsp_held{};
    std::array<u64, 2> dsp_held_boot{};
    u32 dsp_held_phase{};
    void switch_dsps(u64 now);
    void mix_without_dsps(bool rendered);
    bool enter_dynamic_timing(bool paced);
    void leave_dynamic_timing();
    void set_dynamic_pacing(bool paced);
    // The machine's battery-backed state: the console's EEPROM, its settings, keys and serial,
    // then the MCPX's CMOS, its calendar and the kernel's clock-valid pattern.
    u8 *nvram_record{};
    bool eeprom_from_file{};
    static constexpr u64 nvram_eeprom = 0, nvram_cmos = 256, nvram_bytes = 512;
    void bind_machine_nvram();
    void release_machine_nvram();
    void publish_eeprom();
    // The MCPX calendar keeps UTC, the kernel applying the EEPROM's time zone.
    void sync_rtc_pio();
    [[nodiscard]] i64 rtc_utc() const;
    void set_rtc_utc(i64 seconds);
    bool get_current_rtc_epoch(i64 &epoch_out) override;
    bool set_current_rtc_epoch(i64 epoch) override;
    void describe_io() override;
    void get_framevars(framevars &out) override;
    u32 finish_frame() override;
    std::mutex *frame_input_mutex{};
    std::function<void(bool latched)> input_latched;
    void latch_input();
    // XLaunchNewImage leaves its LAUNCH_DATA_PAGE at LaunchDataPage, ordinal 164, and quick-reboots
    // through HalReturnToFirmware, ordinal 49, and the kernel it restarts counts KeTickCount,
    // ordinal 156, up from zero again.
    struct kernel_watch_state {
        bool resolved{};
        u32 tick_at{}, launch_at{};
        u32 last_tick{}, last_launch{};
        // The restarted kernel copies the page to its own within frames.
        u64 said{}, said_frame{};
        u64 mode_said{};
    } kernel_watch;
    void watch_kernel_launches();
    // #NM, the kernel's lazy x87 switch.
    struct guest_exception_note { u64 frame{}; u32 eip{}, cr2{}; i32 err{}; u8 vector{}; };
    struct {
        std::array<guest_exception_note, 16> notes{};
        u32 count{}, said{}, lazy_x87{};
    } guest_exceptions;
    void say_guest_exceptions(bool kernel_restarted);
    static constexpr u32 idle_report_frames = 300;
    struct stuck_watch_state {
        u64 cpu{}, idle{};
        u32 idle_frames{};
        bool reported{};
    } stuck_watch;
    void watch_stuck_guest();
    void report_stuck_guest();
    struct work_counts {
        u64 dsp_ticks{}, dsp_compile_ns{}, dsp_background_ns{}, dsp_regions{}, dsp_aside{}, dsp_revived{}, dsp_words{}, dsp_misses{};
        u64 apu_accesses{}, para_compiles{};
        u64 pipelines{}, pipeline_ns{}, generic_pipelines{}, generic_pipeline_ns{}, gpu_wait_ns{}, service_ns{};
        u64 draws{}, textures{}, texture_ns{}, texture_bytes{}, render_busy_ns{}, queue_wait_ns{};
        u64 gpu_access_ticks{}, apu_wait_ticks{}, serve_ns{};
        [[nodiscard]] work_counts since(const work_counts &o) const {
            const auto d = [](u64 a, u64 b) { return a >= b ? a - b : 0; };
            return {d(dsp_ticks, o.dsp_ticks), d(dsp_compile_ns, o.dsp_compile_ns),
                    d(dsp_background_ns, o.dsp_background_ns), d(dsp_regions, o.dsp_regions),
                    d(dsp_aside, o.dsp_aside), d(dsp_revived, o.dsp_revived), d(dsp_words, o.dsp_words),
                    d(dsp_misses, o.dsp_misses), d(apu_accesses, o.apu_accesses), d(para_compiles, o.para_compiles),
                    d(pipelines, o.pipelines), d(pipeline_ns, o.pipeline_ns), d(generic_pipelines, o.generic_pipelines),
                    d(generic_pipeline_ns, o.generic_pipeline_ns), d(gpu_wait_ns, o.gpu_wait_ns),
                    d(service_ns, o.service_ns), d(draws, o.draws), d(textures, o.textures),
                    d(texture_ns, o.texture_ns), d(texture_bytes, o.texture_bytes),
                    d(render_busy_ns, o.render_busy_ns), d(queue_wait_ns, o.queue_wait_ns),
                    d(gpu_access_ticks, o.gpu_access_ticks), d(apu_wait_ticks, o.apu_wait_ticks), d(serve_ns, o.serve_ns)};
        }
    };
    [[nodiscard]] work_counts take_work_counts() const;
    struct frame_record {
        u64 frame{}, board_ns{}, run_ns{}, cycles{}, idle{}, wait{}, fence{}, flips{};
        u64 end_ns{};
        u64 starts{}, overlay{};
        i64 behind_code{}, behind_gaps{}, behind_at_idle{};
        work_counts work{};
        u8 mode{};
        bool counted{true};
        [[nodiscard]] f64 mhz() const { return counted && board_ns ? cycles * 1e3 / static_cast<f64>(board_ns) : 0.0; }
        [[nodiscard]] f64 idle_share() const { return cycles ? static_cast<f64>(idle) / static_cast<f64>(cycles) : 0.0; }
        [[nodiscard]] bool slow() const {
            if (!mode) return run_ns > board_ns;
            return counted ? mhz() < 733.0 * 0.995 : idle_share() < 0.005;
        }
        [[nodiscard]] bool worse_than(const frame_record &o) const {
            if (!mode) return run_ns * o.board_ns > o.run_ns * board_ns;
            if (counted) return mhz() < o.mhz();
            const f64 a = idle_share(), b = o.idle_share();
            return a != b ? a < b : run_ns > o.run_ns;
        }
    };
    struct frame_window {
        u64 frames{}, slow{};
        frame_record worst{};
    };
    struct frame_stats_state {
        static constexpr u32 ring_size = 4096;
        std::array<frame_record, ring_size> ring{};
        std::atomic<u64> recorded{};
        u64 written{};
        bool primed{};
        u8 last_mode{};
        bool last_counted{true};
        u64 run_start_ns{}, last_board{}, last_cycles{}, last_idle{}, last_wait{}, last_fence{}, last_flips{};
        u64 last_starts{}, last_overlay{};
        i64 last_behind_code{}, last_behind_gaps{};
        work_counts last_work{};
        u64 first_ticks{}, first_ns{};
        frame_window window;
        static constexpr u32 worst_kept = 8;
        struct census {
            frame_window frames;
            std::array<frame_record, worst_kept> worst{};
            u32 worst_count{};
        };
        std::array<census, 3> run{};
        std::FILE *csv{};
    } frame_stats;
    [[nodiscard]] u64 frame_stats_ns() const;
    void note_frame_stats();
    bool open_frame_stats(const char *path);
    void write_frame_stats();
    void print_frame_stats() const;
    // TEMP: XBOX_DEFER_FLIP_PULL=<us>: the flip's pull at the CPU's next idle, or that long after.
    u64 gpu_pull_due{}, deferred_pull_ns{}, deferred_at_due{}, deferred_at_idle{}, deferred_now{};
    // TEMP XBOX_PULL_JOB=1, dynamic timing, a host the APU's thread runs on: a flip's pull runs off the CPU's
    // thread. While it runs, the CPU takes only what the pull does not touch, and waits for anything else.
    // state: 0 none, 1 posted, 2 running, 3 done (the CPU's thread finishes it: pull_job_finish).
    struct pull_job_t {
        bool on{};
        std::atomic<u32> state{};
        std::atomic<bool> quit{};
        std::atomic<bool> asleep{};
        std::thread worker;
        std::mutex lock;
        std::condition_variable wake;
        struct put_t { u32 put, last; };
        std::array<put_t, 256> puts{};
        u32 put_count{}, get_at_post{};
        bool resume{};
        u64 no_progress{}; // TEMP
        NVxx::core::pull_job_fence_t fence_at_post{};
        u32 put_step{};
        u64 get_near_fence{}, put_near_fence{}; // accesses that waited for it (TEMP)
        struct request_t { u32 offset, size; };
        request_t request_slot{};
        std::vector<u8> request_bytes;
        std::atomic<bool> request{};
        u64 runs{}, run_ticks{}, waits{}, wait_ticks{}, finish_ticks{}, stores{}, free_accesses{};
        struct finish_pull_row { u64 count{}, ticks{}, longest{}, over2ms{}, over2ms_ticks{}; };
        std::array<finish_pull_row, 2> finish_pulls{}; // TEMP: the CPU's own pull after a job that moved nothing, or words
    } pull_job;
    [[nodiscard]] bool pull_job_busy() const { return pull_job.on && pull_job.state.load(std::memory_order_acquire) != 0; }
    void start_pull_job();
    void stop_pull_job();
    void pull_job_main();
    void pull_job_post();
    void pull_job_serve();
    void pull_job_finish(bool go_on = true);
    [[nodiscard]] bool pull_job_needs_quiet(u32 offset, bool write) const;
    struct { u64 last{}, from{}, ticks[13]{}; } pull_stall; // TEMP
    void note_pull_stall(u64 now); // TEMP
    void pull_job_set_stop();
    void pull_job_clear_stop();
    void pull_for_cpu_then_job(bool job_moved = true);
    void pull_job_wait(u32 offset);
    [[nodiscard]] bool pull_job_free_get(u32 &value);
    [[nodiscard]] bool pull_job_free_put(u32 value);
    u32 deferred_missed{}, deferred_skipped{};
    void take_deferred_pull_idle() {
        gpu_pull_due = 0; deferred_at_idle++; deferred_missed = 0;
        gpu.take_deferred_pull();
        schedule_deadline(gpu_deadline());
        cpu.refresh_scheduler_deadline();
    }
    frame_window take_frame_window() {
        write_frame_stats();
        const frame_window w = frame_stats.window;
        frame_stats.window = {};
        return w;
    }
    u32 step_master(u32 cycles) override;
    void run_cycles(u64 cycles);
    u32 read_memory(u32 address, u8 width);
    void write_memory(u32 address, u32 value, u8 width);
    u32 read_io(u16 port, u8 width);
    void access_wait(u32 ns);
    u32 pending_cpu_begin{}, pending_cpu_end{};
    std::vector<u64> pending_cpu_pages;
    u32 pending_read_begin{}, pending_read_end{};
    std::vector<u64> pending_read_pages, pending_read_previous;
    [[nodiscard]] bool pending_read(u32 p, u32 n) const {
        if (p >= pending_read_end || p + n <= pending_read_begin) return false;
        const u32 last = std::min<u32>((std::min(p + n, pending_read_end) - 1) >> 12,
                                       static_cast<u32>(pending_read_pages.size() * 64 - 1));
        for (u32 page = std::max(p, pending_read_begin) >> 12; page <= last; ++page)
            if ((pending_read_pages[page >> 6] >> (page & 63)) & 1) return true;
        return false;
    }
    std::vector<u64> pending_cpu_joined, pending_cpu_joined_writes, pending_cpu_previous;
    u32 pending_joined_begin{}, pending_joined_end{};
    bool recompute_pending_cpu();
    bool settle_pending_ram(u32 physical, u32 bytes, bool write) {
        if (settle_census.enabled) [[unlikely]] settle_census.calls++;
        return (write ? cpu.pending_ram(physical, bytes) : pending_read(physical, bytes)) &&
               settle_pending_ram_now(physical, bytes, write,
                                      write ? NVxx::core::report_access::write : NVxx::core::report_access::read);
    }
    bool settle_pending_ram_unknown(u32 physical, u32 bytes) {
        if (settle_census.enabled) [[unlikely]] settle_census.calls++;
        return cpu.pending_ram(physical, bytes) &&
               settle_pending_ram_now(physical, bytes, true, NVxx::core::report_access::unknown);
    }
    bool settle_pending_ram_now(u32 physical, u32 bytes, bool write, NVxx::core::report_access reports);
    [[nodiscard]] u8 ram_watchers(u32 physical, u32 bytes) const;
    void device_write(u32 physical, const void *data, u32 bytes);
    void device_read(u32 physical, void *data, u32 bytes);
    void settle_ram(u32 physical, u32 bytes) { settle_pending_ram(physical, bytes, true); }
    void code_written(u32 physical, u32 bytes) { cpu.device_code_was_written(physical, bytes); }
    [[nodiscard]] u8 *ram_at(u32 physical) { return ram_data() + physical; }
    struct settle_census_t {
        bool enabled{};
        struct key_t {
            u32 page{};
            u8 write{}, in_store{}, in_rw{}, in_rr{}, span_only{}, rr_bytes{};
            bool operator==(const key_t &) const = default;
        };
        struct row_t { key_t key; u64 count{}, ns{}, waited{}; u32 eip{}; };
        std::vector<row_t> rows;
        std::vector<std::pair<u32, u64>> eips;
        u64 calls{}, pending{}, ns{};
    } settle_census;
    void report_settle_census() const;
    void report_dsp_census() const;
    bool dsp_frame_start{};
    static bool choose_dsp_frame_start();
    struct eip_census_t {
        bool enabled{};
        u64 from_frame{};
        std::vector<std::pair<u32, u64>> table;
        bool started{};
        X86::core<X86::v80686_p3>::native_debug_counts start{};
        u64 start_ns{};
        void note(u32 eip) {
            const size_t mask = table.size() - 1;
            for (size_t i = 0, h = (static_cast<u64>(eip) * 0x9e3779b97f4a7c15ull) >> 48; i <= mask; ++i) {
                auto &e = table[(h + i) & mask];
                if (!e.second) { e.first = eip; e.second = 1; return; }
                if (e.first == eip) { ++e.second; return; }
            }
        }
    } eip_census;

    void write_io(u16 port, u32 value, u8 width);
    void set_gpio_input(u8 pin, bool high);
    bool gpio_input_active(u8 pin, bool &active) const;
    i32 gpio_output(u8 pin) const;
    u8 gpio_control(u8 pin) const;
    bool gpu_memory_offset(u32 address, u32 width, bool framebuffer, u32 &offset) const;
    u32 ram_backing_address(u32 address) const;
private:
    bool io_described{};
    u8 *shared_ram{};
    u8 *host_ram{};
    u16 tco_control{};
    // Port CF9, the PCI reset control register: RST_CPU (bit 2) starts a reset, SYS_RST (bit 1) and
    // FULL_RST (bit 3) choose its kind. The kernel's reboot writes 0Eh after its SMC reset request.
    u8 reset_control{};
    bool reset_control_request{};
    struct pm_events { u16 status{}, enable{}; } pm_fixed, pm_gpe; // PM20 W1C / PM22 enable
    u64 pm_timer_observed{};
    void update_pm_interrupt();
    void pm_schedule();
    bool acpi_read(u8 offset, u8 width, u32 &value);
    bool acpi_write(u8 offset, u8 width, u32 value);
    u16 pm1_control{}; // PM04: SCI mode, bus-master reload, sleep selection
    u16 resume_enable{0x2200};
    struct gpio_pin {
        u8 control{};
        bool input_known{}, input{}, active{}, latched{};
    };
    std::array<gpio_pin, 26> gpio{};
    // GPIO0: the TV-encoder field pin (bit5).
    bool gpio_field{};
    bool gpio_level(u8 pin, bool &high) const;
    void update_gpio(u8 pin);
    // Development UART: retail boards do not decode these ports.
    bool sio_config{};
    u8 sio_index{}, sio_ldn{};
    std::array<std::array<u8, 256>, 6> sio_regs{};
    void fail(access_kind kind, u32 address, u32 value, u8 width);
    bool uart_decodes(u16 port) const;
    bool ide_decodes(u16 port) const;
    bool ide_dma_decodes(u16 port, u8 width) const;
    bool ide_dma_read(u16 port, u8 width, u32 &value);
    bool ide_dma_write(u16 port, u8 width, u32 value);
    void ide_transfer();
    void update_ide_irq();
    bool pci_read(u8 offset, u32 &value, u32 mask);
    bool gpu_config_read(u8 offset, u32 &value);
    bool gpu_config_write(u8 offset, u32 value, u32 mask);
    bool gpu_instance_read(u32 offset, u8 width, u32 &value);
    bool gpu_instance_write(u32 offset, u8 width, u32 value);
    u32 gpu_framebuffer_read(u32 offset, u8 width) const;
    void gpu_framebuffer_write(u32 offset, u8 width, u32 value);
    u64 gpu_access_ticks{};
    struct gpu_access_timer {
        core &board;
        const u64 began;
        explicit gpu_access_timer(core &b) : board(b), began(b.dynamic.host.counter ? b.dynamic.host.counter() : 0) {}
        ~gpu_access_timer() { if (began) board.gpu_access_ticks += board.dynamic.host.counter() - began; }
    };
    bool gpu_mmio_read(u32 offset, u8 width, u32 &value);
    bool gpu_mmio_write(u32 offset, u8 width, u32 value);
    void bind_gpu_port();
    void gpu_coherent_write(u32 offset, const void *data, u32 size);
    void scan_out();
    [[nodiscard]] NVxx::scanout_geometry scanned_geometry() const;
    static constexpr u32 max_picture_width = 1920, max_picture_height = 1080;
    u32 *picture_for(const NVxx::scanout_geometry &s);
    void display_frame();
    void compose_scanout(const NVxx::scanout_geometry &s);
    void scan_ram(const NVxx::scanout_geometry &s, u32 *out, u32 stride, u32 width, u32 height);
    bool pci_write(u8 offset, u32 value, u32 mask);
    void update_intr();
    void route_device_irqs();
    u8 device_irq_line(irq_source source) const;
    bool irq_route_write(u8 offset, u32 value, u32 mask);
    void interrupt_boundary();
    bool pit_read(u16 port, u8 width, u32 &value);
    bool pit_write(u16 port, u8 width, u8 value);
    void pit_schedule();
    bool rtc_read(u16 port, u8 width, u32 &value);
    bool rtc_write(u16 port, u8 width, u8 value);
    void rtc_schedule();
    bool pic_write(u16 port, u8 width, u8 value);
    bool pic_read(u16 port, u8 width, u32 &value);
    bool legacy_control_write(u16 port, u8 width, u32 value);
    bool pm_decodes(u16 port, u8 width) const;
    bool pm_read(u8 offset, u8 width, u32 &value);
    bool pm_write(u8 offset, u8 width, u32 value);
    i32 smbus_region(u16 port, u8 width) const;
    bool smbus_irq_pending() const;
    void update_smbus_interrupt();
    bool smbus_read(u16 port, u8 width, u32 &value) const;
    bool smbus_write(u16 port, u8 width, u32 value);
#if XBOX_BOOT_DIAG
    void record(event_kind kind, u32 address = 0, u32 value = 0, u8 width = 0);
#endif
};
}
jsm_system *xbox_new(const system_config &config);
