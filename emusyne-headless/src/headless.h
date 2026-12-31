#pragma once

#include "helpers/machine_container.h"
#include "helpers/local_time.h"

#include "helpers/sys_interface.h"
#include "helpers/machine_instance.h"
#include "net/router.h"
#include "emusyne_build_config.h"
#if EMUSYNE_HAS_CORE(pc)
#include "system/pc/pc_bus.h"
#endif
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#include "xbox_auto_scale.h"
#endif
#ifdef JSM_VULKAN
#include "render/vk_context.h"
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
#include "render/nvxx_renderer_vk.h"
#include "render/nvxx_host_renderer_vk.h"
#endif
#if EMUSYNE_HAS_CORE(xbox360)
#include "render/xenos_host_renderer_vk.h"
#endif
#endif
#include "host_fs_dir.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/enums.h"
#include "helpers/physical_io.h"
#include "helpers/memcard_naming.h"
#include "helpers/work_pool.h"
#include "helpers/host_info.h"
#include "helpers/present/sys_present.h"
#include "helpers/audio_ring.h"
#include "helpers/debug.h"                  // ::dbg, dbg_enable_trace()
#include "helpers/debugger/debugger.h"      // debugger_interface
#include "helpers/debugger/gdbstub.h"
#include "helpers/serialize/serialize.h"
#include "helpers/input_record.h"
#include "el1_host.h"
#include "el1_profile.h"
#include "el1_execution_mode.h"
#include "pc_el1.h"
#if defined(EMUSYNE_HAS_PROCESS_HOST)
#include "pc_process.h"
#endif
#include "dc_el1.h"
#include "x360_el1.h"
#include "helpers/hardware_catalog.h"
#include "helpers/debug.h"
#include <unistd.h>
#include "helpers/jsm_string.h"
#include "chd_loader.h"
#include "xiso_loader.h"
#include "raw_disc_source.h"
#include "chd_source.h"
#if EMUSYNE_HAS_CORE(dreamcast)
#include "system/dreamcast/dc_bus.h"
#include "system/dreamcast/fastmem/dc_fastmem.h"
#endif
// NOTE: deliberately NO per-core headers here. The headless harness builds against the generic
// jsm_system interface only, so it can't be broken by churn in any individual core (e.g. NGP/CPU
// header edits). (The old NGP --disasm bus-peek lived here and coupled us to tlcs900h headers.)

#include <cstdio>
#include <map>
#include <set>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <string>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <chrono>
#include <memory>
#include <array>

namespace headless {

struct input_window {
    u64 start{}, end{}; // inclusive frame range
    std::string button;
    i32 player = 0;
    i32 analog_raw = -1;
};

struct touch_window {
    u64 start{}, end{}; // inclusive frame range
    i32 x{}, y{};
};

struct keyboard_window {
    u64 start{}, end{};
    std::vector<std::string> keys{};
};

struct mouse_window {
    u64 start{}, end{};
    i32 dx{}, dy{};
    u32 buttons{};
    bool absolute{};
    bool absolute_valid{};
    i32 absolute_x{}, absolute_y{};
    bool absolute_down{};
};

struct run_config {
    jsm::systems kind{};
    std::string core_name; // for output naming ("ngp"/"ngpc")
    std::string rom_path;
    std::string bios_dir; // directory holding the BIOS file (may be empty)
    u64 frames = 120;
    u64 interval = 0; // 0 = only the final frame
    std::string out_prefix; // e.g. /tmp/ngp_mygame
    std::string saves_base;
    std::string vmu_seed;
    std::vector<input_window> inputs;
    // Inside EL1, libc's time zone code faults: it reads notifyd's shared page, which the guest cannot map.
    struct rtc_change { u64 frame; i64 epoch, local; };
    std::vector<rtc_change> rtc_schedule;
    std::vector<touch_window> touches;
    std::vector<keyboard_window> keyboard_inputs;
    std::vector<std::pair<std::string, std::string>> attachments;
    std::vector<mouse_window> mouse_inputs;
    std::vector<u64> shots; // exact frames to screenshot (regression "capture points")
    std::vector<std::pair<std::string, i32>> options;
    struct option_change { u64 frame; std::string key; i32 value; };
    std::vector<option_change> option_schedule;
    std::vector<std::pair<std::string, std::string>> machine_values;
    std::vector<std::pair<std::string, std::string>> resource_values;
    struct media_event { u64 frame{}; std::string slot, action, path; };
    std::vector<media_event> media_events;
    size_t media_event_index{};
    machine_construction_request construction_request{};
    bool has_construction_request{};
    std::vector<std::pair<u64, input_record_line>> topology_events;
    std::vector<input_record_header::recorded_device> recorded_devices;
    std::vector<input_record_header::recorded_relationship> recorded_relationships;
    size_t topology_event_index{};
    std::vector<std::string> views; // image-view labels (substring match, or "all") to capture per shot
    struct view_opt_override { std::string view; i32 idx; i32 value; };
    std::vector<view_opt_override> view_opts;
    bool crc = false; // also print a CRC32 of each captured frame's RGBA (frame hash)
    bool debug = false; // mirror the GUI with a debug window open (::dbg.do_debug=1)
    i32 gdb_port = 0;
    bool view_list = false; // just list the core's image views and exit
    bool audio = false;
    u32 audio_channels = 2;
    bool interactive = false;
    bool testbench = false;
    u64 test_cycles = 50'000'000;
    u64 test_warmup_frames = 180;
    std::string io_dir;
    std::string hdd_dir;
    std::string opt_rom;
    std::string share_dir;
    bool no_render = false;
    bool el1 = ::el1::default_resident();
    bool pc_dynamic = false, pc_dynamic_paced = false;
    bool xbox_dynamic = false;
    bool xbox_dynamic_paced = false;
    u32 pc_min_mhz = 0, pc_target_mhz = 0;
    std::string pc_execution;
    std::optional<u32> pc_jit_threshold;
    bool parse_no_render = false;
    bool verify_shot = false;
    u64 bench_from = 0;
    i64 rtc_epoch = -1;
    u32 auto_scale = 0;
    bool gpu_load = false;
    CHD_LOAD_MODE chd_mode = CHD_ASYNC;
    bool session_disk = false;
    // --game-content: the game content library; an Xbox 360's drive gets the disc's title's updates and
    // downloads from it before power-on (game_content.h).
    std::string game_content;
#if DC_LOCKSTEP_DIAG
    bool dc_lockstep_null = false;
    i32 dc_lockstep_reference = 1;
#endif
    bool jit_lockstep = false;
    u64 lockstep_start = 700;
    bool ss_test = false;
    u64 ss_window = 120;
    std::string ss_savefile;
    std::string ss_loadfile;
    std::string record_file;
    std::vector<std::string> xbox_patches; // --xbox-patch: IPS/BPS files to default.xbe
    std::string replay_file;
    bool input_real_time{};
};

// Return the persistent_store a PIO owns (cart flash SRAM or generic NVRAM), or null.
inline persistent_store *pio_store(physical_io_device &pio)
{
    if (pio.kind == HID_CART_PORT) return &pio.cartridge_port.SRAM;
    if (pio.kind == HID_NVRAM) return &pio.nvram.store;
    if (pio.kind == HID_REMOVABLE_STORAGE) return &pio.removable_storage.store;
    return nullptr;
}

// Fallback native framebuffer dimensions if the display reports none.
inline void core_dims(jsm::systems kind, u32 &w, u32 &h)
{
    switch (kind) {
        case jsm::systems::NEOGEO_POCKET:
        case jsm::systems::NEOGEO_POCKET_COLOR: w = 160; h = 152; break;
        default:                                w = 256; h = 256; break;
    }
}

// Real visible output dimensions for the current frame, from the display PIO's pixelometry
// (what jsm_present packs into out_buf). Falls back to core_dims if the core reports nothing.
// Clamped to a sane max so a misbehaving core can't overrun the screenshot buffer.
static constexpr u32 MAX_DIM = 2048; // covers oversampled framebuffers (Genesis 1280, TG16 ~1365, PS1 hires)
inline void present_dims(physical_io_device *disp, jsm::systems kind, u32 &w, u32 &h)
{
    w = h = 0;
    if (disp) {
        // Variable-resolution cores (PS1/Dreamcast) report the live size here; fixed cores leave it 0.
        w = disp->display.cur_output_width;
        h = disp->display.cur_output_height;
        if (!w || !h) {
            auto &p = disp->display.pixelometry; // the core's native (often oversampled) framebuffer
            w = p.cols.visible ? p.cols.visible : p.cols.max_visible;
            h = p.rows.visible ? p.rows.visible : p.rows.max_visible;
        }
    }
    if (!w || !h) core_dims(kind, w, h);
    if (w > MAX_DIM) w = MAX_DIM;
    if (h > MAX_DIM) h = MAX_DIM;
}

inline void gun_idle(JSM_LIGHTGUN &lg)
{
    lg.aim.onscreen = 1;
    lg.aim.x = 320; lg.aim.y = 240;
    lg.aim.trigger = lg.aim.start = lg.aim.b = 0;
    lg.aim.up = lg.aim.down = lg.aim.left = lg.aim.right = 0;
}

extern bool g_shots_through_host;
#if EMUSYNE_HAS_CORE(xbox)
extern const bool g_xbox_scans_every_frame;
#endif
struct shot_png_request {
    char path[512];
    const void *rgba;
    i32 width, height, ok;
};

struct headless_machine_owner {
    std::unique_ptr<machine_instance> cataloged{};

    jsm_system *system() const { return cataloged ? cataloged->system.get() : nullptr; }
};

inline std::vector<physical_io_device *> live_pios(headless_machine_owner &machine) {
    if (!machine.cataloged || !machine.cataloged->devices) return {};
    return machine.cataloged->devices->physical_io_devices();
}

inline physical_io_device *find_live_io(headless_machine_owner &machine, IO_CLASSES kind) {
    for (physical_io_device *pio : live_pios(machine))
        if (pio->kind == kind) return pio;
    return nullptr;
}

struct headless_store_tracker {
    std::vector<persistent_store *> active{};
    std::string rom_stem{};
    bool vmu_seed_used{};
};

inline const core_option_description *run_option_description(
    jsm::systems system, std::string_view id)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(system);
    return mode ? catalog.find_core_option(*mode, {id}) : nullptr;
}

inline JKEYS recorded_key_name_to_jkey(const std::string &name) {
    return jkey_for_hid_key_token(name);
}
extern physical_io_device *g_gun_pio;
u32 crc32_buf(const void *data, size_t len);
void flush_store(persistent_store &ps);
void split_path(const std::string &full, std::string &dir, std::string &name, std::string &stem);
bool press_analog(JSM_CONTROLLER &controller, const std::string &name);
bool gun_pseudo(const std::string &name, JSM_LIGHTGUN &lg);
void apply_inputs(const std::vector<physical_io_device *> &pads, const run_config &cfg, u64 from, u64 frame);
void apply_inputs(const std::vector<physical_io_device *> &pads, const run_config &cfg, u64 frame);
void apply_inputs(physical_io_device *pad, const run_config &cfg, u64 frame);
bool write_png(const char *path, u32 width, u32 height, const void *rgba);
// A still's PNG encoded and written on a writer thread of its own (the pixels copied first): a
// 720p deflate took ~100 ms of the thread that called it, which for the 360 is the host thread
// running its thread 0, so stills every few frames slowed the game being watched. Failures print.
// write_png_later queues it (false: not queued); flush_png_writes waits for every queued one.
bool write_png_later(const char *path, u32 width, u32 height, const void *rgba);
void flush_png_writes();
void frame_mean(jsm_system *sys, const std::vector<physical_io_device *> &disps, const run_config &cfg, u64 frame, void *rgba);
void save_shot(jsm_system *sys, const std::vector<physical_io_device *> &disps, const run_config &cfg,
               u64 frame, void *rgba, u32 &out_w, u32 &out_h);
bool build_rom_mfs(multi_file_set *mfs, const std::string &path, chd_async_owner *owner = nullptr);
bool resolve_headless_construction(run_config &cfg);
const resource_reference_description *launch_resource_for_path(const run_config &cfg, std::string_view path);
const resource_description *launch_resource_description(const run_config &cfg, std::string_view slot_id);
bool attach_headless_resource(machine_instance &machine, const run_config &cfg, std::string_view slot_id,
    const std::string &path, config_apply_phase phase, multi_file_set &backing);
bool bind_headless_resource(machine_instance &machine, const run_config &cfg, std::string_view slot_id,
    const std::string &path, config_apply_phase phase, std::vector<std::unique_ptr<multi_file_set>> &backings,
    chd_async_owner *async_owner = nullptr);
// --attach / REPL attach: a port of the root device ("controller.1") or a path through attached devices
// ("controller.1/slot.1", a controller's expansion slot).
bool set_headless_port_device(emulation_session &devices, device_instance_id root_id, const std::string &port_path,
    const std::string &device_type_id, session_error &error);
void apply_live_rtc_epoch(headless_machine_owner &machine, i64 epoch);
std::string headless_game_stem(const run_config &cfg);
// The 360 game's shader pack folder: XBOX360_SHADER_PACK (0: none), else the GUI's for its disc.
std::string headless_x360_shader_pack(const run_config &cfg);
std::vector<std::pair<std::string, i32>> recording_options(const run_config &cfg);
i32 run_option_value(const run_config &cfg, std::string_view id, i32 fallback);
void reconcile_headless_stores(headless_machine_owner &machine, const run_config &cfg,
    headless_store_tracker &tracker);
headless_machine_owner construct_headless_machine(run_config &cfg);
std::vector<std::string> split_buttons(const std::string &s);
void decode_button_spec(const std::string &spec,
                        std::vector<std::string> &ctrl, std::vector<std::string> &keys,
                        i32 &mdx, i32 &mdy, u32 &mbtn);
void apply_aux_inputs(const std::vector<physical_io_device *> &keyboards,
    const std::vector<physical_io_device *> &mice, const std::vector<physical_io_device *> &touchscreens,
    const run_config &cfg, u64 frame);
std::vector<firmware_file_description> bios_files(const run_config &cfg);
void apply_replay_rtc(jsm_system *sys, const run_config &cfg, u64 frame);

#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
extern std::unique_ptr<NVxx_host_renderer> g_gf3_live_owner;
extern NVxx_host_renderer &g_gf3_live;
#endif

i32 run_game(const run_config &input_config);

i32 run_interactive(const run_config &cfg, machine_instance &machine, jsm_system *sys, emulation_session *devices,
    physical_io_device *pad, const std::vector<physical_io_device *> &disps, audio_output_ring &ring,
    std::vector<u8> &rgba);

#if EMUSYNE_HAS_CORE(pc)
bool pc_dump_state(PC::core &pc, const std::string &dir);
i32 pc_lockstep(const run_config &cfg);
#endif

i32 dc_lockstep(const run_config &cfg);

#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox)
std::string inspect_save(const char *dir, u32 count, long long last);
i32 inspect_vertices(i32 argc, char **argv);
i32 inspect_program(i32 argc, char **argv);
i32 inspect_geometry(i32 argc, char **argv);
i32 inspect_list(i32 argc, char **argv);
i32 inspect_pick(i32 argc, char **argv);
i32 inspect_replay(i32 argc, char **argv);
i32 inspect_replay_many(i32 argc, char **argv);
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
// A Xenos draw dump (XBOX360_DUMP) drawn again: xenos_replay.cpp.
i32 xenos_replay(i32 argc, char **argv);
#endif

void usage(const char *argv0);
std::optional<i32> parse_command_line(i32 argc, char **argv, bool use_el1, run_config &cfg);
} // namespace headless
