#include "../vendor/stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <string>
#include <vector>
#include <sstream>
#include <filesystem>
#include <chrono>
#include <SDL3/SDL.h>

#include "helpers/sys_interface.h"
#include "helpers/machine_instance.h"
#include "helpers/hardware_catalog.h"
#include "helpers/buf.h"
#include "helpers/user.h"
#include "helpers/physical_io.h"
#include "helpers/present/sys_present.h"
#include "helpers/audio_ring.h"
#include "helpers/debugger/debugger.h"
#include "helpers/enums.h"
#include "helpers/scheduler.h"
#include "system/dreamcast/dc_bus.h"
#include "helpers/memcard_naming.h"
#include "helpers/input_record.h"
#include "render/dc_host_renderer_vk.h"
#include "el1_host.h"
#include "dc_el1.h"
#include "chd_loader.h"
#include "chd_source.h"
#include "helpers/test_env.h"

namespace headless {
u32 crc32_buf(const void *data, size_t len);
}

namespace {

struct input_window { u64 start{}, end{}; std::string button; i32 analog_raw = -1; };

void print_usage()
{
    printf("usage: emusyne-headless dreamcast.retail <disc.gdi|.cue|.cdi|.chd> --hw-render|--hw-every [--bios dir] [--frames N]\n"
           "    [--interval N] [--shot F]... [--out prefix] [--crc] [--press btn:start:end]... [--replay f.einp] [--rtc epoch]\n"
           "    [--chd-mode ram|disc|async|stream] [--option key=value] [--saves dir] [--clock pct] [--bench-from F] [--vk-validation]\n");
}

static const core_option_description *dreamcast_option(std::string_view id)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(jsm::systems::DREAMCAST);
    return mode ? catalog.find_core_option(*mode, {id}) : nullptr;
}

static i32 dreamcast_option_value(
    const std::vector<std::pair<std::string, i32>> &options, std::string_view id)
{
    i32 value = 0;
    if (const core_option_description *option = dreamcast_option(id)) value = static_cast<i32>(option->default_integer);
    for (const auto &entry : options)
        if (entry.first == id) value = entry.second;
    return value;
}

bool ends_with_ci(const std::string &text, const char *suffix) {
    size_t suffix_len = strlen(suffix);
    if (text.size() < suffix_len) return false;
    for (size_t i = 0; i < suffix_len; i++)
        if (tolower(static_cast<u8>(text[text.size() - suffix_len + i])) != tolower(static_cast<u8>(suffix[i]))) return false;
    return true;
}

// .gdi playlist: "trackno startlba type sectorsize filename offset" per line.
void mfs_add_gdi(multi_file_set *mfs, const std::string &path) {
    namespace fs = std::filesystem;
    fs::path file_path = path;
    std::string dir = file_path.parent_path().string();
    if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(file_path.filename().string().c_str(), dir.c_str());
    if (mfs->files.empty() || mfs->files[0].buf.size == 0) return;
    const char *cursor = static_cast<const char *>(mfs->files[0].buf.ptr), *end = cursor + mfs->files[0].buf.size;
    char line[512];
    auto next = [&]() -> bool {
        if (cursor >= end) return false;
        while (cursor < end && (*cursor == '\n' || *cursor == '\r')) cursor++;
        if (cursor >= end) return false;
        size_t length = 0;
        while (cursor < end && *cursor != '\n' && *cursor != '\r') {
            if (length + 1 < sizeof line) line[length++] = *cursor;
            cursor++;
        }
        line[length] = 0;
        return true;
    };
    while (next()) {
        if (!line[0]) continue;
        char file_name[256] = {0};
        i32 track, track_type, sector_size;
        u32 discarded;
        if (sscanf(line, "%d %u %d %d %255s %u", &track, &discarded, &track_type, &sector_size, file_name, &discarded) == 6) mfs->add(file_name, dir.c_str());
    }
}

// .cue sheet: every track file it names via FILE "..." lines.
void mfs_add_cue(multi_file_set *mfs, const std::string &path) {
    namespace fs = std::filesystem;
    fs::path file_path = path;
    std::string dir = file_path.parent_path().string();
    if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(file_path.filename().string().c_str(), dir.c_str());
    if (mfs->files.empty() || mfs->files[0].buf.size == 0) return;
    const char *cursor = static_cast<const char *>(mfs->files[0].buf.ptr), *end = cursor + mfs->files[0].buf.size;
    char line[512];
    auto next = [&]() -> bool {
        if (cursor >= end) return false;
        while (cursor < end && (*cursor == '\n' || *cursor == '\r')) cursor++;
        if (cursor >= end) return false;
        while (cursor < end && (*cursor == ' ' || *cursor == '\t')) cursor++;
        size_t length = 0;
        while (cursor < end && *cursor != '\n' && *cursor != '\r') {
            if (length + 1 < sizeof line) line[length++] = *cursor;
            cursor++;
        }
        line[length] = 0;
        return true;
    };
    while (next()) {
        if (!line[0]) continue;
        if (!strncmp(line, "FILE", 4)) {
            char file_name[256] = {0};
            if (sscanf(line, R"(FILE "%255[^"]")", file_name) == 1) mfs->add(file_name, dir.c_str());
        }
    }
}

physical_io_device *find_io(emulation_session &session, IO_CLASSES kind) {
    std::vector<physical_io_device *> devices = session.physical_io_devices(kind);
    return devices.empty() ? nullptr : devices.front();
}

persistent_store *pio_store(physical_io_device &pio) {
    if (pio.kind == HID_CART_PORT) return &pio.cartridge_port.SRAM;
    if (pio.kind == HID_NVRAM) return &pio.nvram.store;
    if (pio.kind == HID_REMOVABLE_STORAGE) return &pio.removable_storage.store;
    return nullptr;
}

void ready_store(persistent_store &store, const std::string &path) {
    if (!store.requested_size || store.ready_to_use) return;
    store.data = malloc(store.requested_size);
    if (FILE *file = fopen(path.c_str(), "rb")) {
        [[maybe_unused]] size_t bytes_read = fread(store.data, 1, store.requested_size, file);
        fclose(file);
    } else {
        memset(store.data, store.fill_value, store.requested_size);
        if (store.init_data && store.init_data_size)
            memcpy(store.data, store.init_data, store.init_data_size < store.requested_size ? store.init_data_size : store.requested_size);
    }
    store.actual_size = store.requested_size;
    store.ready_to_use = true;
    snprintf(store.filename, sizeof(store.filename), "%s", path.c_str());
}

void present_dims(physical_io_device *disp, u32 &w, u32 &h) {
    w = h = 0;
    if (disp) {
        w = disp->display.cur_output_width;
        h = disp->display.cur_output_height;
        if (!w || !h) {
            auto &geometry = disp->display.pixelometry;
            w = geometry.cols.visible ? geometry.cols.visible : geometry.cols.max_visible;
            h = geometry.rows.visible ? geometry.rows.visible : geometry.rows.max_visible;
        }
    }
    if (!w || !h) {
        w = 640;
        h = 480;
    }
    if (w > 640) w = 640;
    if (h > 480) h = 480;
}

void apply_inputs(physical_io_device *pad, const std::vector<input_window> &windows, u64 frame) {
    if (!pad) return;
    for (auto &button : pad->controller.digital_buttons) {
        button.physical_state = 0;
        button.virtual_state = 0;
        button.resolve_input();
    }
    for (auto &axis : pad->controller.analog_axes) {
        axis.physical_value = axis.neutral;
        axis.virtual_active = 0;
        axis.resolve_input();
    }
    for (auto &win : windows) {
        if (frame < win.start || frame > win.end) continue;
        if (win.analog_raw >= 0) {
            for (auto &axis : pad->controller.analog_axes)
                if (win.button == axis.name) {
                    axis.virtual_value = static_cast<u16>(win.analog_raw);
                    axis.virtual_active = 1;
                    axis.resolve_input();
                    break;
                }
            continue;
        }
        for (auto &button : pad->controller.digital_buttons)
            if (win.button == button.name) {
                button.virtual_state = 1;
                button.resolve_input();
                break;
            }
    }
}

} // namespace

i32 dc_gpu_main(i32 argc, char **argv, bool el1) {
    setvbuf(stdout, nullptr, _IONBF, 0);

    std::string rom, bios = std::string(get_user_dir()) + "/Documents/emu/bios/dreamcast", outp = "/tmp/dcgpu";
    std::string saves_base;
    u64 frames = 200;
    u64 interval = 0;
    bool crc = false;
    u64 gpu_bench_from = 0;
    bool benchmark = false, vk_validation = false;
    f64 clock_pct = 100;
    std::vector<u64> shots;
    std::vector<input_window> inputs;
    std::vector<std::pair<std::string, i32>> options;
    bool hw_every = false;
    std::string replay_file;
    i64 rtc_epoch = -1;
    std::vector<std::pair<u64, i64>> rtc_sched;
    for (i32 i = 1; i < argc; i++) {
        std::string arg = argv[i];
        auto next = [&](const char *flag) {
            if (i + 1 >= argc) {
                printf("missing value for %s\n", flag);
                exit(1);
            }
            return std::string(argv[++i]);
        };
        if (arg == "--bios") bios = next("--bios");
        else if (arg == "--bench-from") {
            gpu_bench_from = strtoull(next("--bench-from").c_str(), nullptr, 10);
            benchmark = true;
        } else if (arg == "--vk-validation") vk_validation = true;
        else if (arg == "--frames") frames = strtoull(next("--frames").c_str(), nullptr, 10);
        else if (arg == "--out") outp = next("--out");
        else if (arg == "--shot") shots.push_back(strtoull(next("--shot").c_str(), nullptr, 10));
        else if (arg == "--interval") interval = strtoull(next("--interval").c_str(), nullptr, 10);
        else if (arg == "--crc") crc = true;
        else if (arg == "--press") {
            std::string spec = next("--press");
            size_t first_colon = spec.find(':'), second_colon = spec.find(':', first_colon + 1);
            if (first_colon != std::string::npos && second_colon != std::string::npos) {
                input_window window;
                window.button = spec.substr(0, first_colon);
                window.start = strtoull(spec.substr(first_colon + 1, second_colon - first_colon - 1).c_str(), nullptr, 10);
                window.end = strtoull(spec.substr(second_colon + 1).c_str(), nullptr, 10);
                inputs.push_back(window);
            }
        }
        else if (arg == "--clock") clock_pct = atof(next("--clock").c_str());
        else if (arg == "--saves") saves_base = next("--saves");
        else if (arg == "--option") {
            std::string key_value = next("--option");
            size_t equals_at = key_value.find('=');
            if (equals_at != std::string::npos) options.emplace_back(key_value.substr(0, equals_at), atoi(key_value.substr(equals_at + 1).c_str()));
            else printf("bad --option (want key=value)\n");
        }
        else if (arg == "--hw-every" || arg == "--hw-render") hw_every = true;
        else if (arg == "--chd-mode") {
            std::string mode_name = next("--chd-mode");
            const i32 mode = mode_name == "ram" ? CHD_TO_RAM : mode_name == "disc" ? CHD_TO_DISC : mode_name == "async"                                             ? CHD_ASYNC
                           : mode_name == "stream"                                            ? CHD_STREAM : -1;
            if (mode < 0) {
                printf("--chd-mode expects ram|disc|async|stream\n");
                return 1;
            }
            options.emplace_back("chd_mode", mode);
        }
        else if (arg == "--replay") replay_file = next("--replay");
        else if (arg == "--rtc") rtc_epoch = strtoll(next("--rtc").c_str(), nullptr, 10);
        else if (arg == "--legacy" || arg == "--el1") continue;
        else if (arg == "dreamcast.retail" || arg == "auto") continue;
        else if (arg.rfind("--", 0) == 0) {
            printf("unknown option '%s'\n", arg.c_str());
            print_usage();
            return 1;
        }
        else if (!rom.empty()) {
            printf("unexpected argument %s (disc is %s)\n", arg.c_str(), rom.c_str());
            return 1;
        }
        else rom = arg;
    }

    input_record_header replay_header;
    machine_construction_request construction_request;
    configuration_error construction_error;
    bool has_replay = false;
    std::vector<std::pair<u64, input_record_line>> topology_events;
    if (!replay_file.empty()) {
        std::vector<input_record_line> body;
        if (!read_input_record(replay_file, replay_header, body)) {
            printf("--replay: cannot read EINP2 %s\n", replay_file.c_str());
            return 1;
        }
        if (!input_record_machine_construction_request(
                    replay_header, construction_request, construction_error)
            || !construction_request.mode
            || construction_request.mode->id != catalog_id{"dreamcast.retail"}) {
            printf("--replay: invalid Dreamcast construction: %s\n", construction_error.message.c_str());
            return 1;
        }
        has_replay = true;
        for (auto &replay_option : replay_header.options) {
            bool have = false;
            for (auto &entry : options) if (entry.first == replay_option.first) have = true;
            if (!have) options.emplace_back(replay_option.first, replay_option.second);
        }
        if (rtc_epoch < 0 && replay_header.rtc_epoch >= 0) rtc_epoch = replay_header.rtc_epoch;
        u64 next_frame = 0;
        i64 last_rtc = -2;
        for (auto &record_line : body) {
            if (record_line.kind != IRLK_input) {
                topology_events.emplace_back(next_frame, record_line);
                continue;
            }
            u64 first_frame = next_frame, last_frame = next_frame + (record_line.nframes ? record_line.nframes : 1) - 1;
            next_frame = last_frame + 1;
            if (record_line.rtc_epoch >= 0 && record_line.rtc_epoch != last_rtc) {
                rtc_sched.emplace_back(first_frame, record_line.rtc_epoch);
                last_rtc = record_line.rtc_epoch;
            }
            if (record_line.spec == "-" || record_line.spec.empty()) continue;
            if (record_line.spec.find('|') != std::string::npos || record_line.spec.rfind("touch", 0) == 0) continue;
            std::string token;
            std::stringstream stream(record_line.spec);
            while (std::getline(stream, token, ',')) {
                input_window window;
                window.start = first_frame;
                window.end = last_frame;
                size_t equals_at = token.find('=');
                if (equals_at != std::string::npos) {
                    window.button = token.substr(0, equals_at);
                    window.analog_raw = static_cast<i32>(strtol(token.c_str() + equals_at + 1, nullptr, 0));
                } else window.button = token;
                inputs.push_back(window);
            }
        }
        if (frames == 200) frames = next_frame;
        printf("--replay: %s -> %zu windows, %llu frames, rtc %lld\n", replay_file.c_str(), inputs.size(), static_cast<unsigned long long>(next_frame), static_cast<long long>(rtc_epoch));
    }
    if (rom.empty()) {
        print_usage();
        return 1;
    }
    if (interval)
        for (u64 frame = 0; frame < frames; frame += interval) shots.push_back(frame);
    if (shots.empty() || interval) shots.push_back(frames - 1);

    if (!has_replay) {
        if (!make_machine_construction_request(
                    get_hardware_catalog(), {"dreamcast"}, {"dreamcast.retail"},
                    {}, construction_request, construction_error)) {
            printf("cannot resolve Dreamcast construction: %s\n", construction_error.message.c_str());
            return 1;
        }
    }
#ifdef __APPLE__
    if (el1) setenv("EL1_STAGE1_VA_BITS", "48", 0);
#endif
    if (el1 && !el1::prepare_dc_memory()) {
        printf("[el1] cannot prepare the Dreamcast address layout\n");
        return 1;
    }
    std::unique_ptr<machine_instance> machine = construct_machine(construction_request, construction_error);
    if (!machine) {
        printf("new_system failed: %s\n", construction_error.message.c_str());
        return 1;
    }
    jsm_system *sys = machine->system.get();
    if (has_replay) {
        session_error topology_error;
        if (!input_record_apply_hardware_topology(*machine->devices, replay_header, topology_error)) {
            printf("cannot apply Dreamcast device tree: %s\n", topology_error.message.c_str());
            return 1;
        }
    }

    audio_output_ring ring;
    ring.init(1 << 15);
    if (physical_io_device *audio_device = find_io(*machine->devices, HID_AUDIO_CHANNEL)) audio_device->audio_channel.ring = &ring;
    if (sys->has.set_audio_ring) sys->set_audio_ring(&ring);
    sys->audio_rings_ready();
    debugger_interface dbgr;
    sys->setup_debugger_interface(dbgr);

    {
        multi_file_set bios_files;
        bios_files.add("dc_boot.bin", bios.c_str());
        bios_files.add("dc_flash.bin", bios.c_str());
        sys->load_BIOS(bios_files);
    }

    multi_file_set mfs;
    mfs.chd_mode = static_cast<CHD_LOAD_MODE>(dreamcast_option_value(options, "chd_mode"));
    mfs.prefer_mmap = mfs.chd_mode != CHD_TO_RAM;
    chd_async_owner disc_async;
    bool chd_loaded = false;
    if (ends_with_ci(rom, ".gdi")) mfs_add_gdi(&mfs, rom);
    else if (ends_with_ci(rom, ".cue")) mfs_add_cue(&mfs, rom);
    else if (ends_with_ci(rom, ".chd"))
        chd_loaded = mfs_add_chd_path(&mfs, rom.c_str(), mfs.chd_mode == CHD_ASYNC ? &disc_async : nullptr);
    else {
        std::filesystem::path file_path = rom;
        std::error_code status_error;
        if (!std::filesystem::is_regular_file(file_path, status_error)) {
            printf("failed to load disc %s: no such file\n", rom.c_str());
            return 1;
        }
        std::string dir = file_path.parent_path().string();
        if (dir.empty()) dir = ".";
        mfs.clear();
        mfs.add(file_path.filename().string().c_str(), dir.c_str());
    }
    if (!chd_loaded && mfs.files.empty() && !mfs.has_disc_image) {
        printf("failed to load disc %s\n", rom.c_str());
        return 1;
    }

    if (physical_io_device *disc = find_io(*machine->devices, HID_DISC_DRIVE)) {
        if (disc->disc_drive.open_drive) disc->disc_drive.open_drive(sys);
        if (disc->disc_drive.insert_disc) disc->disc_drive.insert_disc(sys, *disc, mfs);
        if (disc->disc_drive.close_drive) disc->disc_drive.close_drive(sys);
    }
    mfs.files.clear();
    for (physical_io_device *pio : machine->devices->physical_io_devices()) {
        persistent_store *store = pio_store(*pio);
        if (!store || !store->requested_size || store->ready_to_use) continue;

        if (pio->kind == HID_REMOVABLE_STORAGE) {
            const char *slot = pio->removable_storage.slot_id[0] ? pio->removable_storage.slot_id : "A1";
            std::string path;
            if (!saves_base.empty() && jsm_memcard::core_dir(sys->kind)) {
                std::string dir = saves_base + "/" + jsm_memcard::core_dir(sys->kind);
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                bool per_game = pio->removable_storage.per_game_capable
                    && dreamcast_option_value(options, "vmu_a1_per_game") != 0;
                std::string game = std::filesystem::path(rom).stem().string();
                path = dir + "/" + jsm_memcard::basename(sys->kind, slot, per_game ? game.c_str() : "System");
            } else {
                path = outp + " - " + slot + ".vmu";
            }
            ready_store(*store, path);
            continue;
        }

        const char *ext = store->ext[0] ? store->ext : "store";
        ready_store(*store, outp + "." + ext);
    }

    auto *dc = static_cast<DREAMCAST::core *>(sys);
    if (rtc_epoch >= 0) dc->set_current_rtc_epoch(rtc_epoch);
    for (jsm_core_option &option : dc->options) {
        option.value = dreamcast_option_value(options, option.key);
        if (option.consumer == COC_core && option.kind != jsm_core_option::OPTION_BUTTON)
            dc->option_changed(option.key, option.value);
    }
    for (auto &entry : options) {
        if (!dreamcast_option(entry.first)) dc->option_changed(entry.first.c_str(), entry.second);
        printf("option %s = %d\n", entry.first.c_str(), entry.second);
    }
    dc->option_changed("sh4_clock_pct", static_cast<i32>(clock_pct));
    session_error power_error;
    if (!machine->devices->power_on(power_error)) {
        printf("cannot power on Dreamcast: %s\n", power_error.message.c_str());
        return 1;
    }

    if (el1 && !el1::install_dc_memory(*dc)) {
        printf("[el1] could not install the Dreamcast resident backend\n");
        return 1;
    }
    printf("execution: %s\n", el1 ? "EL1" : "process (--legacy)");

    size_t topology_event_index = 0;
    dc_host_renderer host;
    const bool hw_render = dreamcast_option_value(options, "sw_renderer") == 0;
    dc->holly.capture_hw_snap = true;
    if (hw_render) {
        dc_host_renderer::settings config;
        config.force_32bit = dreamcast_option_value(options, "force_32bit") != 0;
        config.ssaa = static_cast<u32>(dreamcast_option_value(options, "ssaa"));
        config.oit = dreamcast_option_value(options, "oit_peel") != 0;
        config.full_fb = dreamcast_option_value(options, "full_fb") != 0;
        if (const char *size = test_env("DC_RENDER_SIZE")) {
            u32 w = 0, h = 0;
            if (sscanf(size, "%ux%u", &w, &h) == 2 && w && h) {
                config.width = w;
                config.height = h;
            }
        }
        host.configure(config);
        host.vk_validation = vk_validation;
        if (!host.attach(dc->holly)) {
            printf("no host renderer\n");
            return 1;
        }
    }

    physical_io_device *pad = find_io(*machine->devices, HID_CONTROLLER);
    physical_io_device *disp = find_io(*machine->devices, HID_DISPLAY);
    if (!disp) {
        printf("no display device\n");
        return 1;
    }

    std::vector<u8> sw_pixels(static_cast<size_t>(640) * 480 * 4);
    std::vector<u32> hw_pixels(static_cast<size_t>(640) * 480);

    auto want_shot = [&](u64 frame) {
        for (u64 shot : shots) if (shot == frame) return true;
        return false;
    };

    i64 rtc_asserted = -2;
    std::chrono::steady_clock::time_point bench_start;
    u64 bench_start_cycles = 0;
    bool bench_started = false;
    dc_host_renderer::totals bench_counts{};
    u64 bench_busy_start = 0;

    bool failed = false;
    for (u64 f = 0; f < frames; f++) {
        while (topology_event_index < topology_events.size() && topology_events[topology_event_index].first == f) {
            session_error topology_error;
            if (!machine->devices ||
                !input_record_apply_hardware_event(*machine->devices, topology_events[topology_event_index].second,
                    topology_error)) {
                printf("--replay: invalid topology event at frame %llu: %s\n", static_cast<unsigned long long>(f),
                    topology_error.message.c_str());
                return 1;
            }
            topology_event_index++;
        }
        apply_inputs(pad, inputs, f);
        if (!rtc_sched.empty()) {
            i64 epoch = -1;
            for (auto &scheduled : rtc_sched) {
                if (scheduled.first <= f) epoch = scheduled.second;
                else break;
            }
            if (epoch >= 0) {
                dc->set_current_rtc_epoch(epoch);
                rtc_asserted = epoch;
            }
        }
        if (benchmark && f == gpu_bench_from) {
            bench_start = std::chrono::steady_clock::now();
            bench_start_cycles = dc->master_cycles;
            bench_started = true;
            if (hw_render) {
                bench_counts = host.counts();
                bench_busy_start = host.render_busy_ns();
            }
        }
        const bool shot = want_shot(f);
        if (hw_render) host.want_scanout.store(shot, std::memory_order_relaxed);
        if (!el1) sys->finish_frame();
        else if (el1::enter([](void *core) -> i32 {
                     static_cast<DREAMCAST::core *>(core)->finish_frame();
                     return 0;
                 }, dc) != 0) {
            printf("[el1] frame %llu did not run in the VM\n", static_cast<unsigned long long>(f));
            failed = true;
            break;
        }
        if (!shot) continue;

        char path[600];
        if (hw_render) {
            u64 shown = 0;
            if (!host.take_display(hw_pixels.data(), &shown)) std::fill(hw_pixels.begin(), hw_pixels.end(), 0xff000000u);
            snprintf(path, sizeof(path), "%s_hw_f%05llu.png", outp.c_str(), static_cast<unsigned long long>(f));
            stbi_write_png(path, 640, 480, 4, hw_pixels.data(), 640 * 4);
            if (crc)
                printf("CRC-HW f%05llu %08X 640x480\n", static_cast<unsigned long long>(f),
                       headless::crc32_buf(hw_pixels.data(), hw_pixels.size() * sizeof(u32)));
            const auto counts = host.counts();
            printf("[shot f%llu] frame %llu  renders=%llu rtt=%llu blits=%llu presents=%llu holds=%llu stores=%llu "
                   "touches=%llu dropped=%llu views=%llu pages=%llu\n",
                   static_cast<unsigned long long>(f), static_cast<unsigned long long>(shown), static_cast<unsigned long long>(counts.renders),
                   static_cast<unsigned long long>(counts.rtt_renders), static_cast<unsigned long long>(counts.blits), static_cast<unsigned long long>(counts.presents),
                   static_cast<unsigned long long>(counts.holds), static_cast<unsigned long long>(counts.stores), static_cast<unsigned long long>(counts.touches),
                   static_cast<unsigned long long>(counts.dropped), static_cast<unsigned long long>(counts.views), static_cast<unsigned long long>(counts.pages));
        }

        u32 w = 0, h = 0;
        present_dims(disp, w, h);
        u32 out_cols = 0, out_rows = 0;
        bool updated_uv = false;
        jsm_present(sys, jsm::systems::DREAMCAST, *disp, sw_pixels.data(), 0, 0, w, h, nullptr, out_cols, out_rows, updated_uv);
        snprintf(path, sizeof(path), "%s_sw_f%05llu.png", outp.c_str(), static_cast<unsigned long long>(f));
        stbi_write_png(path, static_cast<i32>(w), static_cast<i32>(h), 4, sw_pixels.data(), static_cast<i32>(w * 4));
        if (crc)
            printf("CRC f%05llu %08X %ux%u\n", static_cast<unsigned long long>(f),
                   headless::crc32_buf(sw_pixels.data(), static_cast<size_t>(w) * h * 4), w, h);
        printf("  wrote %s_{sw,hw}_f%05llu.png  (sw %ux%u)\n", outp.c_str(), static_cast<unsigned long long>(f), w, h);
    }

    if (hw_render) host.settle();
    if (bench_started) {
        f64 elapsed_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - bench_start).count();
        f64 effective_mhz = elapsed_ms > 0 ? static_cast<f64>(dc->master_cycles - bench_start_cycles) / (elapsed_ms / 1000.0) / 1e6 : 0.0;
        printf("[gpu-bench] frames %llu..%llu  eq %.1f MHz  (wall %.1f ms, %llu cyc)\n",
               static_cast<unsigned long long>(gpu_bench_from), static_cast<unsigned long long>(frames), effective_mhz, elapsed_ms, static_cast<unsigned long long>(dc->master_cycles - bench_start_cycles));
        if (hw_render) {
            const auto counts = host.counts();
            printf("[gpu-bench] emu thread: hand-over %.1f ms, waiting %.1f ms; render thread busy %.1f ms; "
                   "renders %llu rtt %llu blits %llu presents %llu stores %llu touches %llu dropped %llu views %llu pages %llu\n",
                   (counts.hand_over_ns - bench_counts.hand_over_ns) / 1e6, (counts.wait_ns - bench_counts.wait_ns) / 1e6,
                   (host.render_busy_ns() - bench_busy_start) / 1e6,
                   static_cast<unsigned long long>(counts.renders - bench_counts.renders), static_cast<unsigned long long>(counts.rtt_renders - bench_counts.rtt_renders),
                   static_cast<unsigned long long>(counts.blits - bench_counts.blits), static_cast<unsigned long long>(counts.presents - bench_counts.presents),
                   static_cast<unsigned long long>(counts.stores - bench_counts.stores), static_cast<unsigned long long>(counts.touches - bench_counts.touches),
                   static_cast<unsigned long long>(counts.dropped - bench_counts.dropped), static_cast<unsigned long long>(counts.views - bench_counts.views),
                   static_cast<unsigned long long>(counts.pages - bench_counts.pages));
        }
    }
    if (hw_render) host.detach();
    if (el1) {
        if (!el1::shutdown()) failed = true;
        el1::remove_dc_memory();
    }
    return failed ? 1 : 0;
}
