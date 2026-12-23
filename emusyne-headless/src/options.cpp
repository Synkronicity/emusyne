#include "headless.h"

namespace headless {
namespace {

static bool parse_option_value(jsm::systems system, std::string &key, const std::string &text, i32 &value,
                               const char *where)
{
    char *end = nullptr;
    const long number = std::strtol(text.c_str(), &end, 10);
    if (!text.empty() && end && !*end) {
        value = static_cast<i32>(number);
        core_option_replace_deprecated(key, value, true, where);
        return true;
    }
    const std::string_view replacement = deprecated_core_option_replacement(key);
    if (const core_option_description *option =
            run_option_description(system, replacement.empty() ? std::string_view(key) : replacement))
        for (const config_choice_description &choice : option->choices)
            if (choice.id.value == text) {
                value = static_cast<i32>(choice.value);
                core_option_replace_deprecated(key, value, false, where);
                return true;
            }
    return false;
}

// Print the controller's digital button names (for authoring input scripts). Only needs
// describe_io (new_system), no BIOS/ROM.
void print_buttons(run_config config) {
    headless_machine_owner owner = construct_headless_machine(config);
    jsm_system *sys = owner.system();
    if (!sys) { printf("new_system failed\n"); return; }
    for (physical_io_device *pio : owner.cataloged->devices->physical_io_devices(HID_CONTROLLER)) {
        printf("buttons:");
        for (auto &b : pio->controller.digital_buttons) printf(" %s", b.name);
        printf("\n");
    }
}

// Core name -> system kind. Names match AppSettings::sys_to_cli so the harness can use the
// same identifiers the GUI uses. "auto" defers to extension sniffing on the ROM path.
bool parse_core(const std::string &s, jsm::systems &kind)
{
    if (const core_mode_description *mode = get_hardware_catalog().find_core_mode({s})) {
        kind = mode->system;
        return true;
    }
    return false;
}

bool retired_xbox_machine(const std::string &path)
{
    std::string extension = std::filesystem::path(path).extension().string();
    for (auto &c : extension) c = static_cast<char>(tolower(static_cast<u8>(c)));
    return extension == ".xmachine";
}

// Infer the system from a ROM file extension (for core == "auto").
bool ext_to_core(const std::string &rom_path, jsm::systems &kind)
{
    size_t dot = rom_path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string e = rom_path.substr(dot + 1);
    for (auto &c : e) c = static_cast<char>(tolower(static_cast<u8>(c)));
    if (const core_mode_description *mode = get_hardware_catalog().find_auto_detect_mode("." + e)) {
        kind = mode->system;
        return true;
    }
    return false;
}

// Resolve a script path entry: absolute stays, relative is joined under `base` (if given).
std::string resolve_path(const std::string &base, const std::string &p)
{
    if (p.empty() || p[0] == '/') return p;
    if (!base.empty()) return base + "/" + p;
    return p;
}

// File-based run script. One directive per line; '#' starts a full-line comment. Example:
//   core   genesis
//   rom    genesis/Sonic the Hedgehog (USA, Europe).md   # relative to --roms
//   bios   master_system                                 # subdir under --bios-base (optional)
//   frames 300
//   press  start 120 124                                 # hold <button> over frames [a..b]
//   shot   120
//   shot   299
//   crc    on
// `rom`/`bios` relative paths resolve against roms_dir / bios_base. Returns false on error.
bool load_script(const std::string &path, run_config &cfg,
                 const std::string &roms_dir, const std::string &bios_base)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) { printf("cannot open script %s\n", path.c_str()); return false; }
    char line[2048];
    bool have_core = false, have_rom = false;
    while (fgets(line, sizeof line, f)) {
        std::string s(line);
        size_t nl = s.find_first_of("\r\n"); if (nl != std::string::npos) s.resize(nl);
        size_t b = s.find_first_not_of(" \t"); if (b == std::string::npos) continue;
        s = s.substr(b);
        if (s.empty() || s[0] == '#') continue;
        size_t sp = s.find_first_of(" \t");
        std::string key = (sp == std::string::npos) ? s : s.substr(0, sp);
        std::string rest;
        if (sp != std::string::npos) {
            size_t rb = s.find_first_not_of(" \t", sp);
            if (rb != std::string::npos) rest = s.substr(rb);
        }
        if (key == "core") {
            if (!parse_core(rest, cfg.kind)) { printf("script: bad core '%s'\n", rest.c_str()); fclose(f); return false; }
            cfg.core_name = rest; have_core = true;
        } else if (key == "rom") { cfg.rom_path = resolve_path(roms_dir, rest); have_rom = true; }
        else if (key == "bios") { cfg.bios_dir = resolve_path(bios_base, rest); }
        else if (key == "frames") { cfg.frames = strtoull(rest.c_str(), nullptr, 10); }
        else if (key == "interval") { cfg.interval = strtoull(rest.c_str(), nullptr, 10); }
        else if (key == "out") { cfg.out_prefix = rest; }
        else if (key == "crc") { cfg.crc = (rest != "off" && rest != "0" && rest != "false"); }
        else if (key == "audio") { cfg.audio = (rest != "off" && rest != "0" && rest != "false"); }
        else if (key == "shot") { cfg.shots.push_back(strtoull(rest.c_str(), nullptr, 10)); }
        else if (key == "view") { cfg.views.push_back(rest); }
        else if (key == "view-opt") { size_t colon = rest.rfind(':'), eq = rest.rfind('=');
            if (colon != std::string::npos && eq != std::string::npos && eq > colon)
                cfg.view_opts.push_back({rest.substr(0, colon), atoi(rest.substr(colon + 1, eq - colon - 1).c_str()), atoi(rest.substr(eq + 1).c_str())}); }
        else if (key == "option") { char k[64]; i32 v = 0;
            if (sscanf(rest.c_str(), "%63s %d", k, &v) == 2) cfg.options.push_back({k, v});
            else printf("script: bad option '%s' (want: option <key> <value>)\n", rest.c_str()); }
        else if (key == "machine") {
            size_t split = rest.find_first_of(" \t");
            size_t value_start = split == std::string::npos
                    ? std::string::npos : rest.find_first_not_of(" \t", split);
            if (split == std::string::npos || value_start == std::string::npos)
                printf("script: bad machine field '%s' (want: machine <field> <value>)\n",
                       rest.c_str());
            else
                cfg.machine_values.emplace_back(
                        rest.substr(0, split),
                        rest.substr(value_start));
        } else if (key == "resource") {
            size_t split = rest.find_first_of(" \t");
            size_t value_start = split == std::string::npos ? std::string::npos : rest.find_first_not_of(" \t", split);
            if (split == std::string::npos || value_start == std::string::npos)
                printf("script: bad resource '%s' (want: resource <slot> <path>)\n", rest.c_str());
            else
                cfg.resource_values.emplace_back(rest.substr(0, split),
                    resolve_path(roms_dir, rest.substr(value_start)));
        } else if (key == "press") {
            char btn[128]; unsigned long long a = 0, e = 0;
            if (sscanf(rest.c_str(), "%127s %llu %llu", btn, &a, &e) == 3) {
                input_window w; w.button = btn; w.start = a; w.end = e; cfg.inputs.push_back(w);
            } else printf("script: bad press '%s' (want: press <button> <start> <end>)\n", rest.c_str());
        } else
            printf("script: unknown directive '%s'\n", key.c_str());
    }
    fclose(f);
    if (!have_core || !have_rom) { printf("script %s missing core/rom\n", path.c_str()); return false; }
    return true;
}

bool parse_press(const std::string &s, input_window &win)
{
    std::string rest = s;
    win.player = 0;
    if ((rest[0] == 'p' || rest[0] == 'P') && rest.size() > 2 && isdigit(static_cast<u8>(rest[1])) && rest[2] == ':') {
        win.player = rest[1] - '1';
        if (win.player < 0) win.player = 0;
        rest = rest.substr(3);
    }
    size_t c1 = rest.find(':');
    if (c1 == std::string::npos) return false;
    size_t c2 = rest.find(':', c1 + 1);
    if (c2 == std::string::npos) return false;
    win.button = rest.substr(0, c1);
    win.start = strtoull(rest.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 10);
    win.end = strtoull(rest.substr(c2 + 1).c_str(), nullptr, 10);
    return true;
}

static bool expand_replay_into_cfg(run_config &cfg, bool user_set_frames)
{
    input_record_header hdr;
    std::vector<input_record_line> body;
    if (!read_input_record(cfg.replay_file, hdr, body)) {
        printf("--replay: cannot read %s\n", cfg.replay_file.c_str());
        return false;
    }
    configuration_error construction_error;
    if (!input_record_machine_construction_request(
                hdr, cfg.construction_request, construction_error)) {
        printf("--replay: invalid machine construction: %s\n",
               construction_error.message.c_str());
        return false;
    }
    cfg.has_construction_request = true;
    cfg.recorded_devices = hdr.devices;
    cfg.recorded_relationships = hdr.relationships;
    if (cfg.bios_dir.empty() && !hdr.bios_dir.empty()) cfg.bios_dir = hdr.bios_dir;
    const core_mode_description *recorded_mode = get_hardware_catalog().find_core_mode({hdr.core_mode});
    if (cfg.construction_request.mode && recorded_mode && recorded_mode->system == cfg.kind &&
        cfg.construction_request.mode != recorded_mode) {
        printf("--replay: the %s recording's choices make it a %.*s machine\n", hdr.core_mode.c_str(),
               static_cast<i32>(cfg.construction_request.mode->label.size()),
               cfg.construction_request.mode->label.data());
        cfg.kind = cfg.construction_request.mode->system;
    }
    if (!cfg.construction_request.mode
        || cfg.construction_request.mode->system != cfg.kind) {
        printf("--replay: recording mode %s does not match selected core\n",
               hdr.core_mode.c_str());
        return false;
    }
    const std::filesystem::path replay_dir = std::filesystem::path(cfg.replay_file).parent_path();
    const std::filesystem::path primary_name = std::filesystem::path(cfg.rom_path).filename();
    for (const auto &binding : hdr.resource_bindings) {
        std::filesystem::path backing(binding.backing_path);
        if (!hdr.rom.empty() && primary_name == hdr.rom && backing.filename() == hdr.rom) continue;
        const bool overridden = std::find_if(cfg.resource_values.begin(), cfg.resource_values.end(),
                                    [&](const auto &candidate) { return candidate.first == binding.slot_id; }) !=
            cfg.resource_values.end();
        if (overridden) continue;
        if (backing.is_relative()) backing = replay_dir / backing;
        cfg.resource_values.emplace_back(binding.slot_id, backing.lexically_normal().string());
    }
    if (cfg.vmu_seed.empty()) {
        std::string rdir, rname, rstem; split_path(cfg.replay_file, rdir, rname, rstem);
        std::string cand;
        if (!hdr.vmu.empty())
            cand = (hdr.vmu.front() == '/') ? hdr.vmu : rdir + "/" + hdr.vmu;
        else
            cand = rdir + "/" + rstem + ".vmu";
        if (FILE *vf = fopen(cand.c_str(), "rb")) { fclose(vf); cfg.vmu_seed = cand;
            printf("--replay: VMU seed %s\n", cand.c_str()); }
        else if (!hdr.vmu.empty())
            printf("--replay: WARNING vmu '%s' not found (looked at %s) -- starting from a blank card\n",
                   hdr.vmu.c_str(), cand.c_str());
    }
    std::vector<std::pair<std::string, i32>> merged;
    for (auto &ho : hdr.options) {
        bool overridden = false;
        for (auto &co : cfg.options) if (co.first == ho.first) { overridden = true; break; }
        if (!overridden) merged.push_back(ho);
    }
    for (const core_option_description &option : cfg.construction_request.mode->options) {
        if (!option.record || !option.has_legacy_value) continue;
        const std::string key(option.id.value);
        const auto named = [&](const auto &entry) { return entry.first == key; };
        if (std::none_of(hdr.options.begin(), hdr.options.end(), named) &&
            std::none_of(cfg.options.begin(), cfg.options.end(), named))
            merged.emplace_back(key, static_cast<i32>(option.legacy_integer));
    }
    for (auto &co : cfg.options) merged.push_back(co);
    cfg.options = merged;

    if (cfg.rtc_epoch < 0 && hdr.rtc_epoch >= 0) cfg.rtc_epoch = hdr.rtc_epoch;

    u64 frame = 0;
    i64 last_rtc = -2;
    bool touch_down = false;
    i32 touch_x = 0;
    i32 touch_y = 0;
    bool mouse_absolute_valid = false;
    i32 mouse_absolute_x = 0;
    i32 mouse_absolute_y = 0;
    bool mouse_absolute_down = false;
    for (auto &ln : body) {
        if (ln.kind != IRLK_input) {
            cfg.topology_events.emplace_back(frame, ln);
            continue;
        }
        u64 start = frame, end = frame + (ln.nframes ? ln.nframes : 1) - 1;
        frame = end + 1;
        if (ln.rtc_epoch >= 0 && ln.rtc_epoch != last_rtc) {
            int64_t offset{};
            const i64 local_seconds = local_utc_offset(static_cast<std::time_t>(ln.rtc_epoch), offset)
                ? ln.rtc_epoch + offset : -1;
            cfg.rtc_schedule.push_back({start, ln.rtc_epoch, local_seconds}); last_rtc = ln.rtc_epoch;
        }
        const std::string &spec = ln.spec;
        bool command_only = false;
        if (spec.rfind("touch ", 0) == 0) {
            std::istringstream stream(spec);
            std::string command;
            if (!(stream >> command >> touch_x >> touch_y)) {
                printf("--replay: malformed touch input '%s'\n", spec.c_str());
                return false;
            }
            stream >> std::ws;
            if (!stream.eof()) {
                printf("--replay: malformed touch input '%s'\n", spec.c_str());
                return false;
            }
            touch_down = true;
            command_only = true;
        } else if (spec == "untouch") {
            touch_down = false;
            command_only = true;
        } else if (spec.rfind("mouseabs ", 0) == 0) {
            if (spec == "mouseabs off") {
                mouse_absolute_valid = false;
            } else {
                std::istringstream stream(spec);
                std::string command;
                i32 down = 0;
                if (!(stream >> command >> mouse_absolute_x >> mouse_absolute_y >> down) || (down != 0 && down != 1)) {
                    printf("--replay: malformed absolute mouse input '%s'\n", spec.c_str());
                    return false;
                }
                stream >> std::ws;
                if (!stream.eof()) {
                    printf("--replay: malformed absolute mouse input '%s'\n", spec.c_str());
                    return false;
                }
                mouse_absolute_down = down != 0;
                mouse_absolute_valid = true;
            }
            command_only = true;
        }

        if (touch_down)
            cfg.touches.push_back({
                .start = start,
                .end = end,
                .x = touch_x,
                .y = touch_y,
            });
        if (mouse_absolute_valid)
            cfg.mouse_inputs.push_back({
                .start = start,
                .end = end,
                .absolute = true,
                .absolute_valid = true,
                .absolute_x = mouse_absolute_x,
                .absolute_y = mouse_absolute_y,
                .absolute_down = mouse_absolute_down,
            });
        if (command_only || spec == "-" || spec.empty()) continue;

        std::vector<std::string> controller_tokens;
        if (spec.find('|') != std::string::npos) {
            std::vector<std::string> keys;
            i32 mouse_dx = 0;
            i32 mouse_dy = 0;
            u32 mouse_buttons = 0;
            decode_button_spec(spec, controller_tokens, keys, mouse_dx, mouse_dy, mouse_buttons);
            if (!keys.empty())
                cfg.keyboard_inputs.push_back({
                    .start = start,
                    .end = end,
                    .keys = std::move(keys),
                });
            if (mouse_dx || mouse_dy || mouse_buttons)
                cfg.mouse_inputs.push_back({
                    .start = start,
                    .end = end,
                    .dx = mouse_dx,
                    .dy = mouse_dy,
                    .buttons = mouse_buttons,
                });
        } else {
            controller_tokens = split_buttons(spec);
        }
        for (auto &prefixed : controller_tokens) {
            std::string_view control;
            input_window w; w.start = start; w.end = end;
            w.player = static_cast<i32>(input_record_token_player(prefixed, control));
            const std::string tok(control);
            size_t eq = tok.find('=');
            if (eq != std::string::npos) {
                w.button = tok.substr(0, eq);
                w.analog_raw = static_cast<i32>(strtol(tok.c_str() + eq + 1, nullptr, 0));
            } else {
                w.button = tok;
            }
            cfg.inputs.push_back(w);
        }
    }
    if (!user_set_frames) cfg.frames = frame;
    printf("--replay: %s -> %zu controller, %zu keyboard, %zu mouse, %zu touch input windows, %llu frames, rtc seed "
           "%lld, %zu RTC change-points\n",
        cfg.replay_file.c_str(), cfg.inputs.size(), cfg.keyboard_inputs.size(), cfg.mouse_inputs.size(),
        cfg.touches.size(), static_cast<unsigned long long>(frame), static_cast<long long>(cfg.rtc_epoch),
        cfg.rtc_schedule.size());
    return true;
}

bool parse_touch(const std::string &s, touch_window &t)
{
    i32 x, y; unsigned long long a, b;
    if (sscanf(s.c_str(), "%d:%d:%llu:%llu", &x, &y, &a, &b) != 4) return false;
    t.x = x; t.y = y; t.start = a; t.end = b;
    return true;
}

} // namespace

void usage(const char *argv0)
{
    printf("usage: %s <core|auto> <rom-path> [--bios <dir>] [--frames N]\n"
           "          [--interval N] [--out <prefix>] [--debug] [--press btn:start:end]...\n"
           "    core: a stable catalog mode ID (for example nes.ntsc, nes.pal,\n"
           "          atari_2600.pal, playstation.pal, apple2.enhanced, pc.lle (PC with a\n"
           "          Pentium, Pentium II or III), pc.early (PC with an 8086 to 486),\n"
           "          or dreamcast.retail)\n"
           "          'auto' infers the core from the ROM file extension\n"
           "    --debug   mirror the GUI with a debug window open (::dbg.do_debug=1)\n"
           "    --testbench             run a target-side test until it writes its result register\n"
           "    --test-cycles <N>       testbench timeout in emulated master cycles (default 50000000)\n"
           "    --test-warmup-frames <N> boot frames before launching a test PRG (default 180)\n"
           "    --machine <field>=<value>   set a catalog construction field (repeatable)\n"
           "                     PC examples: cpu=pentium_2 cpu_mhz=300_mhz ram=64_mb (pc.lle),\n"
           "                     cpu=80386 bios=bochs sound_card=sound_blaster_16 ram=12_mb (pc.early)\n"
           "    --resource <slot>=<path>    bind a stable media/storage slot before power-on\n"
           "                     PC examples: floppy=boot.img hard_disk=hd.img\n"
           "    --resource-at <frame>:<slot>=<path>   bind media while running (an open tray stays open)\n"
           "    --drive <slot>:open|close:<frame>     open or close a drive's tray while running\n"
           "    --game-content <dir>   the game content library: an Xbox 360's hard_disk gets the disc's\n"
           "                     title's updates and downloads from the game's folder before power-on;\n"
           "                     an Xbox's disk every game's content and updates, signed for its console\n"
           "    --session-disk   a QCOW2 hard disk (xemu's) is read, not written: what the machine\n"
           "                     writes lasts until the run ends\n"
           "    --option <key>=<integer>    set a runtime emulator control after construction\n"
           "    --option-at <frame>:<key>=<integer>  set one as that frame starts (repeatable)\n"
           "    --view <label>   also capture the named debug image-view (substring match, or 'all')\n"
           "                     at each shot, to <out>_<label>_fNNNNN.png. Repeatable.\n"
           "    --view-list      list this core's debug image-views (and their options) and exit\n"
           "    --view-opt <view-substr>:<opt-idx>=<value>   set a view's radio/combo/checkbox\n"
           "                     option before capture (see --view-list for indices). Repeatable.\n",
        argv0);
#if DC_LOCKSTEP_DIAG
    printf("    --jit-lockstep   compare Dreamcast execution at JIT boundaries\n"
           "    --dc-lockstep-reference ci|jit|interpreter   select the reference tier (default ci)\n"
           "    --dc-lockstep-null   use the selected reference tier on both sides\n");
#endif
}

std::optional<i32> parse_command_line(i32 argc, char **argv, bool use_el1, run_config &cfg)
{
    std::string script, roms_dir, bios_base;
    std::vector<std::string> pos; // positional core + rom (non-script mode)

    // Single pass collects flags; the script (if any) is loaded after so CLI flags override it.
    struct deferred { std::string hdd_dir, share_dir, opt_rom; std::string out, bios, saves; u64 frames = 0, interval = 0; bool has_frames = false,
        has_interval = false, crc = false, has_crc = false, audio = false; std::vector<u64> shots;
        std::vector<input_window> press;
        std::vector<touch_window> touches;
        bool interactive = false; bool testbench = false; u64 test_cycles = 50'000'000; u64 test_warmup_frames = 180; std::string io_dir; bool no_render = false; bool el1 = ::el1::default_resident(); bool parse_no_render = false; bool verify_shot = false;
        u64 bench_from = 0;
        i64 rtc_epoch = -1;
        u32 auto_scale = 0;
        bool gpu_load = false;
        CHD_LOAD_MODE chd_mode = CHD_ASYNC;
        bool session_disk = false;
        std::string game_content;
        bool jit_lockstep = false; u64 lockstep_start = 700;
#if DC_LOCKSTEP_DIAG
        bool dc_lockstep_null = false;
        i32 dc_lockstep_reference = 1;
#endif
        bool ss_test = false; u64 ss_window = 120; std::string ss_savefile, ss_loadfile;
        std::string record_file, replay_file;
        std::vector<std::string> xbox_patches;
        bool input_real_time = false;
        std::vector<std::pair<std::string, i32>> options;
        std::vector<run_config::option_change> option_schedule;
        std::vector<std::pair<size_t, std::string>> option_texts, option_schedule_texts;
        std::vector<std::pair<std::string, std::string>> machine_values;
        std::vector<std::pair<std::string, std::string>> resource_values;
        std::vector<run_config::media_event> media_events;
        std::vector<std::pair<std::string, std::string>> attachments;
        std::vector<keyboard_window> keyboard_inputs;
        std::vector<mouse_window> mouse_inputs;
        std::vector<std::string> views;
        std::vector<run_config::view_opt_override> view_opts;
        bool pc_dynamic = false, pc_dynamic_paced = false, xbox_dynamic = false, xbox_dynamic_paced = false;
        u32 pc_min_mhz = 0, pc_target_mhz = 0;
        std::string pc_execution;
        std::optional<u32> pc_jit_threshold;
        u32 audio_channels = 0; } cli;
    cli.el1 = use_el1;
    bool dbg = false, list_buttons = false, view_list = false;
    i32 gdb_port_arg = 0;

    for (i32 i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&](const char *what) -> std::string {
            if (i + 1 >= argc) { printf("missing value for %s\n", what); exit(1); }
            return argv[++i];
        };
        if (a == "--script") script = next("--script");
        else if (a == "--roms") roms_dir = next("--roms");
        else if (a == "--bios-base") bios_base = next("--bios-base");
        else if (a == "--bios") cli.bios = next("--bios");
        else if (a == "--frames") { cli.frames = strtoull(next("--frames").c_str(), nullptr, 10); cli.has_frames = true; }
        else if (a == "--interval") { cli.interval = strtoull(next("--interval").c_str(), nullptr, 10); cli.has_interval = true; }
        else if (a == "--out") cli.out = next("--out");
        else if (a == "--saves") cli.saves = next("--saves");
        else if (a == "--async-workers") g_work_pool.configure(atoi(next("--async-workers").c_str()));
        else if (a == "--debug") dbg = true;
        else if (a == "--gdb") gdb_port_arg = static_cast<i32>(strtol(next("--gdb").c_str(), nullptr, 10));
        else if (a == "--buttons") list_buttons = true;
        else if (a == "--crc") { cli.crc = true; cli.has_crc = true; }
        else if (a == "--audio") cli.audio = true;
        else if (a == "--audio-channels") cli.audio_channels = static_cast<u32>(strtoul(next("--audio-channels").c_str(), nullptr, 10));
        else if (a == "--shot") cli.shots.push_back(strtoull(next("--shot").c_str(), nullptr, 10));
        else if (a == "--option-at") {
            const std::string spec = next("--option-at");
            const size_t colon = spec.find(':'), eq = spec.find('=', colon == std::string::npos ? 0 : colon);
            if (colon != std::string::npos && eq != std::string::npos && eq > colon + 1) {
                cli.option_schedule.push_back({strtoull(spec.substr(0, colon).c_str(), nullptr, 10),
                                               spec.substr(colon + 1, eq - colon - 1), 0});
                cli.option_schedule_texts.emplace_back(cli.option_schedule.size() - 1, spec.substr(eq + 1));
            }
            else printf("bad --option-at (want frame:key=value)\n");
        }
        else if (a == "--option") { std::string kv = next("--option"); size_t eq = kv.find('=');
            if (eq != std::string::npos) {
                cli.options.push_back({kv.substr(0, eq), 0});
                cli.option_texts.emplace_back(cli.options.size() - 1, kv.substr(eq + 1));
            }
            else printf("bad --option (want key=value)\n"); }
        else if (a == "--machine") {
            std::string kv = next("--machine");
            size_t eq = kv.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < kv.size())
                cli.machine_values.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            else
                printf("bad --machine (want stable_field_id=value)\n");
        } else if (a == "--resource-at" || a == "--drive") {
            const bool drive = a == "--drive";
            const std::string spec = next(a.c_str());
            run_config::media_event event;
            bool ok = false;
            if (drive) {
                const size_t first = spec.find(':'), last = spec.rfind(':');
                if (first != std::string::npos && last > first) {
                    event.slot = spec.substr(0, first);
                    event.action = spec.substr(first + 1, last - first - 1);
                    event.frame = strtoull(spec.c_str() + last + 1, nullptr, 10);
                    ok = !event.slot.empty() && (event.action == "open" || event.action == "close");
                }
            } else {
                const size_t colon = spec.find(':'), eq = spec.find('=');
                if (colon != std::string::npos && eq != std::string::npos && eq > colon + 1 && eq + 1 < spec.size()) {
                    event.frame = strtoull(spec.c_str(), nullptr, 10);
                    event.slot = spec.substr(colon + 1, eq - colon - 1);
                    event.path = spec.substr(eq + 1);
                    ok = true;
                }
            }
            if (!ok) printf(drive ? "bad --drive (want slot:open|close:frame)\n"
                                  : "bad --resource-at (want frame:slot=path)\n");
            else {
                auto &events = cli.media_events;
                events.insert(std::upper_bound(events.begin(), events.end(), event,
                    [](const auto &a, const auto &b) { return a.frame < b.frame; }), event);
            }
        } else if (a == "--resource") {
            std::string kv = next("--resource");
            size_t eq = kv.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < kv.size())
                cli.resource_values.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            else
                printf("bad --resource (want stable_slot_id=path)\n");
        } else if (a == "--press") {
            input_window w;
            if (parse_press(next("--press"), w)) {
                if (w.button.find('|') != std::string::npos) {
                    std::vector<std::string> ctrl, keys;
                    i32 mdx = 0, mdy = 0;
                    u32 mbtn = 0;
                    decode_button_spec(w.button, ctrl, keys, mdx, mdy, mbtn);
                    if (!keys.empty())
                        cli.keyboard_inputs.push_back({.start = w.start, .end = w.end,
                                                       .keys = std::move(keys)});
                    if (mdx || mdy || mbtn)
                        cli.mouse_inputs.push_back({.start = w.start, .end = w.end,
                                                    .dx = mdx, .dy = mdy, .buttons = mbtn});
                    for (const std::string &token : ctrl) {
                        input_window cw = w;
                        cw.button = token;
                        cli.press.push_back(cw);
                    }
                } else cli.press.push_back(w);
            }
            else
                printf("bad --press (want btn:start:end, or ctrl|keys|mouse:start:end)\n");
        } else if (a == "--attach") {
            const std::string kv = next("--attach");
            const size_t eq = kv.find('=');
            if (eq != std::string::npos && eq > 0)
                cli.attachments.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            else
                printf("bad --attach (want port_id=device_type_id)\n");
        } else if (a == "--touch") {
            touch_window t;
            if (parse_touch(next("--touch"), t)) cli.touches.push_back(t);
            else
                printf("bad --touch (want x:y:start:end)\n");
        } else if (a == "--view")
            cli.views.push_back(next("--view"));
        else if (a == "--view-opt") { std::string s = next("--view-opt");
            size_t colon = s.rfind(':'), eq = s.rfind('=');
            if (colon != std::string::npos && eq != std::string::npos && eq > colon)
                cli.view_opts.push_back({s.substr(0, colon), atoi(s.substr(colon + 1, eq - colon - 1).c_str()), atoi(s.substr(eq + 1).c_str())});
            else printf("bad --view-opt (want <view-substr>:<opt-idx>=<value>)\n"); }
        else if (a == "--view-list") view_list = true;
        else if (a == "--interactive") cli.interactive = true;
        else if (a == "--testbench") cli.testbench = true;
        else if (a == "--test-cycles") cli.test_cycles = strtoull(next("--test-cycles").c_str(), nullptr, 10);
        else if (a == "--test-warmup-frames") cli.test_warmup_frames = strtoull(next("--test-warmup-frames").c_str(), nullptr, 10);
        else if (a == "--no-render") cli.no_render = true;
        else if (a == "--el1") cli.el1 = true;
        else if (a == "--pc-dynamic") cli.pc_dynamic = true;
        else if (a == "--pc-dynamic-paced") cli.pc_dynamic = cli.pc_dynamic_paced = true;
        else if (a == "--xbox-dynamic") cli.xbox_dynamic = true;
        else if (a == "--xbox-dynamic-paced") cli.xbox_dynamic = cli.xbox_dynamic_paced = true;
        else if (a == "--pc-realtime-clock") {
            const std::string value = next("--pc-realtime-clock");
            if (sscanf(value.c_str(), "%u:%u", &cli.pc_min_mhz, &cli.pc_target_mhz) != 2) {
                printf("--pc-realtime-clock requires MIN:TARGET MHz\n");
                return 2;
            }
        }
        else if (a == "--pc-execution") {
            cli.pc_execution = next("--pc-execution");
            if (cli.pc_execution != "ci" && cli.pc_execution != "jit-sync" &&
                cli.pc_execution != "jit-async" && cli.pc_execution != "jit-tiered" &&
                cli.pc_execution != "jit-copied") {
                printf("--pc-execution requires ci, jit-sync, jit-async, jit-tiered, or jit-copied\n");
                return 2;
            }
        }
        else if (a == "--pc-jit-threshold")
            cli.pc_jit_threshold = static_cast<u32>(std::strtoul(next("--pc-jit-threshold").c_str(), nullptr, 0));
        else if (a == "--legacy") cli.el1 = false;
        else if (a == "--parse-no-render") cli.parse_no_render = true;
        else if (a == "--verify-shot") cli.verify_shot = true;
        else if (a == "--bench-from") cli.bench_from = strtoull(next("--bench-from").c_str(), nullptr, 10);
        else if (a == "--rtc") cli.rtc_epoch = strtoll(next("--rtc").c_str(), nullptr, 10);
        else if (a == "--auto-scale" || a == "--auto-scale-quality") {
            const std::string text = next(a.c_str());
#if EMUSYNE_HAS_CORE(xbox)
            const u32 sixths = scales::sixths_of(text.c_str());
            const f32 shown = static_cast<f32>(sixths ? sixths : scales::one) / static_cast<f32>(scales::one);
            cli.auto_scale = a == "--auto-scale" ? XBOX::scale_nearest_fitting(shown) : XBOX::scale_step_fitting(shown);
#endif
        }
        else if (a == "--gpu-load") cli.gpu_load = true;
        else if (a == "--chd-mode" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "ram") cli.chd_mode = CHD_TO_RAM;
            else if (m == "disc") cli.chd_mode = CHD_TO_DISC;
            else if (m == "async") cli.chd_mode = CHD_ASYNC;
            else if (m == "stream") cli.chd_mode = CHD_STREAM;
            else if (m == "ahead") cli.chd_mode = CHD_READ_AHEAD;
            else if (m == "auto") cli.chd_mode = CHD_AUTO;
            else { printf("--chd-mode expects ram|disc|async|stream|ahead|auto\n"); return 1; }
            cli.options.emplace_back("chd_mode", static_cast<i32>(cli.chd_mode));
        }
        else if (a == "--session-disk") cli.session_disk = true;
        else if (a == "--game-content") cli.game_content = next("--game-content");
#if defined(VK_NO_PROTOTYPES)
        else if (a == "--vulkan-driver") vk_dispatch_choose_driver(next("--vulkan-driver").c_str());
#endif
#if DC_LOCKSTEP_DIAG
        else if (a == "--dc-lockstep-null") cli.dc_lockstep_null = true;
        else if (a == "--dc-lockstep-reference") {
            auto value = next("--dc-lockstep-reference");
            if (value == "ci") cli.dc_lockstep_reference = 1;
            else if (value == "jit") cli.dc_lockstep_reference = 3;
            else if (value == "interpreter") cli.dc_lockstep_reference = 0;
            else { printf("--dc-lockstep-reference expects ci|jit|interpreter\n"); return 1; }
        }
#endif
        else if (a == "--jit-lockstep") { cli.jit_lockstep = true; cli.lockstep_start = strtoull(next("--jit-lockstep").c_str(), nullptr, 10); }
        else if (a == "--io") cli.io_dir = next("--io");
        else if (a == "--hdd-dir") cli.hdd_dir = next("--hdd-dir");
        else if (a == "--optrom") cli.opt_rom = next("--optrom"); // adapter ROM at 0xC8000
        else if (a == "--share") cli.share_dir = next("--share");
        else if (a == "--record") cli.record_file = next("--record");
        else if (a == "--xbox-patch") cli.xbox_patches.push_back(next("--xbox-patch"));
        else if (a == "--replay") cli.replay_file = next("--replay");
        else if (a == "--input-clock") {
            const std::string clock = next("--input-clock");
            if (clock == "real") cli.input_real_time = true;
            else if (clock != "frames") { printf("--input-clock: want frames or real, not '%s'\n", clock.c_str()); return 1; }
        }
        else if (a == "--ss-test") cli.ss_test = true;
        else if (a == "--ss-window") cli.ss_window = strtoull(next("--ss-window").c_str(), nullptr, 10);
        else if (a == "--ss-savefile") cli.ss_savefile = next("--ss-savefile");
        else if (a == "--ss-loadfile") cli.ss_loadfile = next("--ss-loadfile");
        else if (a.rfind("--", 0) == 0) { printf("unknown option '%s'\n", a.c_str()); usage(argv[0]); return 1; }
        else pos.push_back(a);
    }

    // Establish core + rom: from --script file, else from positional <core|auto> <rom>.
    if (!script.empty()) {
        if (!load_script(script, cfg, roms_dir, bios_base)) return 1;
    } else {
        if (pos.size() < (list_buttons ? 1u : 2u)) { usage(argv[0]); return 1; }
        cfg.core_name = pos[0]; cfg.rom_path = pos.size() > 1 ? pos[1] : "";
        bool ok = (cfg.core_name == "auto") ? ext_to_core(cfg.rom_path, cfg.kind)
                                            : parse_core(cfg.core_name, cfg.kind);
        if (!ok && retired_xbox_machine(cfg.rom_path)) {
            printf("Xbox .xmachine files are retired: use a .qcow2 hard disk (--new-machine X.qcow2 makes one)\n");
            return 1;
        }
        if (!ok) { printf("unknown core '%s' (or unrecognized ROM extension)\n", cfg.core_name.c_str());
                   usage(argv[0]); return 1; }
    }

    if (list_buttons) {
        cfg.machine_values = cli.machine_values;
        print_buttons(std::move(cfg));
        return 0;
    }

    // CLI flags override the script.
    cfg.debug = dbg;
    cfg.gdb_port = gdb_port_arg;
    if (!cli.out.empty()) cfg.out_prefix = cli.out;
    if (!cli.saves.empty()) cfg.saves_base = cli.saves;
    if (!cli.bios.empty()) cfg.bios_dir = cli.bios;
    if (cli.has_frames) cfg.frames = cli.frames;
    if (cli.has_interval) cfg.interval = cli.interval;
    if (cli.auto_scale) cfg.auto_scale = cli.auto_scale;
    if (cli.gpu_load) cfg.gpu_load = true;
    if (cli.has_crc) cfg.crc = cli.crc;
    if (cli.audio) cfg.audio = true;
    if (cli.audio_channels) cfg.audio_channels = cli.audio_channels;
    for (u64 s : cli.shots) cfg.shots.push_back(s);
    for (auto &p : cli.press) cfg.inputs.push_back(p);
    for (auto &t : cli.touches) cfg.touches.push_back(t);
    for (auto &at : cli.attachments) cfg.attachments.push_back(at);
    for (auto &k : cli.keyboard_inputs) cfg.keyboard_inputs.push_back(k);
    for (auto &m : cli.mouse_inputs) cfg.mouse_inputs.push_back(m);
    if (const core_mode_description *mode = get_hardware_catalog().find_core_mode(cfg.kind)) {
        std::vector<saved_configuration_value> values;
        for (const auto &[field, text] : cfg.machine_values) values.push_back({field, text});
        for (const auto &[field, text] : cli.machine_values) values.push_back({field, text});
        const core_mode_description &machine_mode = saved_configuration_mode(get_hardware_catalog(), *mode, values);
        if (&machine_mode != mode) {
            printf("machine: %.*s's choices make it a %.*s machine (%.*s)\n",
                   static_cast<i32>(mode->id.value.size()), mode->id.value.data(),
                   static_cast<i32>(machine_mode.label.size()), machine_mode.label.data(),
                   static_cast<i32>(machine_mode.id.value.size()), machine_mode.id.value.data());
            cfg.kind = machine_mode.system;
        }
    }
    for (const auto &[index, text] : cli.option_texts)
        if (!parse_option_value(cfg.kind, cli.options[index].first, text, cli.options[index].second, "--option")) {
            printf("bad --option %s=%s: not an integer or one of the option's choices\n",
                   cli.options[index].first.c_str(), text.c_str());
            return 1;
        }
    for (const auto &[index, text] : cli.option_schedule_texts)
        if (!parse_option_value(cfg.kind, cli.option_schedule[index].key, text, cli.option_schedule[index].value,
                                "--option-at")) {
            printf("bad --option-at %s=%s: not an integer or one of the option's choices\n",
                   cli.option_schedule[index].key.c_str(), text.c_str());
            return 1;
        }
    for (auto &o : cli.options) cfg.options.push_back(o);
    for (auto &o : cli.option_schedule) cfg.option_schedule.push_back(o);
    for (auto &field : cli.machine_values) cfg.machine_values.push_back(field);
    for (auto &resource : cli.resource_values) cfg.resource_values.push_back(resource);
    cfg.media_events = cli.media_events;
    for (auto &v : cli.views) cfg.views.push_back(v);
    for (auto &vo : cli.view_opts) cfg.view_opts.push_back(vo);
    cfg.view_list = view_list;
    cfg.interactive = cli.interactive;
    cfg.testbench = cli.testbench;
    cfg.test_cycles = cli.test_cycles;
    cfg.test_warmup_frames = cli.test_warmup_frames;
    cfg.no_render = cli.no_render;
    cfg.el1 = cli.el1;
    cfg.pc_dynamic = cli.pc_dynamic;
    cfg.pc_dynamic_paced = cli.pc_dynamic_paced;
    cfg.xbox_dynamic = cli.xbox_dynamic;
    cfg.xbox_dynamic_paced = cli.xbox_dynamic_paced;
    cfg.pc_min_mhz = cli.pc_min_mhz;
    cfg.pc_target_mhz = cli.pc_target_mhz;
    cfg.pc_execution = cli.pc_execution;
    cfg.pc_jit_threshold = cli.pc_jit_threshold;
    cfg.el1 = cfg.el1 && jsm::el1_system(cfg.kind) &&
              (cfg.kind != jsm::systems::DREAMCAST || el1::dreamcast_resident()) &&
              (cfg.kind != jsm::systems::XBOX360 || el1::x360_resident());
    cfg.parse_no_render = cli.parse_no_render;
    cfg.verify_shot = cli.verify_shot || cli.bench_from != 0;
    cfg.bench_from = cli.bench_from;
    cfg.rtc_epoch = cli.rtc_epoch;
    cfg.chd_mode = cli.chd_mode;
    cfg.session_disk = cli.session_disk;
    cfg.game_content = cli.game_content;
    cfg.jit_lockstep = cli.jit_lockstep;
#if DC_LOCKSTEP_DIAG
    cfg.dc_lockstep_null = cli.dc_lockstep_null;
    cfg.dc_lockstep_reference = cli.dc_lockstep_reference;
#endif
    cfg.lockstep_start = cli.lockstep_start;
    cfg.ss_test = cli.ss_test; cfg.ss_window = cli.ss_window;
    cfg.ss_savefile = cli.ss_savefile; cfg.ss_loadfile = cli.ss_loadfile;
    cfg.record_file = cli.record_file; cfg.replay_file = cli.replay_file;
    cfg.xbox_patches = cli.xbox_patches;
    cfg.input_real_time = cli.input_real_time;
    if (!cli.io_dir.empty()) cfg.io_dir = cli.io_dir;
    cfg.hdd_dir = cli.hdd_dir;
    cfg.share_dir = cli.share_dir;
    cfg.opt_rom = cli.opt_rom;

    if (cfg.out_prefix.empty()) {
        std::string dir, name, stem;
        split_path(cfg.rom_path, dir, name, stem);
        cfg.out_prefix = "/tmp/" + (cfg.core_name.empty() ? "rom" : cfg.core_name) + "_" + stem;
    }

    if (!cfg.replay_file.empty() && !expand_replay_into_cfg(cfg, cli.has_frames)) return 1;
    if (cfg.kind == jsm::systems::XBOX) {
        bool retired = retired_xbox_machine(cfg.rom_path);
        for (const auto &[slot, path] : cfg.resource_values) retired |= retired_xbox_machine(path);
        if (retired) {
            printf("Xbox .xmachine files are retired: use a .qcow2 hard disk (--new-machine X.qcow2 makes one)\n");
            return 1;
        }
    }

    return std::nullopt;
}
} // namespace headless
