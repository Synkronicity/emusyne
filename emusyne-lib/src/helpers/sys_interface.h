#pragma once

#include <component/cpu/x86/execution_config.h>
#include <helpers/enums.h>
#include <helpers/hardware_catalog.h>
#include <helpers/physical_io.h>
#include <helpers/audio_ring.h>
#include <helpers/serialize/serialize.h>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "debugger/debugger.h"

struct jsm_core_option_choice {
    char label[64]{};
    i32 value{};
};

struct jsm_core_option {
    static constexpr i32 MAX_CHOICES = 16;

    char key[64]{}; // ini storage key,  e.g. "arm7_mode"
    char label[64]{}; // display label,    e.g. "ARM7 CPU Mode"

    enum Kind { OPTION_ENUM, OPTION_BOOL, OPTION_STRING, OPTION_BUTTON } kind = OPTION_ENUM;

    bool runtime_only = false;
    bool construct_only = false;
    bool as_combo = true;
    bool record = true;
    core_option_consumer consumer{COC_core};
    config_apply_phase apply_phase{CAP_runtime};
    const core_option_description *description{};

    jsm_core_option_choice choices[MAX_CHOICES]{};
    i32 num_choices = 0;
    i32 value = 0;
    char str_value[256]{}; // current value for OPTION_STRING

    void add_choice(const char *lbl, i32 val) {
        if (num_choices >= MAX_CHOICES) {
            fprintf(stderr, "core option %s: choice \"%s\" past MAX_CHOICES (%d) dropped\n",
                    key, lbl, MAX_CHOICES);
            return;
        }
        snprintf(choices[num_choices].label, sizeof(choices[0].label), "%s", lbl);
        choices[num_choices].value = val;
        num_choices++;
    }
    // Returns the index of the choice whose .value == this->value (or 0)
    i32 choice_index() const {
        for (i32 i = 0; i < num_choices; i++)
            if (choices[i].value == value) return i;
        return 0;
    }
};

// ─────────────────────────────────────────────────────────────────────────────

struct framevars {
    u64 master_frame{};
    i32 x{};
    u32 scanline{};
    u32 last_used_buffer{};
    u64 master_cycle{};
    u64 cpu_cycle{};
    bool cpu_cycle_valid{};
    u64 cpu_idle_cycle{};
    u64 cpu_fence_cycle{};
    u64 executed_instructions{};
    u64 executed_blocks{};
    u64 cpu_mode_instructions[4]{}; // real, protected/unpaged, protected/paged, VM86
    u32 cpu_mode_flags{}; // PE, PG, VM, CS.D and CPL
    bool cpu_profile_valid{};
    u64 sync_hash{};
    // The GUEST asked the machine to switch off: APM "set system power state: off".
    bool power_off_requested{};
    u8 drive_activity{};
};

// A frontend's on-screen stats, as any core gives them (jsm_system::get_perf): counts since
// power-on, read from the frontend's thread while the machine runs; the frontend takes their
// changes over its window. Pictures: each way the guest can show one (a flip, a copy into the
// buffer on screen, ...); the rate is the largest change. CPU: each hardware thread's cycles
// emulated (time asleep credited at its own rate, as the real thread spends it) and the cycles the
// real thread could have run in the same time (its capacity: its share of its core), in the same
// unit: its speed is the one's change over the other's.
struct perf_report {
    static constexpr u32 MAX_PICTURE_COUNTS = 3, MAX_THREADS = 8;
    u32 picture_counts{};
    u64 pictures[MAX_PICTURE_COUNTS]{};
    u32 threads{}; // 0: no CPU speed (the core is not counting cycles)
    struct cpu_thread {
        u64 cycles{}, capacity{};
    } thread[MAX_THREADS]{};
    // Each new picture the player sees (one a frame, however the guest showed it): the machine's time
    // since the one before, in ms (a steady 30 fps game on a 59.94 Hz display: 33.37), into a ring;
    // frame_seq counts every one written since power-on, the newest at (frame_seq - 1) % FRAME_RING.
    // The frontend takes those newer than the last it saw (a frame-time graph). 0: the core keeps none.
    static constexpr u32 FRAME_RING = 128;
    u64 frame_seq{};
    float frame_ms[FRAME_RING]{};
    // The core's own parts on the host and how long each has worked since power-on: which one a slow stretch waits for (the
    // performance log). 0: none counted.
    static constexpr u32 MAX_HOST_PARTS = 12;
    u32 host_parts{};
    struct host_part {
        const char *name{};
        u64 busy_ns{};
    } host_part[MAX_HOST_PARTS]{};
};

struct deserialize_ret {
    char reason[50]{};
    u32 success{};
};

// Per-system construction configuration passed before describe_io() runs.
struct system_config {
    char slots[8][64]{}; // card name per slot ("disk2", "empty", etc.)
    X86::execution_config pc_execution{.native = true};
    i32 pc_cpu{2}; // 0=8086, 1=80286, 2=80386, 3=80486
    i32 pc_board{0}; // 0=compatible PC, 1=Abit BX6
    i32 pc_bios{1}; // 0=Micronics, 1=Bochs family, 2=Award BX6
    i32 pc_bios_rev{}; // Bochs only: 0=legacy ROM, 1=Bochs 3 rombios32
    i32 pc_sound{2}; // 0=none, 1=AdLib, 2=Sound Blaster 16
    i32 pc_ram_mb{12};
    i32 pc_boot_cdrom{0}; // 0 = hard disk first, 1 = CD-ROM first (El Torito install media)
    i32 pc_disk_model{2}; // 1=5400 RPM, 2=7200 RPM
    i32 pc_video{0}; // 0=ISA VGA, 1=GeForce3 Ti 500 in the BX6's AGP slot
    // Board crystal in MHz: real boards shipped the same part at several speeds.
    i32 pc_cpu_mhz{33};
    struct { u32 min_mhz{}, max_mhz{}; } pc_realtime_clock;
    bool pc_dynamic{};
    bool pc_dynamic_paced{};

    i32 xbox_memory_overhead_percent{5};
    bool xbox_debug_serial{};
    // paced: near the real console's 733 MHz
    bool xbox_dynamic{};
    bool xbox_dynamic_paced{};
    bool xbox_honest_fences{};
    bool xbox_run_ahead_fences{};
    i32 quadra_ram_mb{8};
    i32 cosmac_vip_ram_kb{2};
    bool c64_light_pen{};
};

struct machine_construction_request;
struct configuration_error;
struct emulation_session;
struct session_error;

jsm_system *new_system(jsm::systems which, const system_config &cfg = {});

jsm::systems refine_kind_from_rom(jsm::systems which, const u8 *data, u32 size);

void populate_core_options(jsm::systems which, std::vector<jsm_core_option> &out);

i32 core_option_default(jsm::systems which, const char *key, i32 fallback = 0);

struct host_fs;
namespace NET { struct link; }

struct jsm_system {
public:
    virtual ~jsm_system() = default;

    char label[100]{};

    jsm::systems kind{}; // Which system is it?
    std::function<std::string(const char *extension)> dump_path;
    virtual u32 finish_frame() { return 0; };
    virtual u32 finish_scanline() { return 0; };
    virtual u32 step_master(u32) { return 0; };
    virtual void power_on() { reset(); };
    virtual void power_off() { stop(); };
    virtual void reset() {};
    virtual void load_BIOS(multi_file_set &mfs) {};
    virtual void describe_io() {};
    virtual bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error);
    virtual void get_framevars(framevars &out) {};
    // The on-screen stats' counts (perf_report), read from any thread; false: the core gives none.
    virtual bool get_perf(perf_report & /*out*/) { return false; }

    virtual bool get_current_rtc_epoch(i64 & /*epoch_out*/) { return false; }

    virtual bool set_current_rtc_epoch(i64 /*epoch*/) { return false; }
    virtual bool set_current_rtc_local(i64 /*local_seconds*/) { return false; }

    virtual void sideload(multi_file_set &mfs) {};
    virtual void runtime_sideload(multi_file_set &mfs) { sideload(mfs); };

    virtual void set_audio_ring(audio_output_ring * /*ring*/) {}
    virtual void audio_rings_ready() {}
    virtual void play() {};
    virtual void pause() {};
    virtual void stop() {};
    // Fast forward for a system whose time follows the host's clock, which goes no faster for not being paced: its
    // clock at percent of the host's from its next frame on, 100 as it ends. From the frontend's thread.
    virtual void set_clock_speed(u32 /*percent*/) {}
    // The host time the machine has spent waiting for its clock (held to it, idle until an event, parked in a wait
    // loop), a running total in nanoseconds: a frontend's time for a frame less what this grew by is the machine's
    // work. Read from the thread that runs the machine.
    [[nodiscard]] virtual u64 host_wait_ns() const { return 0; }

    virtual void setup_debugger_interface(debugger_interface &intf) {};

    virtual bool prepare_testbench() { return false; }
    virtual bool get_testbench_result(u8 & /*result*/) const { return false; }

    struct {
        bool save_state = false, load_BIOS = false, sideload = false, set_audio_ring = false;
        u32 max_loaded_files = 0;
        u32 max_loaded_folders = 0;
        bool shared_folder = false;
    } has{};

    virtual void set_shared_fs(const host_fs * /*fs*/) {}
    virtual NET::link *network_link() { return nullptr; }

    virtual void save_state(serialized_state &state) {};
    virtual void load_state(serialized_state &state, deserialize_ret &ret) {};

    virtual void persistent_stores_bound() {}

    virtual u32 save_state_version() const { return 1; }

    std::vector<jsm_core_option> options{};
    virtual void option_changed(const char *key, i32 value) {}
    // A value given for this launch alone (a command line's --option), told before option_changed applies it: what the
    // machine keeps for later launches (the Xbox's EEPROM in its disk's .nvram) leaves it out, unless the option is
    // changed again during the launch.
    virtual void option_for_launch(const char *key, i32 value) {}

    // Called before describe_io() to configure expansion slots.
    // card_name is a stable string token (e.g. "disk2", "empty").
    virtual void configure_slot(u32 /*slot_num*/, const char * /*card_name*/) {}

    std::vector<debugger_widget> opts{};
};
