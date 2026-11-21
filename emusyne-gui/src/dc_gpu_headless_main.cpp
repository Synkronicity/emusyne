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

namespace {

struct input_window { u64 start{}, end{}; std::string button; i32 analog_raw = -1; };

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
    if (const core_option_description *option = dreamcast_option(id))
        value = static_cast<i32>(option->default_integer);
    for (const auto &entry : options)
        if (entry.first == id) value = entry.second;
    return value;
}

bool ends_with_ci(const std::string &s, const char *suf) {
    size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower(static_cast<u8>(s[s.size() - n + i])) != tolower(static_cast<u8>(suf[i]))) return false;
    return true;
}

// .gdi playlist: "trackno startlba type sectorsize filename offset" per line.
void mfs_add_gdi(multi_file_set *mfs, const std::string &path) {
    namespace fs = std::filesystem;
    fs::path fp = path;
    std::string dir = fp.parent_path().string();
    if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(fp.filename().string().c_str(), dir.c_str());
    if (mfs->files.empty() || mfs->files[0].buf.size == 0) return;
    const char *p = static_cast<const char *>(mfs->files[0].buf.ptr), *end = p + mfs->files[0].buf.size;
    char line[512];
    auto next = [&]() -> bool {
        if (p >= end) return false;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) return false;
        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < sizeof line) line[i++] = *p;
            p++;
        }
        line[i] = 0;
        return true;
    };
    while (next()) {
        if (!line[0]) continue;
        char fn[256] = {0};
        i32 a, b, c;
        u32 u;
        if (sscanf(line, "%d %u %d %d %255s %u", &a, &u, &b, &c, fn, &u) == 6) mfs->add(fn, dir.c_str());
    }
}

// .cue sheet: every track file it names via FILE "..." lines.
void mfs_add_cue(multi_file_set *mfs, const std::string &path) {
    namespace fs = std::filesystem;
    fs::path fp = path;
    std::string dir = fp.parent_path().string();
    if (dir.empty()) dir = ".";
    mfs->clear();
    mfs->add(fp.filename().string().c_str(), dir.c_str());
    if (mfs->files.empty() || mfs->files[0].buf.size == 0) return;
    const char *p = static_cast<const char *>(mfs->files[0].buf.ptr), *end = p + mfs->files[0].buf.size;
    char line[512];
    auto next = [&]() -> bool {
        if (p >= end) return false;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) return false;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < sizeof line) line[i++] = *p;
            p++;
        }
        line[i] = 0;
        return true;
    };
    while (next()) {
        if (!line[0]) continue;
        if (!strncmp(line, "FILE", 4)) {
            char fn[256] = {0};
            if (sscanf(line, R"(FILE "%255[^"]")", fn) == 1) mfs->add(fn, dir.c_str());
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

void ready_store(persistent_store &ps, const std::string &path) {
    if (!ps.requested_size || ps.ready_to_use) return;
    ps.data = malloc(ps.requested_size);
    if (FILE *f = fopen(path.c_str(), "rb")) {
        [[maybe_unused]] size_t n = fread(ps.data, 1, ps.requested_size, f);
        fclose(f);
    } else {
        memset(ps.data, ps.fill_value, ps.requested_size);
        if (ps.init_data && ps.init_data_size)
            memcpy(ps.data, ps.init_data, ps.init_data_size < ps.requested_size ? ps.init_data_size : ps.requested_size);
    }
    ps.actual_size = ps.requested_size;
    ps.ready_to_use = true;
    snprintf(ps.filename, sizeof(ps.filename), "%s", path.c_str());
}

void present_dims(physical_io_device *disp, u32 &w, u32 &h) {
    w = h = 0;
    if (disp) {
        w = disp->display.cur_output_width;
        h = disp->display.cur_output_height;
        if (!w || !h) {
            auto &p = disp->display.pixelometry;
            w = p.cols.visible ? p.cols.visible : p.cols.max_visible;
            h = p.rows.visible ? p.rows.visible : p.rows.max_visible;
        }
    }
    if (!w || !h) {
        w = 640;
        h = 480;
    }
    if (w > 640) w = 640;
    if (h > 480) h = 480;
}

void apply_inputs(physical_io_device *pad, const std::vector<input_window> &ins, u64 frame) {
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
    for (auto &win : ins) {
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
        for (auto &b : pad->controller.digital_buttons)
            if (win.button == b.name) {
                b.virtual_state = 1;
                b.resolve_input();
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
        std::string a = argv[i];
        auto next = [&](const char *w) {
            if (i + 1 >= argc) {
                printf("missing value for %s\n", w);
                exit(1);
            }
            return std::string(argv[++i]);
        };
        if (a == "--bios") bios = next("--bios");
        else if (a == "--bench-from") {
            gpu_bench_from = strtoull(next("--bench-from").c_str(), nullptr, 10);
            benchmark = true;
        } else if (a == "--vk-validation") vk_validation = true;
        else if (a == "--frames") frames = strtoull(next("--frames").c_str(), nullptr, 10);
        else if (a == "--out") outp = next("--out");
        else if (a == "--shot") shots.push_back(strtoull(next("--shot").c_str(), nullptr, 10));
        else if (a == "--press") {
            std::string s = next("--press");
            size_t c1 = s.find(':'), c2 = s.find(':', c1 + 1);
            if (c1 != std::string::npos && c2 != std::string::npos) {
                input_window w;
                w.button = s.substr(0, c1);
                w.start = strtoull(s.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 10);
                w.end = strtoull(s.substr(c2 + 1).c_str(), nullptr, 10);
                inputs.push_back(w);
            }
        }
        else if (a == "--clock") clock_pct = atof(next("--clock").c_str());
        else if (a == "--saves") saves_base = next("--saves");
        else if (a == "--option") {
            std::string kv = next("--option");
            size_t eq = kv.find('=');
            if (eq != std::string::npos) options.emplace_back(kv.substr(0, eq), atoi(kv.substr(eq + 1).c_str()));
            else printf("bad --option (want key=value)\n");
        }
        else if (a == "--hw-every" || a == "--hw-render") hw_every = true;
        else if (a == "--chd-mode") {
            std::string m = next("--chd-mode");
            const i32 mode = m == "ram" ? CHD_TO_RAM : m == "disc" ? CHD_TO_DISC : m == "async"                                     ? CHD_ASYNC
                           : m == "stream"                                    ? CHD_STREAM : -1;
            if (mode < 0) {
                printf("--chd-mode expects ram|disc|async|stream\n");
                return 1;
            }
            options.emplace_back("chd_mode", mode);
        }
        else if (a == "--replay") replay_file = next("--replay");
        else if (a == "--rtc") rtc_epoch = strtoll(next("--rtc").c_str(), nullptr, 10);
        else if (a == "dreamcast.retail")
            continue;
        else if (a[0] != '-') rom = a;
        else continue;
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
            printf("--replay: invalid Dreamcast construction: %s\n",
                   construction_error.message.c_str());
            return 1;
        }
        has_replay = true;
        for (auto &o : replay_header.options) {
            bool have = false;
            for (auto &c : options) if (c.first == o.first) have = true;
            if (!have) options.emplace_back(o.first, o.second);
        }
        if (rtc_epoch < 0 && replay_header.rtc_epoch >= 0)
            rtc_epoch = replay_header.rtc_epoch;
        u64 fr = 0;
        i64 last_rtc = -2;
        for (auto &ln : body) {
            if (ln.kind != IRLK_input) {
                topology_events.emplace_back(fr, ln);
                continue;
            }
            u64 a0 = fr, b0 = fr + (ln.nframes ? ln.nframes : 1) - 1;
            fr = b0 + 1;
            if (ln.rtc_epoch >= 0 && ln.rtc_epoch != last_rtc) {
                rtc_sched.emplace_back(a0, ln.rtc_epoch);
                last_rtc = ln.rtc_epoch;
            }
            if (ln.spec == "-" || ln.spec.empty()) continue;
            if (ln.spec.find('|') != std::string::npos || ln.spec.rfind("touch", 0) == 0) continue;
            std::string tok;
            std::stringstream ss(ln.spec);
            while (std::getline(ss, tok, ',')) {
                input_window w;
                w.start = a0;
                w.end = b0;
                size_t eq = tok.find('=');
                if (eq != std::string::npos) {
                    w.button = tok.substr(0, eq);
                    w.analog_raw = static_cast<i32>(strtol(tok.c_str() + eq + 1, nullptr, 0));
                } else w.button = tok;
                inputs.push_back(w);
            }
        }
        if (frames == 200) frames = fr;
        printf("--replay: %s -> %zu windows, %llu frames, rtc %lld\n", replay_file.c_str(), inputs.size(), static_cast<unsigned long long>(fr), static_cast<long long>(rtc_epoch));
    }
    if (rom.empty()) {
        printf("usage: emusyne-gpu-headless <disc.gdi|.chd> [--bios dir] [--frames N] [--shot F]... [--replay f.einp] [--rtc epoch] [--hw-every] [--bench-from F] [--vk-validation] [--option key=value]\n");
        return 1;
    }
    if (shots.empty()) shots.push_back(frames - 1);

    if (!has_replay) {
        if (!make_machine_construction_request(
                    get_hardware_catalog(), {"dreamcast"}, {"dreamcast.retail"},
                    {}, construction_request, construction_error)) {
            printf("cannot resolve Dreamcast construction: %s\n",
                   construction_error.message.c_str());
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
    if (physical_io_device *achan = find_io(*machine->devices, HID_AUDIO_CHANNEL))
        achan->audio_channel.ring = &ring;
    if (sys->has.set_audio_ring) sys->set_audio_ring(&ring);
    sys->audio_rings_ready();
    debugger_interface dbgr;
    sys->setup_debugger_interface(dbgr);

    {
        multi_file_set b;
        b.add("dc_boot.bin", bios.c_str());
        b.add("dc_flash.bin", bios.c_str());
        sys->load_BIOS(b);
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
        std::filesystem::path fp = rom;
        std::string dir = fp.parent_path().string();
        if (dir.empty()) dir = ".";
        mfs.clear();
        mfs.add(fp.filename().string().c_str(), dir.c_str());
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
        persistent_store *ps = pio_store(*pio);
        if (!ps || !ps->requested_size || ps->ready_to_use) continue;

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
                path = dir + "/" + jsm_memcard::basename(sys->kind, slot,
                    per_game ? game.c_str() : "System");
            } else {
                path = outp + " - " + slot + ".vmu";
            }
            ready_store(*ps, path);
            continue;
        }

        const char *ext = ps->ext[0] ? ps->ext : "store";
        ready_store(*ps, outp + "." + ext);
    }

    auto *dc = static_cast<DREAMCAST::core *>(sys);
    if (rtc_epoch >= 0) dc->set_current_rtc_epoch(rtc_epoch);
    for (jsm_core_option &option : dc->options) {
        option.value = dreamcast_option_value(options, option.key);
        if (option.consumer == COC_core && option.kind != jsm_core_option::OPTION_BUTTON)
            dc->option_changed(option.key, option.value);
    }
    for (auto &entry : options) {
        if (!dreamcast_option(entry.first))
            dc->option_changed(entry.first.c_str(), entry.second);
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
    const bool hw = dreamcast_option_value(options, "sw_renderer") == 0;
    dc->holly.capture_hw_snap = true;
    if (hw) {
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

    std::vector<u8> sw(static_cast<size_t>(640) * 480 * 4);
    std::vector<u32> hwpx(static_cast<size_t>(640) * 480);

    auto want_shot = [&](u64 f) {
        for (u64 s : shots) if (s == f) return true;
        return false;
    };

    i64 rtc_asserted = -2;
    std::chrono::steady_clock::time_point gb_t0;
    u64 gb_mc0 = 0;
    bool gb_started = false;
    dc_host_renderer::totals gb_counts{};
    u64 gb_busy0 = 0;

    bool failed = false;
    for (u64 f = 0; f < frames; f++) {
        while (topology_event_index < topology_events.size()
               && topology_events[topology_event_index].first == f) {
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
            i64 e = -1;
            for (auto &cp : rtc_sched) {
                if (cp.first <= f) e = cp.second;
                else break;
            }
            if (e >= 0) {
                dc->set_current_rtc_epoch(e);
                rtc_asserted = e;
            }
        }
        if (benchmark && f == gpu_bench_from) {
            gb_t0 = std::chrono::steady_clock::now();
            gb_mc0 = dc->master_cycles;
            gb_started = true;
            if (hw) {
                gb_counts = host.counts();
                gb_busy0 = host.render_busy_ns();
            }
        }
        const bool shot = want_shot(f);
        if (hw) host.want_scanout.store(shot, std::memory_order_relaxed);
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
        if (hw) {
            u64 shown = 0;
            if (!host.take_display(hwpx.data(), &shown)) std::fill(hwpx.begin(), hwpx.end(), 0xff000000u);
            snprintf(path, sizeof(path), "%s_hw_f%05llu.png", outp.c_str(), static_cast<unsigned long long>(f));
            stbi_write_png(path, 640, 480, 4, hwpx.data(), 640 * 4);
            const auto c = host.counts();
            printf("[shot f%llu] frame %llu  renders=%llu rtt=%llu blits=%llu presents=%llu holds=%llu stores=%llu "
                   "touches=%llu dropped=%llu views=%llu pages=%llu\n",
                   static_cast<unsigned long long>(f), static_cast<unsigned long long>(shown), static_cast<unsigned long long>(c.renders),
                   static_cast<unsigned long long>(c.rtt_renders), static_cast<unsigned long long>(c.blits), static_cast<unsigned long long>(c.presents),
                   static_cast<unsigned long long>(c.holds), static_cast<unsigned long long>(c.stores), static_cast<unsigned long long>(c.touches),
                   static_cast<unsigned long long>(c.dropped), static_cast<unsigned long long>(c.views), static_cast<unsigned long long>(c.pages));
        }

        u32 w = 0, h = 0;
        present_dims(disp, w, h);
        u32 oc = 0, orr = 0;
        bool uv = false;
        jsm_present(sys, jsm::systems::DREAMCAST, *disp, sw.data(), 0, 0, w, h, nullptr, oc, orr, uv);
        snprintf(path, sizeof(path), "%s_sw_f%05llu.png", outp.c_str(), static_cast<unsigned long long>(f));
        stbi_write_png(path, static_cast<i32>(w), static_cast<i32>(h), 4, sw.data(), static_cast<i32>(w * 4));
        printf("  wrote %s_{sw,hw}_f%05llu.png  (sw %ux%u)\n", outp.c_str(), static_cast<unsigned long long>(f), w, h);
    }

    if (hw) host.settle();
    if (gb_started) {
        f64 ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - gb_t0).count();
        f64 eq = ms > 0 ? static_cast<f64>(dc->master_cycles - gb_mc0) / (ms / 1000.0) / 1e6 : 0.0;
        printf("[gpu-bench] frames %llu..%llu  eq %.1f MHz  (wall %.1f ms, %llu cyc)\n",
               static_cast<unsigned long long>(gpu_bench_from), static_cast<unsigned long long>(frames), eq, ms, static_cast<unsigned long long>(dc->master_cycles - gb_mc0));
        if (hw) {
            const auto c = host.counts();
            printf("[gpu-bench] emu thread: hand-over %.1f ms, waiting %.1f ms; render thread busy %.1f ms; "
                   "renders %llu rtt %llu blits %llu presents %llu stores %llu touches %llu dropped %llu views %llu pages %llu\n",
                   (c.hand_over_ns - gb_counts.hand_over_ns) / 1e6, (c.wait_ns - gb_counts.wait_ns) / 1e6,
                   (host.render_busy_ns() - gb_busy0) / 1e6,
                   static_cast<unsigned long long>(c.renders - gb_counts.renders), static_cast<unsigned long long>(c.rtt_renders - gb_counts.rtt_renders),
                   static_cast<unsigned long long>(c.blits - gb_counts.blits), static_cast<unsigned long long>(c.presents - gb_counts.presents),
                   static_cast<unsigned long long>(c.stores - gb_counts.stores), static_cast<unsigned long long>(c.touches - gb_counts.touches),
                   static_cast<unsigned long long>(c.dropped - gb_counts.dropped), static_cast<unsigned long long>(c.views - gb_counts.views),
                   static_cast<unsigned long long>(c.pages - gb_counts.pages));
        }
    }
    if (hw) host.detach();
    if (el1) {
        if (!el1::shutdown()) failed = true;
        el1::remove_dc_memory();
    }
    return failed ? 1 : 0;
}
