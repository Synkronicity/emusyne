#pragma once

#include "pc_audio_config.h"

#ifndef PC_LOCKSTEP_DIAG
#define PC_LOCKSTEP_DIAG 0
#endif
#ifndef PC_EVENT_PROFILE
#define PC_EVENT_PROFILE 0
#endif
#ifndef PC_AUDIO_STATE_PROFILE
#define PC_AUDIO_STATE_PROFILE 0
#endif
#ifndef PC_NONRAM_CENSUS
#define PC_NONRAM_CENSUS 0
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "emusyne_build_config.h"
#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/sys_interface.h"
#include "helpers/physical_io.h"
#include "helpers/host_fs.h"
#include "helpers/simplebuf.h"

#include "component/cpu/x86/x86.h"
#include "component/timing/dynamic_service.h"
#include "component/misc/pic8259/pic8259.h"
#include "component/misc/pit8254/pit8254.h"
#include "component/misc/kbc8042/kbc8042.h"
#include "component/misc/mc146818/mc146818.h"
#include "component/misc/dma8237/dma8237.h"
#include "component/misc/fdc82077/fdc82077.h"
#include "component/misc/uart8250/uart8250.h"
#include "component/misc/ata/ata.h"

#include "pc_bx6.h"
#include "component/audio/ymf262/ymf262.h"

#include "pc_clock.h"
#include "pc_diagnostics.h"
#include "pc_frame_gate.h"
#include "helpers/scheduler.h"
#include "pc_vga.h"
#include "pc_geforce3.h"
#include "pc_glide.h"
#include "pc.h"
#include "pc_device_interfaces.h"
#include "helpers/test_env.h"

struct breakpoints_t;

namespace PC {

attachment_port_binding bind_peripheral_port(void *device, catalog_id port_id);
attachment_port_binding bind_sb16_gameport(void *device, catalog_id port_id);

enum class cpu_kind : u8 { i8086, i80286, i80386, i80486, i80586, pentium2, pentium3 };
enum class sound_kind : u8 { none, adlib, sb16 };
enum class board_kind : u8 { compatible, bx6 };

#define PC_EARLY_CPUS (EMUSYNE_HAS_MODE(pc, early) || !EMUSYNE_HAS_CORE(pc))
#define PC_PENTIUM_CPUS (EMUSYNE_HAS_MODE(pc, lle) || !EMUSYNE_HAS_CORE(pc))
struct cpu_dispatch {
#if PC_EARLY_CPUS
    struct early_cpus {
        X86::core<X86::v8086> cpu8086{};
        X86::core<X86::v80286> cpu286{};
        X86::core<X86::v80386> cpu386{};
        X86::core<X86::v80486> cpu486{};
    };
#endif
#if PC_PENTIUM_CPUS
    struct pentium_cpus {
        alignas(4096) u8 fpu_guard586[4096]{};
        alignas(4096) u8 checkpoint586[4096]{};
        X86::core<X86::v80586> cpu586{};
        alignas(4096) u8 fpu_guard_p2[4096]{};
        alignas(4096) u8 checkpoint_p2[4096]{};
        X86::core<X86::v80686_p2> cpu_p2{};
        alignas(4096) u8 fpu_guard_p3[4096]{};
        alignas(4096) u8 checkpoint_p3[4096]{};
        X86::core<X86::v80686_p3> cpu_p3{};
    };
#endif
    [[nodiscard]] static constexpr bool pentium_kind(cpu_kind kind) { return kind >= cpu_kind::i80586; }
    [[nodiscard]] static constexpr bool kind_built(cpu_kind kind) {
        return pentium_kind(kind) ? PC_PENTIUM_CPUS : PC_EARLY_CPUS;
    }

    explicit cpu_dispatch(cpu_kind kind) : selected{kind} {
        if (!kind_built(kind)) {
            std::fprintf(stderr, "[pc] this build has no %s CPUs (EMUSYNE_CORES)\n",
                         pentium_kind(kind) ? "PC (Pentium+)" : "PC (Early)");
            std::abort();
        }
#if PC_PENTIUM_CPUS
        if (pentium_kind(kind)) {
            std::construct_at(&pentium);
            return;
        }
#endif
#if PC_EARLY_CPUS
        std::construct_at(&early);
#endif
    }
    ~cpu_dispatch() {
#if PC_PENTIUM_CPUS
        if (pentium_kind(selected)) {
            std::destroy_at(&pentium);
            return;
        }
#endif
#if PC_EARLY_CPUS
        std::destroy_at(&early);
#endif
    }
    cpu_dispatch(const cpu_dispatch &) = delete;
    cpu_dispatch &operator=(const cpu_dispatch &) = delete;

    union {
#if PC_EARLY_CPUS
        early_cpus early;
#endif
#if PC_PENTIUM_CPUS
        pentium_cpus pentium;
#endif
    };
    const cpu_kind selected;

    template<typename Fn> decltype(auto) visit(Fn &&fn) {
        switch (selected) {
#if PC_EARLY_CPUS
            case cpu_kind::i8086: return fn(early.cpu8086);
            case cpu_kind::i80286: return fn(early.cpu286);
            case cpu_kind::i80386: return fn(early.cpu386);
            case cpu_kind::i80486: return fn(early.cpu486);
#endif
#if PC_PENTIUM_CPUS
            case cpu_kind::i80586: return fn(pentium.cpu586);
            case cpu_kind::pentium2: return fn(pentium.cpu_p2);
            case cpu_kind::pentium3: return fn(pentium.cpu_p3);
#endif
            default: break;
        }
        std::abort();
    }

    template<typename Fn> void visit_bank(Fn &&fn) {
#if PC_PENTIUM_CPUS
        if (pentium_kind(selected)) {
            fn(pentium.cpu586); fn(pentium.cpu_p2); fn(pentium.cpu_p3);
            return;
        }
#endif
#if PC_EARLY_CPUS
        fn(early.cpu8086); fn(early.cpu286); fn(early.cpu386); fn(early.cpu486);
#endif
    }

    [[nodiscard]] u8 *checkpoint_page() {
#if PC_PENTIUM_CPUS
        u8 *const page = selected == cpu_kind::i80586 ? pentium.checkpoint586
                       : selected == cpu_kind::pentium2          ? pentium.checkpoint_p2
                       : selected == cpu_kind::pentium3          ? pentium.checkpoint_p3 : nullptr;
        if (!page) return nullptr;
        const u8 *const core = visit([](auto &c) { return reinterpret_cast<const u8 *>(&c); });
        return page + 4096 == core ? page : nullptr;
#else
        return nullptr;
#endif
    }
    [[nodiscard]] u8 *fpu_guard_page() {
#if PC_PENTIUM_CPUS
        u8 *const page = selected == cpu_kind::i80586 ? pentium.fpu_guard586
                       : selected == cpu_kind::pentium2          ? pentium.fpu_guard_p2
                       : selected == cpu_kind::pentium3          ? pentium.fpu_guard_p3 : nullptr;
        if (!page) return nullptr;
        const u8 *const core = visit([](auto &c) { return reinterpret_cast<const u8 *>(&c); });
        return page + 2 * 4096 == core ? page : nullptr;
#else
        return nullptr;
#endif
    }
    void set_fast_ram(u8 *ptr, u32 limit);
    void set_host_mmu(u8 *read_window, u8 *write_window, u32 *physical_page,
                      u8 *mapping_flags, u32 *pte_address, u8 *translation_permissions,
                      void (*flush)(void *),
                      X86::x86_host_mmu_invalidate_t invalidate,
                      X86::x86_host_mmu_internal_write_t internal_write,
                      X86::x86_host_mmu_code_page_t code_page,
                      X86::x86_host_mmu_track_page_table_t track_page_table,
                      X86::x86_host_mmu_map_t map
                      , X86::x86_host_dispatch_publish_t dispatch_publish,
                      X86::x86_host_dispatch_invalidate_t dispatch_invalidate,
                      X86::x86_host_dispatch_code_write_t dispatch_code_write,
                      X86::x86_host_dispatch_invalidate_bank_t dispatch_invalidate_bank,
                      X86::x86_host_dispatch_invalidate_all_t dispatch_invalidate_all,
                      X86::x86_host_dispatch_reset_t dispatch_reset
                      , X86::x86_host_mmu_flush_t flush_all = nullptr);
    void set_el1_mmu_callbacks(X86::x86_host_mmu_flush_t flush,
                               X86::x86_host_mmu_invalidate_t invalidate);
    void set_native_el1_direct_read(bool enabled) {
        visit([enabled](auto &cpu) { cpu.set_native_el1_direct_read(enabled); });
    }

    bool host_mmu_translate(u32 linear, bool write, u32 &physical) {
        return visit([&](auto &cpu) { return cpu.host_mmu_translate(linear, write, physical); });
    }

    [[noreturn]] void host_mmu_bail() {
        visit([](auto &cpu) { cpu.host_mmu_bail(); });
        __builtin_unreachable();
    }
    void configure_bus(void *ptr, const X86::x86_bus_access &normal,
                       const X86::x86_bus_access &debug,
                       X86::x86_intr_ack_t ack, bool (*hyper)(void *, u8),
                       X86::x86_native_hypercall_plan_t native_hyper,
                       X86::x86_ferr_t ferr,
                       X86::x86_block_boundary_t block_boundary,
                       X86::x86_block_boundary_t interrupt_boundary);
    template<bool do_debug>
    void select_bus_access() {
        visit([](auto &cpu) { cpu.template select_bus_access<do_debug>(); });
    }

    bool peek_translate(u32 lin, u32 &phys_out) {
        return visit([&](auto &cpu) { return cpu.peek_translate(lin, phys_out); });
    }

    void reset() { visit([](auto &cpu) { cpu.reset(); }); }
    void request_reset() { visit([](auto &cpu) { cpu.request_reset(); }); }
    bool reset_requested() {
        return visit([](auto &cpu) { return cpu.reset_requested(); });
    }

    bool service_requested_reset() {
        return visit([](auto &cpu) { return cpu.service_requested_reset(); });
    }

    u32 step() { return visit([](auto &cpu) { return cpu.step(); }); }
    u32 step_unchecked() { return visit([](auto &cpu) { return cpu.step_unchecked(); }); }
    template<bool do_debug> requires(do_debug)
    u32 debugger_step_unchecked(u64 *scheduler_cycles = nullptr) {
        return visit([=](auto &cpu) { return cpu.debugger_step_unchecked(scheduler_cycles); });
    }

    void run(u64 *master_cycles, const i64 *next_event,
                                  u64 fallback_deadline) {
        visit([=](auto &cpu) { cpu.run(master_cycles, next_event, fallback_deadline); });
    }

    void idle_until(u64 *master_cycles, u64 deadline) {
        visit([=](auto &cpu) { cpu.idle_until(master_cycles, deadline); });
    }

    u32 step_unchecked_no_interrupt() {
        return visit([](auto &cpu) { return cpu.step_unchecked_no_interrupt(); });
    }

    bool service_pending_interrupt() {
        return visit([](auto &cpu) { return cpu.service_pending_interrupt(); });
    }

    void begin_scheduler_slice(u64 *master_cycles, const i64 *next_event,
                               u64 fallback_deadline) {
        visit([=](auto &cpu) {
            cpu.begin_scheduler_slice(master_cycles, next_event, fallback_deadline);
        });
    }

    void end_scheduler_slice() {
        visit([](auto &cpu) { cpu.end_scheduler_slice(); });
    }

    [[nodiscard]] u32 virtual_block_instruction_limit() {
        return visit([](auto &cpu) { return cpu.virtual_block_instruction_limit(); });
    }

    u32 run_virtual_block(u64 *master_cycles, const i64 *next_event,
                                               u64 fallback_deadline,
                                               u32 max_instructions) {
        return visit([=](auto &cpu) {
            return cpu.run_virtual_block(master_cycles, next_event,
                                         fallback_deadline, max_instructions);
        });
    }

    u32 finish_fault_step() { return visit([](auto &cpu) { return cpu.finish_fault_step(); }); }
    [[nodiscard]] u32 settle_virtual_block_escape(u32 current_cycles,
                                                  bool include_current) {
        return visit([=](auto &cpu) {
            return cpu.settle_virtual_block_escape(current_cycles, include_current);
        });
    }

    [[nodiscard]] u32 interrupted_step_cycles() {
        return visit([](auto &cpu) { return cpu.interrupted_step_cycles(); });
    }

    void begin_virtual_block() { visit([](auto &cpu) { cpu.begin_virtual_block(); }); }
    void end_virtual_block() { visit([](auto &cpu) { cpu.end_virtual_block(); }); }
    void code_was_written(u32 physical, u32 size) {
        visit([=](auto &cpu) { cpu.code_was_written(physical, size); });
    }

    [[nodiscard]] bool ends_virtual_block() {
        return visit([](auto &cpu) { return cpu.ends_virtual_block(); });
    }

    X86::fault_jmp_context &fault_context() {
        return visit([](auto &cpu) -> X86::fault_jmp_context & { return cpu.fault_context(); });
    }

    X86::REGS &regs() { return visit([](auto &cpu) -> X86::REGS & { return cpu.regs; }); }
    X86::native_hypercall_area &hypercall_acceleration() {
        return visit([](auto &cpu) -> X86::native_hypercall_area & {
            return cpu.hypercall_acceleration;
        });
    }

    [[nodiscard]] u32 cs_base() { return visit([](auto &cpu) { return cpu.cs_base(); }); }
    [[nodiscard]] u32 ss_base() {
        return visit([](auto &cpu) { return cpu.segd[X86::SEG_SS].base; });
    }

    [[nodiscard]] bool halted() { return visit([](auto &cpu) { return cpu.halted; }); }
    [[nodiscard]] bool pin_intr() { return visit([](auto &cpu) { return cpu.pin_INTR; }); }
    [[nodiscard]] bool pin_nmi() { return visit([](auto &cpu) { return cpu.pin_NMI; }); }
    void set_intr(bool level) { visit([level](auto &cpu) { cpu.pin_INTR = level; }); }
    [[nodiscard]] bool interrupts_enabled() {
        return visit([](auto &cpu) { return cpu.interrupts_enabled(); });
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    [[nodiscard]] bool ci_profile_enabled() {
        return visit([](auto &cpu) { return cpu.ci_profile_enabled(); });
    }

    void add_ci_profile_host_ns(u64 ns) {
        visit([ns](auto &cpu) { cpu.add_ci_profile_host_ns(ns); });
    }

    void dump_ci_profile() { visit([](auto &cpu) { cpu.dump_ci_profile(); }); }

#endif
    void reset_ctrans() { visit([](auto &cpu) { cpu.reset_ctrans(); }); }
    void begin_ctrans_frame() { visit([](auto &cpu) { cpu.begin_ctrans_frame(); }); }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    void sample_ctrans_frame() { visit([](auto &cpu) { cpu.sample_ctrans_frame(); }); }
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void pause_native_compile_frame() {
        visit([](auto &cpu) { cpu.pause_ctrans_frame(); });
    }

    void set_ad_fifo(std::vector<X86::ad_write> *f) { visit([f](auto &cpu) { cpu.ad_fifo = f; }); }
#endif
    void set_irq_record(std::vector<X86::irq_event> *f) {
        visit([f](auto &cpu) { cpu.irq_record = f; });
    }

    void set_irq_replay(const std::vector<X86::irq_event> *f) {
        visit([f](auto &cpu) {
            cpu.irq_replay = f;
            cpu.irq_replay_pos = 0;
            cpu.irq_replay_mismatch = 0;
        });
    }

    bool irq_replaying() { return visit([](auto &cpu) { return cpu.irq_replaying(); }); }
    u64 replay_next_cyc() { return visit([](auto &cpu) { return cpu.replay_next_cyc(); }); }
    size_t irq_replay_consumed() {
        return visit([](auto &cpu) { return cpu.irq_replay_pos; });
    }

    u64 irq_replay_mismatches() {
        return visit([](auto &cpu) { return cpu.irq_replay_mismatch; });
    }

    std::pair<u8, u8> irq_replay_first_mismatch() {
        return visit([](auto &cpu) {
            return std::pair<u8, u8>{cpu.irq_replay_bad_got, cpu.irq_replay_bad_expected};
        });
    }

    void set_io_record(std::vector<X86::io_event> *f) {
        visit([f](auto &cpu) { cpu.io_record = f; });
    }

    void set_io_replay(const std::vector<X86::io_event> *f) {
        visit([f](auto &cpu) {
            cpu.io_replay = f; cpu.io_replay_pos = 0; cpu.io_underrun = false; cpu.io_mismatch = 0;
            cpu.io_bad_seen = false;
        });
    }

    u64 io_mismatch() { return visit([](auto &cpu) { return cpu.io_mismatch; }); }
    bool io_underrun() { return visit([](auto &cpu) { return cpu.io_underrun; }); }
    size_t io_replay_consumed() {
        return visit([](auto &cpu) { return cpu.io_replay_pos; });
    }

    void io_first_mismatch(char *buf, size_t n) {
        visit([buf, n](auto &cpu) {
            if (!cpu.io_bad_seen) { snprintf(buf, n, "(underrun only)"); return; }
            snprintf(buf, n, "#%u: A %s port=%04x size=%u val=%08x  vs B port=%04x val=%08x",
                     cpu.io_bad_pos, cpu.io_bad_write ? "OUT" : "IN", cpu.io_bad_port, cpu.io_bad_size,
                     cpu.io_bad_got, cpu.io_bad_exp_port, cpu.io_bad_exp_val);
        });
    }
};

// 1024x768 is the top of the VBE mode list Windows' generic SVGA driver offers.
constexpr u32 VGA_STRIDE = 1024, VGA_MAX_ROWS = 768;

struct core : jsm_system {
    void print_progress_counters(u64 frame);
    explicit core(const system_config &cfg);
    ~core() override;
#if defined(PC_BOARD_DIAGNOSTICS)
    void configure_diagnostics(const diagnostic_config &options, bool benchmark = false);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    frame_gate diagnostic_frame_gate;
#endif
    cpu_dispatch cpu;
    std::mutex *frame_input_mutex{};
    bool virtual_blocks_enabled{true};
    bool fastmem_forced_off{};
    bool ev_cpu_boundary_live{};
    bool ev_cpu_boundary_irq_check{};
    breakpoints_t *cpu_breakpoints{};
#if PC_EVENT_PROFILE
    static constexpr u32 event_profile_segments = 4;
    static constexpr u32 event_profile_kinds = 12;
    bool event_profile_enabled{};
    u64 event_profile_frame_end[event_profile_segments]{};
    u64 event_profile_count[event_profile_segments][event_profile_kinds]{};
    u64 event_profile_audio_active[event_profile_segments]{};
    u64 event_profile_audio_paused[event_profile_segments]{};
    u64 event_profile_audio_speaker[event_profile_segments]{};
    u64 event_profile_audio_rate_sum[event_profile_segments]{};
    void profile_event_deadline();
    void dump_event_profile() const;
#endif
#if PC_AUDIO_STATE_PROFILE
    static constexpr u32 audio_profile_segments = 4;
    static constexpr u32 audio_profile_kinds = 14;
    static constexpr u32 audio_profile_buckets = 10;
    static constexpr u32 audio_profile_batch_reasons = 5;
    bool audio_profile_enabled{};
    u64 audio_profile_frame_end[audio_profile_segments]{};
    u64 audio_profile_count[audio_profile_segments][audio_profile_kinds]{};
    u64 audio_profile_mutation_hist[audio_profile_segments][audio_profile_buckets]{};
    u64 audio_profile_observation_hist[audio_profile_segments][audio_profile_buckets]{};
    u64 audio_profile_barrier_hist[audio_profile_segments][audio_profile_buckets]{};
    u64 audio_profile_catchup_hist[audio_profile_segments][audio_profile_buckets]{};
    u64 audio_profile_frames[audio_profile_segments]{};
    u64 audio_profile_batch_calls[audio_profile_segments][audio_profile_batch_reasons]{};
    u64 audio_profile_nonempty_batches[audio_profile_segments][audio_profile_batch_reasons]{};
    u64 audio_profile_batch_samples[audio_profile_segments][audio_profile_batch_reasons]{};
    u64 audio_profile_batch_ns[audio_profile_segments][audio_profile_batch_reasons]{};
    u64 audio_profile_sample_hash[audio_profile_segments]{};
    u64 audio_profile_irq_hash[audio_profile_segments]{};
    u64 audio_profile_frame_state_hash[audio_profile_segments]{};
    u64 audio_profile_frame_mutations{};
    u64 audio_profile_frame_observations{};
    u64 audio_profile_frame_catchups{};
    u64 audio_profile_last_barrier_sample{};
    u64 audio_profile_dma_identity{};
    u64 audio_profile_dma_hash{};
    bool audio_profile_dma_hash_valid{};
    void profile_audio_port(u16 port, bool write, u8 value = 0);
    void profile_audio_irq();
    void profile_audio_sample(f32 left, f32 right);
    void profile_audio_batch(u32 reason, u64 samples, u64 elapsed_ns);
    void profile_audio_frame();
    void dump_audio_profile() const;
    FILE *audio_txn_file{};
    u16 audio_txn_port{0xFFFF};
    u8 audio_txn_val{};
    bool audio_txn_write{};
    u64 audio_txn_count{};
    u64 audio_txn_first_cycle{}, audio_txn_last_cycle{}, audio_txn_first_frame{};
    [[nodiscard]] bool audio_txn_relevant(u16 port) const;
    void audio_txn_access(u16 port, bool write, u8 value);
    void audio_txn_flush();
    void audio_txn_note(const char *tag, u64 a = 0, u64 b = 0, u64 c = 0, u64 d = 0);
    bool audio_shadow{};
    u64 shadow_reads_checked{}, shadow_read_mismatches{};
    u64 shadow_pred{}, shadow_irqs_checked{}, shadow_irq_mismatches{};
    bool irq_lat_enabled{};
    bool irq_lat_pending{};
    u64 irq_lat_raise_cycle{};
    u64 irq_lat_hist[9]{};
    u64 irq_lat_count{}, irq_lat_max{}, irq_lat_max_at{};
#endif
    bool controller_read_waits{test_env("PC_IO_READ_WAITS") &&
                               std::strcmp(test_env("PC_IO_READ_WAITS"), "1") == 0};
    bool controller_waits_off{test_env("PC_IO_READ_WAITS") &&
                              std::strcmp(test_env("PC_IO_READ_WAITS"), "0") == 0};
    [[nodiscard]] bool controller_waits_enabled() const {
        return controller_read_waits || (clock.dynamic && !controller_waits_off);
    }
    // The IDE data port's programmed PIO cycle per 16-bit transfer: PIIX IDETIM, drive 0.
    [[nodiscard]] u32 ide_pio_cycle_ns(bool secondary) const;
#if PC_NONRAM_CENSUS
    struct nonram_count {
        u64 read[3]{};
        u64 write[3]{};
    };
    bool nonram_census_enabled{};
    u64 nonram_frame_end[4]{};
    nonram_count nonram_total{};
    nonram_count nonram_frame_start{};
    std::vector<nonram_count> nonram_frames{};
    std::unordered_map<u32, std::array<u64, 8>> nonram_pages{};
    [[nodiscard]] bool cpu_bus_span_is_ram(u32 addr, u32 size, bool write) const;
    void note_cpu_nonram(u32 addr, u32 size, bool write);
    void sample_cpu_nonram_frame();
    void dump_cpu_nonram_census() const;
#endif
    cpu_kind cpu_type{cpu_kind::i80386};
    bool boot_cdrom{};
    sound_kind sound_type{sound_kind::adlib};
    CLOCK clock{};
    struct dynamic_clock_governor_t {
        bool enabled{};
        DYNAMIC_CLOCK_CONTROL control{};
        std::chrono::steady_clock::time_point frame_work_started{};
    } dynamic_clock_governor{};
    struct dynamic_service_t : DYNAMIC::service {
        u64 resume_counter{};
        u64 frame_late[8]{};
        u64 stall_ticks{};
        u64 slice_end_counter{}, slice_interrupts{}, slice_retries{};
        struct { u64 pc, visits; } slice_pcs[8]{};
        void note_visit(u64 host_pc) {
            if (!stall_ticks) return;
            for (auto &entry : slice_pcs) {
                if (entry.visits && entry.pc != host_pc) continue;
                entry.pc = host_pc;
                entry.visits++;
                return;
            }
        }
        u64 lateness_ns_sum{}, lateness_ns_max{};
        u64 slice_wait_ticks{};
        u64 rate_ticks[6]{}, idle_ticks{};
        struct census_entry { const void *key; u64 due_now, rearms, retries; };
        census_entry event_census[16]{}, retry_census[32]{};
        void note(const void *key, u64 census_entry::*field) {
            const bool retry = field == &census_entry::retries;
            census_entry *const table = retry ? retry_census : event_census;
            for (size_t n = 0; n < (retry ? 32u : 16u); ++n) {
                auto &entry = table[n];
                if (entry.key != key && entry.key) continue;
                entry.key = key;
                ++(entry.*field);
                return;
            }
        }
    } dynamic_service{};
    u64 dynamic_stall_us{};
    [[nodiscard]] bool dynamic_ready() const {
        return clock.dynamic && clock.host.ready();
    }

    template<class Registers>
    u64 dynamic_timer_interrupt(u64 host_pc, u64 counter_now, bool generated_code,
                               const Registers &registers) {
        if (!clock.dynamic_slice_active || dynamic_service.pacing_wait) return 0;
        dynamic_service.interrupts++;
        const auto forced = cpu.visit([&](auto &selected) {
            return static_cast<u8>(
                selected.force_scheduler_deadline(host_pc, generated_code, registers));
        });
        enum : u8 { retry, memory, checkpoint, already };
        if (forced == memory) clock.cpu_slice.deadline = 0;
        dynamic_service.slice_interrupts++;
        dynamic_service.note_visit(host_pc);
        if (forced == retry) {
            dynamic_service.retries++;
            dynamic_service.slice_retries++;
            dynamic_service.note(reinterpret_cast<const void *>(host_pc),
                                &dynamic_service_t::census_entry::retries);
        }
        else if (forced != already) dynamic_service.forced++;
        return counter_now + clock.host.watchdog_ticks;
    }
    void print_dynamic_census() const;
    [[nodiscard]] u64 host_wait_ns() const override {
        const u64 hz = clock.host.counter_hz;
        return hz ? static_cast<u64>(static_cast<double>(dynamic_service.pacer.hold_ticks + dynamic_service.idle_ticks) * 1e9 /
                                     static_cast<double>(hz))
                  : 0;
    }
#if defined(PC_IRQ_CENSUS)
    struct { u64 pit_edges, raises, edge_board; u64 ack_latency[7]; } irq0_census{};
    void print_irq_census() const;
#endif
    scheduler_t scheduler{&clock.master_cycles};
    VGA vga{};
    PIC8259::core pic[2]{};
    PIT8254::core pit{};
    KBC8042::core kbc{};
    MC146818::core cmos{};
    DMA8237::core dma[2]{};
    FDC82077::core fdc{};
    UART8250::core com1{}; // 3F8-3FF, IRQ4
    pc_device::at_keyboard_connection attached_keyboard{};
    pc_device::serial_mouse_connection attached_mouse{};
    pc_device::ps2_mouse_connection attached_ps2_mouse{};
    pc_device::gameport_connection attached_gameport{};
    ATA::core ata{};
    simplebuf8 hdd_mapping{};
    YMF262::core opl3{};
    struct sb16_t {
        enum class codec_t : u8 { pcm, adpcm2, adpcm3, adpcm4 };
        u8 mixer_index{};
        u8 mixer[256]{};
        u8 asp[256]{};
        u8 reply[64]{};
        u8 reply_read{}, reply_write{};
        u8 command{}, args[4]{}, args_have{}, args_need{};
        u8 test_register{}, e2_value{0xAA}, e2_count{};
        u8 adpcm_reference{0x80}, adpcm_step{}, adpcm_byte{}, adpcm_bits{};
        bool reset_asserted{};
        bool reset_wait{};
        bool speaker_enabled{true};
        bool active{}, paused{}, auto_init{}, exit_auto{}, input{}, silence{}, direct_dac{};
        bool bits16{}, stereo{}, signed_pcm{}, fifo{};
        bool adpcm_needs_reference{}, adpcm_finish_pending{}, e2_pending{};
        bool irq8_pending{}, irq16_pending{}, irq_asserted{};
        bool midi_uart{}, midi_irq{};
        codec_t codec{codec_t::pcm};
        u32 sample_rate{22050};
        u32 phase{};
        u32 block_size{1}, block_remaining{1};
        u32 write_status_reads{};
        u8 e2_pending_value{};
        f32 sample_l{}, sample_r{}, filtered_l{}, filtered_r{};
        u64 reset_event_id{};
        bool reset_event_live{};
        u64 audio_event_id{}, audio_event_sample{};
        bool audio_event_live{};
        u64 io_reads{}, io_writes{}, dma_units{}, blocks{};
    } sb16{};
    struct isapnp_t {
        enum class state : u8 { wait_key, sleep, isolation, config };
        state phase{state::wait_key};
        u8 key_pos{};
        u8 addr{}; // last write to 279h: which register A79h and the read port refer to
        u16 read_port{}; // relocatable read-data address, chosen by the host
        u8 csn{}; // Card Select Number, 0 until the host assigns one
        u8 ld{}; // selected logical device
        u8 iso_bit{}; // 0..71 through the serial identifier during isolation
        bool iso_second{}; // second of the two reads that carry one isolation bit
        bool active{}; // host has activated the logical device: register 30h
        u8 config[0x50]{}; // registers 31h and up, as written
        u16 rom_pos{}, rom_len{};
        u8 rom[128]{}; // serial identifier followed by the resource-data tags
    } isapnp{};
    struct mpu401_t { // the MIDI port at 330h that the SB16 carries
        bool uart{};
        u8 rx[16]{};
        u8 rx_head{}, rx_tail{};
    } mpu{};
    SCSI::device cdrom{}; // ATAPI CD-ROM, device 1 on the IDE channel
    void (*media_inserted)(core &){};
    floppy::pc::DISC floppy_disc{};
    std::vector<u8> hdd_image;

    u8 *RAM{};
    u8 *host_mmu_window{};
    u8 *host_mmu_write_window{};
    u32 *host_mmu_physical_page{};
    std::vector<u8> floppy_image;
    char floppy_name[256]{};
    u32 RAM_size{};
    bool host_mmu_requested{};
    bool host_mmu_enabled{};
    u8 BIOS[0x20000]{}; // up to 128 KB (0xE0000-0xFFFFF); 64 KB ROMs load at the top (0xF0000)
    u8 BIOS_micronics[0x20000]{};
    u8 BIOS_seabios[0x20000]{};
    u8 BIOS_bochs[0x20000]{};
    u8 BIOS_bx6[0x20000]{};
    u32 BIOS_micronics_size{}, BIOS_bochs_size{}, BIOS_seabios_size{}, BIOS_bx6_size{};
    u8 VGA_micronics[0x8000]{};
    u8 VGA_bochs[0x8000]{};
    u32 VGA_micronics_size{}, VGA_bochs_size{};
    u8 opt_rom[0x8000]{}; // adapter ROM scanned by POST at 0xC8000
    u32 opt_rom_size{};
    u32 bios_base{0xF0000};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    bool guest_debug_log{};
#endif
    char bios_msg[256]{};
    u32 bios_msg_n{};
    u32 shutdown_match{}; // how much of "Shutdown" port 0x8900 has spelled out so far
    bool guest_power_off{};
    u8 drive_activity{};
    struct bus_access { u32 address; u32 value; u8 size; u32 eip; u64 cycle; };
#if PC_LOCKSTEP_DIAG
    std::vector<bus_access> *lockstep_writes{};
    std::vector<bus_access> *lockstep_reads{};
#endif

    struct {
        physical_io_device chassis{};
        physical_io_device floppy{};
        physical_io_device cdrom{};
        physical_io_device display{};
        physical_io_device audio{};
        physical_io_device cmos{};
        physical_io_device rtc{};
        physical_io_device hard_disk{};
    } pios{};
    u8 *cur_output{};
    bool skip_frame_output{};
    audio_output_ring *audio_ring{};

    struct {
        bool a20_port92{};
        u8 port61{};
        u8 post_code{};
        u8 dma_page[16]{}; // 80h-8Fh page-register latches; POST writes test patterns
        u64 last_post_log{};
        u64 pit_phase[3]{};
        u64 pit_last[3]{};
        u64 sample_base{};
        u64 sample_no{};
        struct opl_timer_t {
            u64 sched_id{};
            u64 start_cycle{};
            u64 next_cycle{};
            bool still_sched{};
            u8 start_value{};
        } opl_timer[2]{};
        u64 gameport_strobe{};
        u32 pci_config_addr{};
        u16 pci_ide_command{0x0005};
        u32 pci_ide_bar4{0x0000C001}; // bus-master IDE base: 16-byte I/O BAR
        u8 pci_ide_idetim[4]{}; // IDETIM primary/secondary: POST sets bit 15
                                                            // (decode enable) per channel; the OS reads it back
        u8 pci_pirq[4]{0x80, 0x80, 0x80, 0x80}; // PIIX3 PIRQA#-PIRQD# route control, 80h = disabled
        u8 pci_ide_intline{14}; // interrupt line register: POST writes it,
                                                            // the OS reads its routing back from it
        struct { u8 command, status; u32 table; } ide_bm[2]{}; // bus-master IDE channels (BMIBA)
        u64 ide_dma_ready{};
        u64 ide_dma_commands{};
        u8 pci_pam[7]{}; // 441FX PAM0-PAM6 (regs 59h-5Fh): C0000-FFFFF shadow RAM
        bool kbd_state[256]{};
    } io{};
    board_kind board{board_kind::compatible};
    bx6_chipset bx6{};
    std::unique_ptr<geforce3> agp_card;
    bool fit_agp_card(const geforce3::profile &card, std::span<const u8> vbios);
    bool agp_forwards(u32 address, u32 width) const;
    bool agp_vga_port(u16 port) const;
    bool agp_vga_memory(u32 address) const;
    bool agp_card_read(u32 address, u8 width, u32 &value);
    bool agp_card_write(u32 address, u8 width, u32 value);
    u8 vga_input_status1() const;
    u32 vga_scanline() const;
    bool ev_frame_live{}, ev_irq0_live{}, ev_kbc_live{}, ev_bat_live{}, ev_line_live{},
        ev_step_live{}, ev_sample_live{}, ev_fdc_live{}, ev_rtc_live{}, ev_ata_live{},
        ev_bx6_smbus_live{}, ev_card_poll_live{};
    u64 ev_ata_id{};
    u64 ev_ide_dma_id{};
    bool ev_ide_dma_live{};
    u64 ev_bx6_smbus_id{};
    u64 ev_irq0_id{};

    struct {
        i64 cycles_left{};
        bool described_inputs{};
    } jsm{};

    [[nodiscard]] bool a20_enabled() const { return kbc.a20 || io.a20_port92; }
    // 441FX PAM attribute for an address in C0000-FFFFF: bit 0 = reads decode to DRAM,
    // bit 1 = writes decode to DRAM. PAM0[5:4] covers the 64K F segment; PAM1-PAM6 split
    // C0000-EFFFF into 16K granules, low nibble then high nibble of each register.
    [[nodiscard]] u8 pam_attr(u32 addr) const {
        if (addr >= 0xF0000) return (io.pci_pam[0] >> 4) & 3;
        const u32 granule = (addr - 0xC0000) >> 14;
        const u8 reg = io.pci_pam[1 + (granule >> 1)];
        return ((granule & 1) ? (reg >> 4) : reg) & 3;
    }
    template<bool do_debug> u8 mem_read8(u32 addr);
    template<bool do_debug> u16 mem_read16(u32 addr);
    template<bool do_debug> u32 mem_read32(u32 addr);
    template<bool do_debug> void mem_write8(u32 addr, u8 val);
    template<bool do_debug> void mem_write16(u32 addr, u16 val);
    template<bool do_debug> void mem_write32(u32 addr, u32 val);
    u8 mem_read8_raw(u32 addr);
    u16 mem_read16_raw(u32 addr);
    u32 mem_read32_raw(u32 addr);
    void mem_write8_raw(u32 addr, u8 val);
    void mem_write16_raw(u32 addr, u16 val);
    void mem_write32_raw(u32 addr, u32 val);
    u8 mem_read8_debug(u32 addr);
    u16 mem_read16_debug(u32 addr);
    u32 mem_read32_debug(u32 addr);
    void mem_write8_debug(u32 addr, u8 val);
    void mem_write16_debug(u32 addr, u16 val);
    void mem_write32_debug(u32 addr, u32 val);
    u8 mem_read8(u32 addr);
    u16 mem_read16(u32 addr);
    u32 mem_read32(u32 addr);
    void mem_write8(u32 addr, u8 val);
    void mem_write16(u32 addr, u16 val);
    void mem_write32(u32 addr, u32 val);
    template<bool do_debug> u8 io_read8(u16 port);
    u8 io_read8_raw(u16 port);
    u8 io_read8_device(u16 port);
    u8 io_read8(u16 port);
    template<bool do_debug> void io_write8(u16 port, u8 val);
    void io_write8_raw(u16 port, u8 val);
    void io_write8(u16 port, u8 val);
    void opl_timer_cancel(u8 timer_number);
    void audio_catchup(u64 target_cycle, u32 reason);
    void audio_reschedule_sb16();
    void opl_timer_schedule(u8 timer_number, u64 start_cycle);
    void opl_timers_after_write(const bool was_enabled[2], const u8 old_reload[2]);
    [[nodiscard]] u8 opl_timer_value(u8 timer_number, u64 at_cycle) const;
    void sb16_reset();
    void sb16_mixer_reset();
    u8 sb16_read(u16 port);
    void sb16_write(u16 port, u8 val);
    void sb16_command(u8 val);
    void sb16_execute();
    void sb16_reply(u8 val);
    void sb16_irq(bool bits16);
    void sb16_ack_irq(bool bits16);
    void sb16_generate(f32 &left, f32 &right);
    static void ev_sb16_reset(void *ptr, u64 key, u64 clock, u32 jitter);
    bool guest_read(u32 lin, void *dst, u32 len);
    bool guest_write(u32 lin, const void *src, u32 len);
    void isapnp_reset();
    void isapnp_build_resources();
    void isapnp_apply_config();
    void isapnp_address_write(u8 val);
    void isapnp_data_write(u8 val);
    u8 isapnp_data_read();
    void mpu401_reset();
    void mpu401_push(u8 val);
    u8 mpu401_read(u16 port);
    void mpu401_write(u16 port, u8 val);
    template<bool do_debug> u16 io_read16(u16 port);
    template<bool do_debug> u32 io_read32(u16 port);
    template<bool do_debug> void io_write16(u16 port, u16 val);
    template<bool do_debug> void io_write32(u16 port, u32 val);
    u16 io_read16_raw(u16 port);
    u32 io_read32_raw(u16 port);
    void io_write16_raw(u16 port, u16 val);
    void io_write32_raw(u16 port, u32 val);
    u8 io_read8_debug(u16 port);
    u16 io_read16_debug(u16 port);
    u32 io_read32_debug(u16 port);
    void io_write8_debug(u16 port, u8 val);
    void io_write16_debug(u16 port, u16 val);
    void io_write32_debug(u16 port, u32 val);
    u16 io_read16(u16 port);
    u32 io_read32(u16 port);
    void io_write16(u16 port, u16 val);
    void io_write32(u16 port, u32 val);
    u8 pci_config_read8(u16 port) const;
    void pci_config_write8(u16 port, u8 val);
    u8 bx6_pci_read8(u8 dev, u8 fn, u8 reg) const;
    void bx6_pci_write8(u8 dev, u8 fn, u8 reg, u8 val);
    // Type-1 cycles the AGP bridge forwards to its secondary bus.
    u8 bx6_secondary_read8(u8 bus, u8 dev, u8 fn, u8 reg) const;
    void bx6_secondary_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val);
    bool bx6_pm_decodes(u16 port) const;
    u8 bx6_pm_read8(u16 port);
    void bx6_pm_write8(u16 port, u8 value);
    bool bx6_smbus_decodes(u16 port) const;
    u8 bx6_smbus_read8(u16 port);
    void bx6_smbus_write8(u16 port, u8 value);
    void bx6_smbus_reschedule();
    void bx6_card_wake(u64 ns);
    void bx6_smbus_cancel_event();
    void bx6_smbus_update_irq();
    void bx6_card_update_irq();
    // The PIIX4E's edge/level control registers select level-sensitive PCI interrupt inputs.
    [[nodiscard]] bool bx6_elcr_decodes(u16 port) const {
        return board == board_kind::bx6 && (port == 0x4d0 || port == 0x4d1);
    }
    i32 bx6_card_irq{-1}; // ISA IRQ the card's INTA currently drives
    bool bx6_card_irq_level{};
    u64 bx6_now_ns() const;
    u8 bios_read(u32 offset);
    void bios_write(u32 offset, u8 value);
    void update_intr();
    void request_cpu_boundary(bool irq_check = false);
    static void scheduler_deadline_changed(void *ptr);
    void charge_port_wait(u16 port, u8 width, bool write);
#if defined(PC_CI_RUNTIME_PROFILES)
    std::unordered_map<u64, std::array<u64, 2>> port_phase_census{};
    void dump_port_phase_census() const;
#endif
    void update_dynamic_clock_governor();
    template<bool do_debug>
    static void run_block(void *ptr, u64 num_cycles, u64 clock, u32 jitter);
    void dynamic_resume();
    void dynamic_suspend();
    enum class timing : u8 { fixed, paced, uncapped };
    std::atomic<i32> timing_request{-1};
    std::atomic<i32> sse_exact_request{-1};
    bool dynamic_host_ready{};
    std::atomic<u32> timing_generation{};
    void apply_timing_request();
    void apply_sse_exact_request();
    bool enter_dynamic_timing(bool paced);
    void leave_dynamic_timing();
    void set_dynamic_pacing(bool paced);
    void dynamic_refresh_tsc();
    void dynamic_host_work(u64 began);
    void begin_dynamic_slice(u64 event_board);
    [[nodiscard]] bool pace_dynamic_slice();
    void schedule_dynamic_slice();
    void end_dynamic_slice(bool idle);
    static void ev_frame(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_irq0(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_kbc(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_ata(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_bx6_smbus(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_card_poll(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_bat(void *ptr, u64 key, u64 clock, u32 jitter);
    u64 bat_cpu_due{};
    static void ev_sample(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_opl_timer(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_fdc(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_rtc(void *ptr, u64 key, u64 clock, u32 jitter);
    void fdc_start_command();
    void fdc_irq();
    void ata_irq();
    void ata_cancel_event();
    [[nodiscard]] bool ide_bm_decodes(u16 port) const;
    [[nodiscard]] u8 ide_bm_read8(u16 port) const;
    void ide_bm_write8(u16 port, u8 val);
    void ide_dma_command();
    void ide_dma_kick();
    void ide_dma_cancel();
    void ide_dma_transfer();
    static void ev_ide_dma(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_noop(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_cpu_boundary(void *ptr, u64 key, u64 clock, u32 jitter);
    void pit_catchup(u8 channel_mask = 0x07);
    void sched_irq0();
    void kbc_kick(u64 delay_ns);
    void ata_kick(u64 delay_ns);
    // A drive with the data already buffered turns its next DRQ around in microseconds.
    static constexpr u64 ATA_SHORT_BUSY_NS = 2'000;
    void schedule_events();
    void sample_keyboard();
    void sample_mouse();
    [[nodiscard]] bool timed_mouse_reports() const {
        return clock.dynamic && attached_ps2_mouse && attached_ps2_mouse.timed();
    }
    static void ev_mouse_report(void *ptr, u64 key, u64 clock, u32 jitter);
    bool ev_mouse_report_live{};
    u64 frontend_host_ns{};
    u64 input_host_ns{}, input_board{};
    static void receive_keyboard_byte(void *context, u8 value);
    static void com1_irq(void *ctx, bool level);
    bool com1_level{};

    template<bool do_debug> static u8 bus_rd8(void *ptr, u32 addr);
    template<bool do_debug> static u16 bus_rd16(void *ptr, u32 addr);
    template<bool do_debug> static u32 bus_rd32(void *ptr, u32 addr);
    template<bool do_debug> static void bus_wr8(void *ptr, u32 addr, u8 val);
    template<bool do_debug> static void bus_wr16(void *ptr, u32 addr, u16 val);
    template<bool do_debug> static void bus_wr32(void *ptr, u32 addr, u32 val);
    template<bool do_debug> static u8 bus_in8(void *ptr, u16 port);
    static void cpu_block_boundary(void *ptr);
    static void cpu_interrupt_boundary(void *ptr);
    template<bool do_debug> static void bus_out8(void *ptr, u16 port, u8 val);
    template<bool do_debug> static u16 bus_in16(void *ptr, u16 port);
    template<bool do_debug> static u32 bus_in32(void *ptr, u16 port);
    template<bool do_debug> static void bus_out16(void *ptr, u16 port, u16 val);
    template<bool do_debug> static void bus_out32(void *ptr, u16 port, u32 val);
    static u8 intr_ack_thunk(void *ptr);
    // FERR# from the FPU. On an AT the chipset latches it into IRQ 13; the handler clears the
    // latch by writing port 0xF0.
    static void ferr_thunk(void *ptr, bool asserted);
    bool fpu_ferr_latch{};

    // The real Micronics ROM wants the AT CMOS layout it shipped with: fixed-disk type numbers,
    // its own private bytes; an emulator BIOS auto-detects the drives over ATA and reads a
    // different set of CMOS cells, including the boot order.
    enum class bios_kind : u8 { micronics, bochs, seabios, bx6 };
    bios_kind bios_type{bios_kind::micronics};
    bios_kind requested_bios{bios_kind::micronics};

    void setup_crt(JSM_DISPLAY &d);
    void set_display_size(u32 w, u32 h, bool graphics);
    u8 gameport_read();
    // The frontend runs the machine again after stopping it: the next resume re-anchors the clock to now, so
    // the stop is not guest time. Any other gap between frames (a slow host frame) is guest time. Keyed on
    // play(), which comes while the machine is stopped, so the resume it marks follows the gap.
    std::atomic<bool> play_signaled{false};
    void play() final;
    void pause() final;
    void stop() final;
    void get_framevars(framevars &out) final;
    void reset() final;
    host_fs shared_fs{};
    u16 shfs_drive{18}; // 0=A:, so 18 = S:
    void *shfs_finds[16]{};
    // DOS overwrites the INT 2Fh and INT 28h vectors during its own startup, so a hook
    // placed at POST cannot survive.
    struct {
        u16 seg{}, handler{}, idle{}, old2f{}, old28{}, int21{}, old21{};
        u16 mouse33{}, irq4{}, old33{}, old0c{};
        u16 int10{}, old10{};
        bool armed{}, hooked{}, int10_done{};
    } shfs_stub{};
    u16 vbe_reported_depth{};
    void vbe_unsupported_depth();
    glide_frontend glide{};
    // A synced grBufferSwap waits while too many swaps are pending, as the Glide library does:
    // its default wait threshold.
    static constexpr u32 GLIDE_SWAP_PENDING_WAIT = 3;
    bool glide_swap_stall{};
    void glide_reset();
    glide_hypercall_acceleration &glide_acceleration();
    bool glide_hypercall(u8 fn);
    static bool glide_native_hypercall_plan(u8 fn, X86::native_hypercall_plan &plan);
    void shfs_try_hook();
    u32 shfs_next_find{};
    void set_shared_fs(const host_fs *fs) final;
    static bool hypercall_thunk(void *ctx, u8 fn);
    void hypercall(u8 fn);
    [[nodiscard]] u32 shfs_lin(u16 seg, u16 off) const;
    void shfs_read_path(u16 seg, u16 off, char *out, u32 max);
    void shfs_write_entry(u16 seg, u16 off, const host_fs_entry &e);

    void ensure_cmos_bound();
    void persistent_stores_bound() final { ensure_cmos_bound(); }
    void cmos_defaults();
    void cmos_sync_fixed_disk_bytes();
    void sync_rtc_pio();
    bool get_current_rtc_epoch(i64 &epoch_out) final;
    bool set_current_rtc_epoch(i64 epoch) final;
    bool set_current_rtc_local(i64 local_seconds) final;

    // One entry of the AT fixed-disk table: the CMOS type number and the geometry it stands for.
    struct at_disk_type { u8 type; u32 cyls, heads, spt; };
    const at_disk_type &pick_disk_type() const;
    void configure_disk_geometry();
    void cmos_checksum();
    bool attach_hdd_dir(const char *dirpath);
    void set_disk_timing(i32 model);
    u32 finish_frame() final;
    void reset_host_mmu_profile();
    void option_changed(const char *key, i32 value) final;
    u32 finish_scanline() final;
    u32 step_master(u32 howmany) final;
    void load_BIOS(multi_file_set &mfs) final;
    void select_bios(bios_kind kind);
    void resize_ram(u32 mb);
    [[nodiscard]] u8 *ram_at(u32 physical) const {
        return RAM + physical;
    }
    [[nodiscard]] u8 ram_watchers(u32 physical, u32 bytes);
    void device_write(u32 physical, const void *data, u32 bytes);
    void settle_ram(u32, u32) {}
    void code_written(u32 physical, u32 bytes) { cpu.code_was_written(physical, bytes); }
    void set_host_mmu(bool enabled, bool internal_teardown = false);
    bool host_mmu_fault(u32 linear, bool write, const u64 *host_gprs, u64 host_pc,
                        const u64 *host_vregs = nullptr, u64 *resume_pc = nullptr,
                        bool aperture_overrun = false, const u64 *host_flags = nullptr,
                        const void *host_fxsave = nullptr);
    bool host_mmu_prepare_alias(u32 linear, u32 physical, bool write);
    struct el1_read_page_result {
        enum class kind : u8 { map, reflect, reject } action{kind::reject};
        u8 *host_page{};
        u32 physical_page{};
        u32 fault_error{};
    };
    el1_read_page_result el1_native_read_fault(u32 linear, bool write,
                                               const u64 *host_gprs, u64 host_pc,
                                               const u64 *host_vregs);
    void el1_native_read_resume();
    [[noreturn]] void el1_native_reflect_fault(u32 linear, u32 error);
    void refresh_fast_ram();
    // A20 is only ever changed by a port write.
    bool fast_ram_a20{};
    void sync_fast_ram_a20() { if (a20_enabled() != fast_ram_a20) refresh_fast_ram(); }
    void describe_io() final;
    bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) final;
    void set_audio_ring(audio_output_ring *ring) final;
    void save_state(serialized_state &state) final;
    void load_state(serialized_state &state, deserialize_ret &ret) final;
    void setup_debugger_interface(debugger_interface &intf) final;
};

} // namespace PC
