#include "helpers/host_call.h"
#include "headless.h"
#if EMUSYNE_HAS_CORE(xbox360)
#include "system/xbox360/xbox360_bus.h"
#endif
#include "helpers/test_env.h"
#include "xbox360_game_content.h"
#include "xbox_game_content.h"
#include "helpers/xbe_patch.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include "stb_image_write.h"

namespace headless {
namespace {

static void fft_radix2(f32 *re, f32 *im, u32 N)
{
    for (u32 i = 1, j = 0; i < N; i++) {
        u32 bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (u32 len = 2; len <= N; len <<= 1) {
        f32 ang = -2.0f * 3.14159265358979f / static_cast<f32>(len);
        f32 wr = cosf(ang), wi = sinf(ang);
        for (u32 i = 0; i < N; i += len) {
            f32 cr = 1.0f, ci = 0.0f;
            for (u32 k = 0; k < len / 2; k++) {
                f32 ur = re[i + k], ui = im[i + k];
                f32 vr = re[i + k + len / 2] * cr - im[i + k + len / 2] * ci;
                f32 vi = re[i + k + len / 2] * ci + im[i + k + len / 2] * cr;
                re[i + k] = ur + vr; im[i + k] = ui + vi;
                re[i + k + len / 2] = ur - vr; im[i + k + len / 2] = ui - vi;
                f32 ncr = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = ncr;
            }
        }
    }
}

static bool audio_analyze(const std::vector<f32> &mono, u32 rate,
                          const char *png_path, f32 bands_out[8])
{
    for (i32 i = 0; i < 8; i++) bands_out[i] = 0.0f;
    if (mono.size() < 64) return false;
    constexpr u32 WIN = 512, BINS = WIN / 2;
    const u32 COLS = 384, ROWS = BINS;
    u32 span = mono.size() > WIN ? static_cast<u32>(mono.size()) - WIN : 1;
    std::vector<u8> img(static_cast<size_t>(COLS) * ROWS * 4, 0);
    std::vector<f32> re(WIN), im(WIN), col_mag(BINS);
    f64 band_acc[8] = {0}; u32 band_cnt = 0;
    for (u32 c = 0; c < COLS; c++) {
        u32 start = static_cast<u32>(static_cast<u64>(c) * span / COLS);
        for (u32 i = 0; i < WIN; i++) {
            f32 s = (start + i < mono.size()) ? mono[start + i] : 0.0f;
            f32 w = 0.5f - 0.5f * cosf(2.0f * 3.14159265358979f * i / (WIN - 1));
            re[i] = s * w; im[i] = 0.0f;
        }
        fft_radix2(re.data(), im.data(), WIN);
        for (u32 b = 0; b < BINS; b++) {
            f32 mag = sqrtf(re[b] * re[b] + im[b] * im[b]);
            col_mag[b] = mag;
            i32 band = static_cast<i32>(8.0f * logf(1.0f + static_cast<f32>(b)) / logf(1.0f + static_cast<f32>(BINS)));
            if (band > 7) band = 7;
            band_acc[band] += mag;
        }
        band_cnt++;
        for (u32 b = 0; b < BINS; b++) {
            f32 db = 20.0f * log10f(col_mag[b] + 1e-6f);
            f32 t = (db + 80.0f) / 80.0f; if (t < 0) t = 0; if (t > 1) t = 1;
            u8 r = static_cast<u8>(255 * (t < 0.5f ? 0 : (t - 0.5f) * 2));
            u8 g = static_cast<u8>(255 * (t < 0.5f ? t * 2 : 1));
            u8 bl = static_cast<u8>(255 * (t < 0.5f ? 1 - t * 2 : 0));
            size_t px = (static_cast<size_t>(ROWS - 1 - b) * COLS + c) * 4;
            img[px] = r; img[px + 1] = g; img[px + 2] = bl; img[px + 3] = 255;
        }
    }
    if (band_cnt) for (i32 i = 0; i < 8; i++) bands_out[i] = static_cast<f32>(band_acc[i] / band_cnt);
    if (png_path) stbi_write_png(png_path, static_cast<i32>(COLS), static_cast<i32>(ROWS), 4, img.data(), static_cast<i32>(COLS * 4));
    return true;
}
std::string frame_spec(const run_config &cfg, u64 frame)
{
    for (const touch_window &window : cfg.touches)
        if (frame >= window.start && frame <= window.end)
            return "touch " + std::to_string(window.x) + " " + std::to_string(window.y);
    for (const mouse_window &window : cfg.mouse_inputs)
        if (window.absolute && frame >= window.start && frame <= window.end)
            return window.absolute_valid ? "mouseabs " + std::to_string(window.absolute_x) + " " +
                    std::to_string(window.absolute_y) + " " + (window.absolute_down ? "1" : "0")
                                         : "mouseabs off";

    std::vector<std::string> held;
    for (auto &win : cfg.inputs) {
        if (frame < win.start || frame > win.end) continue;
        const std::string prefix = win.player ? "p" + std::to_string(win.player + 1) + ":" : "";
        held.push_back(prefix + (win.analog_raw >= 0 ? win.button + "=" + std::to_string(win.analog_raw)
                                                     : win.button));
    }
    auto join = [](const std::vector<std::string> &values) {
        if (values.empty()) return std::string{"-"};
        std::string result = values.front();
        for (size_t index = 1; index < values.size(); ++index) result += "," + values[index];
        return result;
    };
    const std::string controller = join(held);

    std::vector<std::string> keys;
    for (const keyboard_window &window : cfg.keyboard_inputs)
        if (frame >= window.start && frame <= window.end)
            keys.insert(keys.end(), window.keys.begin(), window.keys.end());

    i32 mouse_dx = 0;
    i32 mouse_dy = 0;
    u32 mouse_buttons = 0;
    for (const mouse_window &window : cfg.mouse_inputs)
        if (!window.absolute && frame >= window.start && frame <= window.end) {
            mouse_dx += window.dx;
            mouse_dy += window.dy;
            mouse_buttons |= window.buttons;
        }
    if (keys.empty() && !mouse_dx && !mouse_dy && !mouse_buttons) return controller;

    std::string buttons;
    if (mouse_buttons & 1) buttons += "l";
    if (mouse_buttons & 2) buttons += "r";
    if (mouse_buttons & 4) buttons += "m";
    const std::string mouse = mouse_dx || mouse_dy || mouse_buttons
        ? std::to_string(mouse_dx) + "," + std::to_string(mouse_dy) + "," + buttons
        : "-";
    return controller + "|" + join(keys) + "|" + mouse;
}

template<typename ResourceEventApplier>
static bool apply_replay_topology(jsm_system *system, emulation_session *devices, run_config &cfg, u64 frame,
    ResourceEventApplier &&apply_resource_event) {
    while (cfg.topology_event_index < cfg.topology_events.size()
           && cfg.topology_events[cfg.topology_event_index].first == frame) {
        const input_record_line &event =
                cfg.topology_events[cfg.topology_event_index].second;
        bool applied = false;
        const bool reset_event = system && devices && event.control_state &&
            input_record_chassis_event_has_semantic(*devices, event, {"chassis.reset"});
        if (event.kind == IRLK_resource_bind || event.kind == IRLK_resource_unbind) {
            applied = apply_resource_event(event);
        } else if (devices) {
            session_error error;
            applied = input_record_apply_hardware_event(*devices, event, error);
            if (!applied) printf("EINP2 hardware event failed: %s\n", error.message.c_str());
        }
        if (!applied) return false;
        if (reset_event) system->reset();
        cfg.topology_event_index++;
    }
    return true;
}

static i32 serve_shot_png(void *, void *request) noexcept {
    // Queued for the writer thread (headless.h write_png_later): the encode off the guest's thread.
    auto &r = *static_cast<shot_png_request *>(request);
    r.ok = r.width > 0 && r.height > 0 && write_png_later(r.path, static_cast<u32>(r.width), static_cast<u32>(r.height), r.rgba);
    return 0;
}

// ---- debug-view capture ----------------------------------------------------
// The GUI renders each core debug window (PS1 VRAM, GBA tiles/sprites/palette, ...) by calling the
// view's update_func into a pow2-square scratch buffer, then uploading the top-left WxH sub-rect to a
// texture. We drive that exact same update_func here, so ANY core's image view is capturable headlessly
// with no per-core code -- the core declares the view, we render and crop it to a PNG.

static u32 next_pow2(u32 v) { u32 p = 1; while (p < v) p <<= 1; return p; }

// Lowercase, replace non-alphanumerics with '_', so a label like "VRAM view" becomes "vram_view".
static std::string slugify(const char *s)
{
    std::string out;
    for (const char *p = s; *p; p++) out += isalnum(static_cast<u8>(*p)) ? static_cast<char>(tolower(static_cast<u8>(*p))) : '_';
    return out;
}

// Render every image-view whose label matches one of cfg.views (or all of them when "all"/"*"
// is given) to "<out_prefix>_<label-slug>_fNNNNN.png".
void save_debug_views(debugger_interface &dbgr, const run_config &cfg, u64 frame)
{
    for (auto &dview : dbgr.views) {
        if (dview.kind != dview_image) continue;
        image_view *iv = &dview.image;
        if (!iv->update_func.func || !iv->width || !iv->height) continue;

        bool want = false;
        for (auto &sel : cfg.views) {
            if (sel == "all" || sel == "*" || slugify(iv->label).find(slugify(sel.c_str())) != std::string::npos) {
                want = true; break;
            }
        }
        if (!want) continue;

        for (auto &vo : cfg.view_opts) {
            if (slugify(iv->label).find(slugify(vo.view.c_str())) == std::string::npos) continue;
            if (vo.idx < 0 || vo.idx >= static_cast<i32>(dview.options.size())) continue;
            debugger_widget &w = dview.options[static_cast<size_t>(vo.idx)];
            switch (w.kind) {
                case JSMD_checkbox: w.checkbox.value = static_cast<u32>(vo.value); break;
                case JSMD_radiogroup: w.radiogroup.value = static_cast<u32>(vo.value); break;
                case JSMD_combobox: w.combobox.value = static_cast<u32>(vo.value); break;
                default: break;
            }
        }

        const u32 W = iv->width, H = iv->height;
        const u32 szpo2 = next_pow2(std::max(W, H)); // the GUI's square texture stride
        if (!iv->img_buf[0].ptr) {
            iv->img_buf[0].allocate(static_cast<size_t>(szpo2) * szpo2 * 4);
            iv->img_buf[1].allocate(static_cast<size_t>(szpo2) * szpo2 * 4);
            memset(iv->img_buf[0].ptr, 0, static_cast<size_t>(szpo2) * szpo2 * 4);
            memset(iv->img_buf[1].ptr, 0, static_cast<size_t>(szpo2) * szpo2 * 4);
        }
        iv->update_func.func(&dbgr, &dview, iv->update_func.ptr, szpo2);
        const u32 *src = static_cast<const u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
        if (!src) continue;

        std::vector<u32> out(static_cast<size_t>(W) * H); // crop pow2-stride scratch down to real WxH
        for (u32 y = 0; y < H; y++) memcpy(&out[static_cast<size_t>(y) * W], src + static_cast<size_t>(y) * szpo2, static_cast<size_t>(W) * 4);

        char path[600];
        snprintf(path, sizeof(path), "%s_%s_f%05llu.png", cfg.out_prefix.c_str(),
                 slugify(iv->label).c_str(), static_cast<unsigned long long>(frame));
        if (write_png(path, W, H, out.data())) printf("  wrote %s\n", path);
        else printf("  FAILED to write %s\n", path);
    }
}

static bool unbind_headless_resource(machine_instance &machine, const run_config &cfg, std::string_view slot_id,
    config_apply_phase phase) {
    if (!machine.devices || !cfg.construction_request.mode) return false;
    resource_binding_target target;
    session_error error;
    if (!machine.devices->resolve_launch_resource(*cfg.construction_request.mode, {slot_id}, phase, target, error)) {
        printf("resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), error.message.c_str());
        return false;
    }
    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio) return false;

    switch (pio->kind) {
        case HID_CART_PORT:
            if (!pio->cartridge_port.unload_cart) return false;
            pio->cartridge_port.unload_cart(machine.system.get());
            break;
        case HID_DISC_DRIVE:
            if (!pio->disc_drive.remove_disc) return false;
            pio->disc_drive.remove_disc(machine.system.get());
            pio->disc_drive.media_present = false;
            break;
        case HID_AUDIO_CASSETTE:
            if (!pio->audio_cassette.remove_tape) return false;
            pio->audio_cassette.remove_tape(machine.system.get());
            break;
        default: return false;
    }
    if (!machine.devices->clear_resource_binding({slot_id}, error)) {
        printf("resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(), error.message.c_str());
        return false;
    }
    printf("unbound resource %.*s\n", static_cast<i32>(slot_id.size()), slot_id.data());
    return true;
}

} // namespace

namespace {
// The host calls a machine makes from its VM, by function (its place from run_game, for a symbol listing).
struct host_call_times {
    struct entry { u64 calls{}; std::chrono::steady_clock::duration time{}, worst{}; };
    std::mutex lock;
    std::unordered_map<uintptr_t, entry> by;
    void note(uintptr_t fn, std::chrono::steady_clock::duration took) {
        const std::lock_guard held(lock);
        entry &e = by[fn];
        ++e.calls;
        e.time += took;
        e.worst = std::max(e.worst, took);
    }
    ~host_call_times() {
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        for (const auto &[fn, e] : by)
            std::fprintf(stderr, "[host calls] run_game %+lld: %llu calls, %.1f ms, the worst %.1f\n",
                         static_cast<long long>(fn - reinterpret_cast<uintptr_t>(&run_game)), static_cast<unsigned long long>(e.calls), ms(e.time), ms(e.worst));
    }
};
}

i32 run_game(const run_config &input_config)
{
    // Every still queued (write_png_later) on disk before the run returns.
    struct flush_stills {
        ~flush_stills() { flush_png_writes(); }
    } stills_written;
    run_config cfg = input_config;
    if (!el1::allow_execution_mode(!cfg.el1)) return 1;
    if (el1::x86_machines_cannot_run() && (jsm::pc_system(cfg.kind) || cfg.kind == jsm::systems::XBOX)) {
        std::fprintf(stderr, "%s\n", el1::unavailable_reason);
        return 1;
    }
    if (cfg.el1 && cfg.jit_lockstep) {
        std::fprintf(stderr, "This execution path is not ported to EL1. Use an explicit "
                             "--legacy override; no legacy fallback was run.\n");
        return 1;
    }
    if (!cfg.record_file.empty() && cfg.rtc_epoch < 0)
        cfg.rtc_epoch = static_cast<i64>(std::time(nullptr));
    // An Xbox's calendar never set has no century: the kernel's clock came out in year 0.
    if (cfg.kind == jsm::systems::XBOX && cfg.rtc_epoch < 0)
        cfg.rtc_epoch = static_cast<i64>(std::time(nullptr));
    cfg.chd_mode = static_cast<CHD_LOAD_MODE>(
        run_option_value(cfg, "chd_mode", cfg.chd_mode));
    printf("== %s : %s ==\n", cfg.core_name.c_str(), cfg.rom_path.c_str());

    if (cfg.jit_lockstep) {
        if (!resolve_headless_construction(cfg)) return 1;
        if (cfg.kind == jsm::systems::DREAMCAST) return dc_lockstep(cfg);
#if EMUSYNE_HAS_CORE(pc)
        if (jsm::pc_system(cfg.kind)) return pc_lockstep(cfg);
#endif
        printf("--jit-lockstep supports Dreamcast and PC\n");
        return 1;
    }

    const bool el1_pc_memory = cfg.el1 && (jsm::pc_system(cfg.kind) || cfg.kind == jsm::XBOX);
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
    if (el1_pc_memory && !el1::prepare_pc_memory()) {
        std::fprintf(stderr, "[el1] cannot prepare the PC address layout\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
    if (cfg.el1 && cfg.kind == jsm::DREAMCAST && !el1::prepare_dc_memory()) {
        std::fprintf(stderr, "[el1] cannot prepare the Dreamcast address layout\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    if (cfg.el1 && cfg.kind == jsm::XBOX360 && !el1::prepare_x360_memory()) {
        std::fprintf(stderr, "[el1] cannot prepare the Xbox 360 address layout\n");
        return 1;
    }
#endif
    headless_machine_owner machine = construct_headless_machine(cfg);
    jsm_system *sys = machine.system(); // also calls describe_io()
    if (!sys) { printf("new_system failed\n"); return 1; }
#if EMUSYNE_HAS_CORE(xbox)
    // XBOX_CODE_LIST=file: the title's code list (X86::look_ahead), read before the machine runs and written back once it has.
    struct xbox_code_list {
        XBOX::core *board{};
        std::string path;
        ~xbox_code_list() {
            if (!board) return;
            const auto &a = board->cpu.ahead;
            std::fprintf(stderr, "[xbox] code list: %zu places given, %llu units made ahead in %.1f ms, %llu known, %zu left, %zu without their "
                                 "bytes, gone through again %u times; %zu made in play\n", a.given.size(), static_cast<unsigned long long>(a.made), static_cast<f64>(a.ns) / 1e6,
                         static_cast<unsigned long long>(a.known), a.list.size() - a.at, a.later.size(), a.passes, a.met.size());
            const std::vector<u8> bytes = board->code_list();
            if (bytes.empty()) return;
            if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(bytes.data(), 1, bytes.size(), f);
                std::fclose(f);
            }
        }
    } code_list;
    if (const char *path = test_env("XBOX_CODE_LIST"); path && *path && cfg.kind == jsm::XBOX) {
        code_list.board = static_cast<XBOX::core *>(sys);
        code_list.path = path;
        std::vector<u8> bytes;
        if (std::FILE *f = std::fopen(path, "rb")) {
            u8 part[4096];
            while (const size_t n = std::fread(part, 1, sizeof part, f)) bytes.insert(bytes.end(), part, part + n);
            std::fclose(f);
        }
        code_list.board->use_code_list(bytes.data(), bytes.size());
    }
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
    // Xenos's renderer: after the machine, so that it detaches before the machine goes.
    std::unique_ptr<xenos_host_renderer> xenos_live;
    // In process mode the machine's threads (its GPU's device turns among them) run until its own
    // teardown: stopped before the renderer detaches, as finish_el1 stops them at EL1.
    struct x360_threads_stop {
        jsm_system *sys;
        bool in_process;
        ~x360_threads_stop() {
            if (in_process) static_cast<XBOX360::core *>(sys)->stop_workers();
        }
    } x360_stop{sys, !cfg.el1 && cfg.kind == jsm::XBOX360};
#endif

    if (!cfg.recorded_devices.empty() && machine.cataloged && machine.cataloged->devices) {
        input_record_header topology;
        topology.devices = cfg.recorded_devices;
        topology.relationships = cfg.recorded_relationships;
        session_error error;
        if (!input_record_apply_hardware_topology(*machine.cataloged->devices, topology, error)) {
            printf("EINP2 initial topology failed: %s\n", error.message.c_str());
            return 1;
        }
    }

    audio_output_ring ring;
    u32 audio_rate = 44100;
    physical_io_device *achan = find_live_io(machine, HID_AUDIO_CHANNEL);
    ring.init(1 << 15, achan && cfg.audio_channels == 6 && achan->audio_channel.max_channels >= 6 &&
                           achan->audio_channel.layout == JSM_AUDIO_5_1 ? 6 : 2);
    if (achan) {
        achan->audio_channel.ring = &ring;
        if (achan->audio_channel.sample_rate) audio_rate = achan->audio_channel.sample_rate;
    }
    if (ring.channels != 2) printf("audio: %u channels a frame (5.1: L C R Ls Rs LFE)\n", ring.channels);
    if (sys->has.set_audio_ring) sys->set_audio_ring(&ring);
    sys->audio_rings_ready();
    std::unique_ptr<NET::router> network;
    if (NET::link *cable = sys->network_link()) {
        network = std::make_unique<NET::router>(*cable);
        if (!network->start()) network.reset();
    }

    // Debugger interface. The GUI always builds this (setup_debugger_interface) before reset,
    // regardless of whether any debug window is visible: the core stashes the interface pointer
    // and allocates its waveform / image / dbglog views. Build the same so the core's finish_frame
    // debug branch has live view caches to read from.
    debugger_interface dbgr;
    sys->setup_debugger_interface(dbgr);

    if (cfg.debug) { dbg_enable_trace(); printf("debug: ::dbg.do_debug=1\n"); }

    gdbstub gstub;
    if (cfg.gdb_port) {
        ::dbg.do_debug = true;
        if (!gstub.init(sys, &dbgr, cfg.gdb_port)) {
            printf("\n--gdb: the gdb stub did not start\n");
            return 1;
        }
        printf("\n[gdb] waiting for client to attach on port %d before frame 0...\n", cfg.gdb_port);
        while (!gstub.is_halted()) { gstub.poll(); usleep(1000); }
    }

    if (cfg.view_list) {
        printf("image views for this core (match --view by label substring):\n");
        for (auto &dview : dbgr.views) {
            if (dview.kind != dview_image || !dview.image.update_func.func) continue;
            printf("  \"%s\"  (%ux%u)  slug=%s\n", dview.image.label, dview.image.width,
                   dview.image.height, slugify(dview.image.label).c_str());
            for (size_t oi = 0; oi < dview.options.size(); oi++) {
                debugger_widget &w = dview.options[oi];
                if (w.kind == JSMD_checkbox)
                    printf("      opt[%zu] checkbox  \"%s\"  value=%u  (--view-opt: 0/1)\n", oi, w.checkbox.text, w.checkbox.value);
                else if (w.kind == JSMD_radiogroup) {
                    printf("      opt[%zu] radio     \"%s\"  value=%u  choices:", oi, w.radiogroup.title, w.radiogroup.value);
                    for (auto &b : w.radiogroup.buttons) printf(" %s=%u", b.checkbox.text, b.checkbox.value);
                    printf("\n");
                }
                else if (w.kind == JSMD_combobox) {
                    printf("      opt[%zu] combo     \"%s\"  value=%u  choices:", oi, w.combobox.title, w.combobox.value);
                    for (u32 ci = 0; ci < w.combobox.num_items; ci++) printf(" %s=%u", w.combobox.item_text[ci], w.combobox.item_value[ci]);
                    printf("\n");
                }
            }
        }
        return 0;
    }

#if EMUSYNE_HAS_CORE(xbox)
    // --xbox-patch: IPS or BPS files to default.xbe, offered for whatever game goes in; one made for another
    // release is left out with the reason. A name that says 16:9 makes the game's picture 16:9.
    if (cfg.kind == jsm::XBOX && !cfg.xbox_patches.empty()) {
        std::vector<XBOX::user_patch> patches;
        for (const std::string &file : cfg.xbox_patches) {
            std::ifstream in(file, std::ios::binary);
            XBOX::user_patch patch;
            patch.bytes.assign(std::istreambuf_iterator<char>(in), {});
            patch.name = std::filesystem::path(file).filename().string();
            patch.widescreen = xbe_patch::name_says_widescreen(patch.name);
            if (patch.bytes.empty()) {
                printf("--xbox-patch: cannot read %s\n", file.c_str());
                return 1;
            }
            patches.push_back(std::move(patch));
        }
        static_cast<XBOX::core *>(sys)->user_patches_for = [patches](u32, const std::string &) { return patches; };
    }
#endif

    // BIOS: per-system file list (most carts need none). Loaded from --bios <dir>.
    {
        std::vector<firmware_file_description> need = bios_files(cfg);
        if (need.empty()) {
            printf("no BIOS required for this core\n");
        } else if (cfg.bios_dir.empty()) {
            printf("core needs BIOS (%s%s) but no --bios was provided\n", std::string(need[0].filename).c_str(),
                need.size() > 1 ? ", ..." : "");
            return 1;
        } else {
            multi_file_set bios;
            for (const firmware_file_description &file : need) {
                const std::string filename(file.filename);
                const std::filesystem::path path = std::filesystem::path(cfg.bios_dir) / filename;
                if (!std::filesystem::is_regular_file(path)) {
                    printf("missing catalog firmware: %s\n", path.string().c_str());
                    return 1;
                }
                bios.add(filename.c_str(), cfg.bios_dir.c_str());
            }
            sys->load_BIOS(bios);
            printf("loaded BIOS from %s (%zu file%s)\n", cfg.bios_dir.c_str(), need.size(),
                need.size() == 1 ? "" : "s");
        }
    }

#if EMUSYNE_HAS_CORE(xbox)
    // The game content library onto the Xbox's disk before the machine opens it (xbox_game_content).
    if (cfg.kind == jsm::systems::XBOX && !cfg.game_content.empty()) {
        std::string disk;
        for (const auto &[slot, path] : cfg.resource_values)
            if (slot == "hard_disk") disk = path;
        if (disk.empty() && cfg.rom_path.ends_with(".qcow2")) disk = cfg.rom_path;
        std::vector<std::string> done;
        std::string error;
        if (cfg.session_disk) {
            printf("[game content] not brought onto the disk: --session-disk keeps it as it is\n");
        } else if (!xbox_game_content::sync_disk(disk, cfg.game_content, done, error)) {
            printf("[game content] the disk could not be brought in line: %s\n", error.c_str());
            return 1;
        } else {
            for (const std::string &line : done) printf("[game content] %s\n", line.c_str());
            if (done.empty()) printf("[game content] the disk already holds the library's content (or it has none)\n");
        }
    }
#endif

    // The same for an Xbox 360's drive (xbox360_game_content). A title in a package goes on the drive with no library too:
    // the console starts it from there. With --session-disk as well: what the run itself writes is what is not kept.
    if (cfg.kind == jsm::systems::XBOX360) {
        std::string drive, disc;
        for (const auto &[slot, path] : cfg.resource_values) {
            if (slot == "hard_disk") drive = path;
            if (slot == "disc") disc = path;
        }
        xbox360_game_content::title_package title;
        const bool packaged = xbox360_game_content::read_title_package(disc, title);
        std::vector<std::string> done;
        std::string error;
        if ((packaged || !cfg.game_content.empty()) &&
            !xbox360_game_content::sync_for_disc(drive, disc, cfg.game_content, done, error)) {
            printf("[game content] the drive could not be brought in line: %s\n", error.c_str());
            return 1;
        }
        for (const std::string &line : done) printf("[game content] %s\n", line.c_str());
        if (done.empty() && !cfg.game_content.empty())
            printf("[game content] the drive already holds the game's content (or the library has none)\n");
    }

    std::vector<std::unique_ptr<multi_file_set>> resource_backings;
    for (const auto &binding : cfg.resource_values) {
        const resource_description *resource = launch_resource_description(cfg, binding.first);
        if (!resource) {
            printf("unknown resource slot %s\n", binding.first.c_str());
            return 1;
        }
        if (!bind_headless_resource(*machine.cataloged, cfg, binding.first, binding.second, CAP_power_on,
                resource_backings))
            return 1;
    }

    const bool has_primary_media = !cfg.rom_path.empty() && cfg.rom_path != "-";
    chd_async_owner primary_async;
    if (has_primary_media) {
        const resource_reference_description *reference = launch_resource_for_path(cfg, cfg.rom_path);
        const resource_description *resource = reference ? launch_resource_description(cfg, reference->id.value)
                                                         : nullptr;
        if (!reference || !resource) {
            printf("no unambiguous catalog launch resource accepts %s\n", cfg.rom_path.c_str());
            return 1;
        }
        const auto duplicate = std::find_if(cfg.resource_values.begin(), cfg.resource_values.end(),
            [&](const auto &binding) { return binding.first == reference->id.value; });
        if (duplicate != cfg.resource_values.end()) {
            printf("resource %.*s was supplied both positionally and with --resource\n",
                static_cast<i32>(reference->id.value.size()), reference->id.value.data());
            return 1;
        }
        if (!bind_headless_resource(*machine.cataloged, cfg, reference->id.value, cfg.rom_path, CAP_power_on,
                resource_backings, &primary_async))
            return 1;
    }

    apply_live_rtc_epoch(machine, cfg.rtc_epoch);

    headless_store_tracker store_tracker{
        .rom_stem = headless_game_stem(cfg),
    };
    reconcile_headless_stores(machine, cfg, store_tracker);

#if EMUSYNE_HAS_CORE(pc)
    if (!cfg.opt_rom.empty() && sys->has.shared_folder) {
        FILE *f = fopen(cfg.opt_rom.c_str(), "rb");
        if (f) {
            auto *pc = static_cast<PC::core *>(sys);
            pc->opt_rom_size = static_cast<u32>(fread(pc->opt_rom, 1, sizeof pc->opt_rom, f));
            fclose(f);
            printf("\n[pc] adapter ROM at C800: %s (%u bytes)\n", cfg.opt_rom.c_str(), pc->opt_rom_size);
        } else printf("\n[pc] could not open adapter ROM %s\n", cfg.opt_rom.c_str());
    }
#endif

    static host_fs_dir g_share;
    if (!cfg.share_dir.empty()) {
        if (sys->has.shared_folder) {
            g_share.root = cfg.share_dir;
            g_share.read_only = false;
            host_fs iface = g_share.iface();
            sys->set_shared_fs(&iface);
            printf("\n[pc] sharing '%s' with the guest\n", cfg.share_dir.c_str());
        } else printf("\n--share: this core does not support shared folders\n");
    }

    if (!cfg.hdd_dir.empty()) {
#if EMUSYNE_HAS_CORE(pc)
        if (jsm::pc_system(cfg.kind)) static_cast<PC::core *>(sys)->attach_hdd_dir(cfg.hdd_dir.c_str());
        else
#endif
        printf("\n--hdd-dir is only supported by the PC cores\n");
    }

    // Every --option is this run's alone: the machine keeps nothing of it for later runs (the Xbox's EEPROM in its
    // disk's .nvram).
    for (const auto &entry : cfg.options) sys->option_for_launch(entry.first.c_str(), entry.second);
    for (jsm_core_option &option : sys->options) {
        const bool timing_option = (cfg.kind == jsm::XBOX && !std::strcmp(option.key, "xbox_timing")) ||
                                   (jsm::pc_system(cfg.kind) && !std::strcmp(option.key, "pc_timing"));
        if (timing_option && std::none_of(cfg.options.begin(), cfg.options.end(),
                                          [&](const auto &entry) { return entry.first == option.key; }))
            continue;
        option.value = run_option_value(cfg, option.key, option.value);
        if (option.consumer == COC_core && option.kind != jsm_core_option::OPTION_BUTTON)
            sys->option_changed(option.key, option.value);
    }
    for (auto &entry : cfg.options) {
        if (!run_option_description(cfg.kind, entry.first))
            sys->option_changed(entry.first.c_str(), entry.second);
        printf("option %s = %d\n", entry.first.c_str(), entry.second);
    }

    for (const auto &attachment : cfg.attachments) {
        if (!machine.cataloged || !machine.cataloged->devices) break;
        session_error attach_error;
        if (!set_headless_port_device(*machine.cataloged->devices, machine.cataloged->root_device_id,
                                      attachment.first, attachment.second, attach_error)) {
            printf("--attach %s=%s failed: %s\n", attachment.first.c_str(),
                   attachment.second.c_str(), attach_error.message.c_str());
            return 1;
        }
        printf("[attach] %s <- %s\n", attachment.first.c_str(), attachment.second.c_str());
    }

    session_error power_error;
    if (!machine.cataloged->devices->power_on(power_error)) {
        printf("cannot power on machine: %s\n", power_error.message.c_str());
        return 1;
    }
    [[maybe_unused]] const auto choose_execution = [&](auto &cpu) {
        auto options = cpu.execution_configuration();
        if (!cfg.pc_execution.empty()) {
            options.native = cfg.pc_execution != "ci";
            options.asynchronous = cfg.pc_execution == "jit-async" || cfg.pc_execution == "jit-tiered";
            options.tiered_compilation = cfg.pc_execution == "jit-tiered";
            if (options.tiered_compilation) options.hot_threshold = 64;
            if (cfg.pc_execution == "jit-copied") {
                options.asynchronous = true;
                options.hot_threshold = UINT32_MAX;
                options.tiered_compilation = true;
                options.mir_upgrades = false;
                options.baseline_threshold = 1;
            }
        }
        if (cfg.pc_jit_threshold) options.hot_threshold = *cfg.pc_jit_threshold;
        cpu.configure_execution(options);
    };
    const bool choose = !cfg.pc_execution.empty() || cfg.pc_jit_threshold.has_value();
#if EMUSYNE_HAS_CORE(pc)
    if (jsm::pc_system(cfg.kind) && choose)
        static_cast<PC::core *>(sys)->cpu.visit(choose_execution);
#endif
#if EMUSYNE_HAS_CORE(xbox)
    if (cfg.kind == jsm::XBOX && choose) choose_execution(static_cast<XBOX::core *>(sys)->cpu);
    if (cfg.kind == jsm::XBOX && (cfg.el1 || !::el1::default_resident()) &&
        !static_cast<XBOX::core *>(sys)->install_aperture()) {
        fprintf(stderr, "[%s] could not install the Xbox aperture\n", cfg.el1 ? "el1" : "xbox");
        return 1;
    }
#if defined(EMUSYNE_HAS_PROCESS_HOST)
    if (!cfg.el1 && cfg.kind == jsm::XBOX && !process_host::install_xbox_dynamic(static_cast<XBOX::core *>(sys))) {
        if (static_cast<XBOX::core *>(sys)->dynamic.enabled) {
            fprintf(stderr, "[xbox] could not install Xbox dynamic timing\n");
            return 1;
        }
        fprintf(stderr, "[xbox] dynamic timing is unavailable here; the Xbox keeps the fixed clock\n");
    }
#endif
#endif
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
    if (el1_pc_memory && !el1::install_pc_memory()) {
        fprintf(stderr, "[el1] could not install current PC resident mappings\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(pc)
    if (cfg.el1 && jsm::pc_system(cfg.kind)) {
        auto &pc = *static_cast<PC::core *>(sys);
        pc.media_inserted = [](PC::core &machine) {
            if (!el1::register_pc_media(machine))
                fprintf(stderr, "[el1] could not register the inserted PC media\n");
        };
        if (!el1::register_pc_media(pc)) {
            fprintf(stderr, "[el1] could not register the PC media\n");
            return 1;
        }
    }
    if (cfg.el1 && jsm::pc_system(cfg.kind) && !el1::install_pc_dynamic(static_cast<PC::core *>(sys)) &&
        static_cast<PC::core *>(sys)->clock.dynamic) {
        fprintf(stderr, "[el1] could not install PC dynamic timing\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(xbox)
    if (cfg.el1 && cfg.kind == jsm::XBOX) {
        auto &xbox = *static_cast<XBOX::core *>(sys);
        xbox.media_inserted = [](XBOX::core &machine) {
            if (!el1::register_xbox_media(machine))
                fprintf(stderr, "[el1] could not register the inserted Xbox media\n");
        };
        if (!el1::register_xbox_media(xbox)) {
            fprintf(stderr, "[el1] could not register the Xbox media\n");
            return 1;
        }
    }
    if (cfg.el1 && cfg.kind == jsm::XBOX && !el1::install_xbox_dynamic(static_cast<XBOX::core *>(sys))) {
        if (static_cast<XBOX::core *>(sys)->dynamic.enabled) {
            fprintf(stderr, "[el1] could not install Xbox dynamic timing\n");
            return 1;
        }
        fprintf(stderr, "[el1] dynamic timing is unavailable here; the Xbox keeps the fixed clock\n");
    }
#endif
#if defined(__APPLE__) // the vCPU sampler is the macOS host's
    if (cfg.el1) g_vcpu_sampling = &el1::vcpu_sampling;
#endif
    if (cfg.el1 && !el1::set_host_service(el1::host_service::shot_png,
                                          {nullptr, sizeof(shot_png_request), &serve_shot_png}))
        fprintf(stderr, "[el1] could not install the shot service\n");
    if (cfg.el1 && !el1::set_host_service(el1::host_service::host_call,
            {nullptr, sizeof(el1::host_call_request), +[](void *, void *request) noexcept {
                const auto &call = *static_cast<el1::host_call_request *>(request);
                // EMUSYNE_HOST_CALLS=1: each function's calls and their time, told as the program ends.
                static const bool counted = test_env("EMUSYNE_HOST_CALLS") != nullptr;
                if (!counted) return call.fn(call.context);
                static host_call_times times;
                const auto from = std::chrono::steady_clock::now();
                const int answer = call.fn(call.context);
                times.note(reinterpret_cast<uintptr_t>(call.fn), std::chrono::steady_clock::now() - from);
                return answer;
            }}))
        fprintf(stderr, "[el1] could not install the host-call service\n");
#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
    if (el1_pc_memory &&
        !el1::set_host_service(el1::host_service::nvxx_flush,
                               {nullptr, NVxx_host_renderer::request_bytes, &NVxx_host_renderer::serve}))
        fprintf(stderr, "[el1] could not install the NVxx renderer service\n");
#if EMUSYNE_HAS_CORE(xbox)
    if (cfg.kind == jsm::XBOX && !cfg.no_render) {
        auto &xbox = *static_cast<XBOX::core *>(sys);
        const i32 honest = run_option_value(cfg, "honest_fences", -1);
        if (honest >= 0) xbox.forced_fences = honest ? 1 : 2;
        g_gf3_live.precise_math = run_option_value(cfg, "rendering", 0) != 0; // Accurate
        g_gf3_live.exact_edges = g_gf3_live.precise_math || XBOX::quirks_of(xbox.disc_title).exact_edges;
        g_gf3_live.gpu_vertex_copies = run_option_value(cfg, "gpu_vertex_copies", 0) != 0;
        const int tiny = run_option_value(cfg, "tiny_blur_targets", 1);
        g_gf3_live.tiny_shrunk.store(tiny == 3, std::memory_order_relaxed);
        g_gf3_live.tiny_draw_both.store(tiny == 2, std::memory_order_relaxed);
        // The game's shader pack folder, which the GUI keeps under its settings folder.
        if (const char *pack = test_env("NVXX_SHADER_PACK"); pack && *pack) xbox.gpu.host.shader_pack_folder = pack;
        g_gf3_live.attach(xbox.gpu, !cfg.el1 ? nullptr : +[](void *request) {
            el1::call_host_service(el1::host_service::nvxx_flush, request);
        }, honest >= 0 ? honest != 0 : xbox.honest_fences);
        g_gf3_live.wait_pipelines();
    }
    if (cfg.kind == jsm::XBOX && !cfg.no_render)
        static_cast<XBOX::core *>(sys)->exact_frame_output = run_option_value(cfg, "exact_frames", 1) != 0;
    if (cfg.kind == jsm::XBOX)
        static_cast<XBOX::core *>(sys)->frame_limit.store(
            run_option_value(cfg, "frame_limit_from", 0) > 0 ? -1 : run_option_value(cfg, "frame_limit", 0));
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    if (cfg.kind == jsm::XBOX360) static_cast<XBOX360::core *>(sys)->frame_limit.store(run_option_value(cfg, "frame_limit", 0));
#endif
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
    if (cfg.el1 && cfg.kind == jsm::DREAMCAST && !el1::install_dc_memory(*static_cast<DREAMCAST::core *>(sys))) {
        fprintf(stderr, "[el1] could not install the Dreamcast resident backend\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    if (cfg.el1 && cfg.kind == jsm::XBOX360 && !el1::install_x360_memory(*sys)) {
        fprintf(stderr, "[el1] could not install the Xbox 360 resident backend\n");
        return 1;
    }
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    // The machine's own host calls (helpers/host_call.h: its profiler's thread).
    if (cfg.el1 && cfg.kind == jsm::XBOX360)
        g_host_call = +[](int (*fn)(void *), void *context) {
            el1::host_call_request request{fn, context};
            el1::call_host_service(el1::host_service::host_call, &request);
        };
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
    if (cfg.kind == jsm::XBOX360 && !cfg.no_render) {
        static_cast<XBOX360::core *>(sys)->xenos_gpu.cp.shader_pack_folder = headless_x360_shader_pack(cfg);
        xenos_live = std::make_unique<xenos_host_renderer>();
        xenos_live->attach(static_cast<XBOX360::core *>(sys)->xenos_gpu.cp, !cfg.el1 ? nullptr : +[](int (*fn)(void *), void *context) {
            el1::host_call_request request{fn, context};
            el1::call_host_service(el1::host_service::host_call, &request);
        });
    }
#endif
#if EMUSYNE_HAS_CORE(xbox360)
    if (cfg.kind == jsm::XBOX360) {
#if defined(JSM_VULKAN)
        const bool renderer = xenos_live != nullptr;
#else
        constexpr bool renderer = false;
#endif
        if (!renderer) std::fprintf(stderr, "[xbox360] no renderer (--no-render, or a build without Vulkan): the kernel's EDRAM check "
                                            "fails without one, and it halts at its error screen, E 74\n");
    }
#endif

    if (cfg.testbench) {
        for (u64 frame = 0; frame < cfg.test_warmup_frames; ++frame)
            sys->finish_frame();
        if (!sys->prepare_testbench()) {
            printf("\ntestbench mode is unsupported or the loaded program has no runnable entry\n");
            return 3;
        }
        constexpr u32 quantum = 10'000;
        u64 elapsed = 0;
        while (elapsed < cfg.test_cycles) {
            const u32 step = static_cast<u32>(std::min<u64>(quantum, cfg.test_cycles - elapsed));
            sys->step_master(step);
            elapsed += step;
            u8 result = 0;
            if (sys->get_testbench_result(result)) {
                printf("\nTESTBENCH %s code=%02X cycles=%llu\n",
                       result == 0 ? "PASS" : "FAIL", result,
                       static_cast<unsigned long long>(elapsed));
                return result == 0 ? 0 : 1;
            }
        }
        printf("\nTESTBENCH TIMEOUT cycles=%llu\n", static_cast<unsigned long long>(elapsed));
        return 2;
    }

    physical_io_device *pad = nullptr;
    std::vector<physical_io_device *> pads;
    std::vector<physical_io_device *> disps;
    std::vector<physical_io_device *> keyboards;
    std::vector<physical_io_device *> mice;
    std::vector<physical_io_device *> touchscreens;
    auto refresh_live_devices = [&]() {
        pad = nullptr;
        pads.clear();
        disps.clear();
        keyboards.clear();
        mice.clear();
        touchscreens.clear();
        g_gun_pio = nullptr;
        for (physical_io_device *pio : live_pios(machine)) {
            if (pio->kind == HID_CONTROLLER) {
                if (!pad) pad = pio;
                pads.push_back(pio);
            }
            if (pio->kind == HID_LIGHTGUN && pio->connected) g_gun_pio = pio;
            if (pio->kind == HID_KEYBOARD) keyboards.push_back(pio);
            if (pio->kind == HID_MOUSE) mice.push_back(pio);
            if (pio->kind == HID_TOUCHSCREEN) touchscreens.push_back(pio);
            if (pio->kind == HID_DISPLAY && !pio->display.auxiliary) disps.push_back(pio);
        }
    };
    refresh_live_devices();
    if (!cfg.attachments.empty() && getenv("JOC_KBD_DEBUG")) {
        printf("[attach-probe] keyboards=%zu", keyboards.size());
        for (auto *k : keyboards)
            printf(" {connected=%d enabled=%d num_keys=%u}", static_cast<i32>(k->connected), static_cast<i32>(k->enabled),
                   k->keyboard.num_keys);
        printf("\n");
    }
    if (disps.empty()) { printf("no display device\n"); return 1; }

    u32 w = 256, h = 256;
    std::vector<u8> rgba(static_cast<size_t>(MAX_DIM) * MAX_DIM * 4); // 16 MiB scratch, fits any core's framebuffer

    emulation_session *live_devices = machine.cataloged->devices.get();
    auto apply_topology_now = [&](u64 frame) {
        const size_t before = cfg.topology_event_index;
        const auto apply_resource_event = [&](const input_record_line &event) {
            if (event.kind == IRLK_resource_unbind)
                return unbind_headless_resource(*machine.cataloged, cfg, event.resource_slot_id, CAP_runtime);
            if (event.resource_phase != CAP_runtime) {
                printf("EINP2 runtime resource bind "
                       "has non-runtime phase\n");
                return false;
            }
            std::filesystem::path backing(event.resource_backing_path);
            if (backing.is_relative()) backing = std::filesystem::path(cfg.replay_file).parent_path() / backing;
            return bind_headless_resource(*machine.cataloged, cfg, event.resource_slot_id,
                backing.lexically_normal().string(), CAP_runtime, resource_backings);
        };
        bool media_changed = false;
        while (cfg.media_event_index < cfg.media_events.size() &&
               cfg.media_events[cfg.media_event_index].frame <= frame) {
            const auto &event = cfg.media_events[cfg.media_event_index++];
            if (!event.path.empty()) {
                if (!bind_headless_resource(*machine.cataloged, cfg, event.slot, event.path, CAP_runtime,
                        resource_backings)) return false;
                media_changed = true;
                continue;
            }
            resource_binding_target target;
            session_error error;
            if (!machine.cataloged->devices || !cfg.construction_request.mode ||
                !machine.cataloged->devices->resolve_launch_resource(*cfg.construction_request.mode,
                    {event.slot}, CAP_runtime, target, error)) {
                printf("--drive %s: %s\n", event.slot.c_str(), error.message.c_str());
                return false;
            }
            auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
            const bool open = event.action == "open";
            auto *move = pio && pio->kind == HID_DISC_DRIVE
                ? (open ? pio->disc_drive.open_drive : pio->disc_drive.close_drive) : nullptr;
            if (!move) {
                printf("--drive %s: no tray to %s\n", event.slot.c_str(), event.action.c_str());
                return false;
            }
            move(sys);
            pio->disc_drive.door_open = open;
            printf("frame %llu: %s tray %s\n", static_cast<unsigned long long>(frame), event.slot.c_str(),
                open ? "opened" : "closed");
        }
        if (!apply_replay_topology(sys, live_devices, cfg, frame, apply_resource_event)) return false;
        if (media_changed || before != cfg.topology_event_index) {
            reconcile_headless_stores(machine, cfg, store_tracker);
            refresh_live_devices();
            if (disps.empty()) {
                printf("topology event removed every display\n");
                return false;
            }
        }
        return true;
    };
    auto apply_topology = [&](u64 frame) {
        const bool due = (cfg.media_event_index < cfg.media_events.size() &&
                          cfg.media_events[cfg.media_event_index].frame <= frame) ||
                         (cfg.topology_event_index < cfg.topology_events.size() &&
                          cfg.topology_events[cfg.topology_event_index].first == frame);
        if (!due || !cfg.el1) return apply_topology_now(frame);
        struct pending { decltype(apply_topology_now) *apply; u64 frame; } call{&apply_topology_now, frame};
        el1::host_call_request request{+[](void *context) {
            const auto &call = *static_cast<pending *>(context);
            return (*call.apply)(call.frame) ? 0 : 1;
        }, &call};
        const i32 rc = el1::call_host_service(el1::host_service::host_call, &request);
        return rc == -1 ? apply_topology_now(frame) : rc == 0;
    };
    const auto apply_frame_inputs = [&](u64 frame) {
        apply_inputs(pads, cfg, frame);
        apply_aux_inputs(keyboards, mice, touchscreens, cfg, frame);
    };
    if (cfg.interactive) {
        const i32 rc = run_interactive(cfg, *machine.cataloged, sys, live_devices, pad, disps, ring, rgba);
        if (cfg.el1) {
#if EMUSYNE_HAS_CORE(xbox360)
            // The 360's CPU workers leave the VM (from inside it), and their threads are joined, before it closes: left to
            // the machine's teardown, the wait for them slept in a WFI outside the VM (SIGILL).
            if (cfg.kind == jsm::XBOX360) {
                el1::enter([](void *) -> int {
                    el1::leave_x360_workers();
                    return 0;
                }, nullptr);
                el1::stop_x360_workers();
            }
#endif
            const bool ok = el1::shutdown();
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
            if (el1_pc_memory) el1::remove_pc_memory();
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
            if (cfg.kind == jsm::DREAMCAST) el1::remove_dc_memory();
#endif
#if EMUSYNE_HAS_CORE(xbox360)
            if (cfg.kind == jsm::XBOX360) el1::remove_x360_memory();
#endif
            if (!ok) return 1;
        }
        return rc;
    }

    const auto run_tool = [&](const std::function<i32()> &tool) -> i32 {
        if (!sys->has.save_state) {
            printf("SSTEST: %s has no save states\n", cfg.core_name.c_str());
            return 1;
        }
        if (!cfg.el1) return tool();
        auto tramp = [](void *p) -> i32 { return (*static_cast<const std::function<i32()> *>(p))(); };
        i32 rc = el1::enter(tramp, const_cast<void *>(static_cast<const void *>(&tool)));
        const bool stopped = el1::shutdown();
#if EMUSYNE_HAS_CORE(pc)
        if (jsm::pc_system(cfg.kind)) el1::remove_pc_memory();
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
        if (cfg.kind == jsm::DREAMCAST) el1::remove_dc_memory();
#endif
#if EMUSYNE_HAS_CORE(xbox360)
        if (cfg.kind == jsm::XBOX360) el1::remove_x360_memory();
#endif
        if (rc < 0) { printf("[el1] guest run failed\n"); rc = 1; }
        return stopped ? rc : 1;
    };
    if (!cfg.ss_savefile.empty()) return run_tool([&]() -> i32 {
        for (u64 f = 0; f < cfg.frames; f++) {
            u64 vf = f;
            if (!apply_topology(vf)) return 1;
            apply_frame_inputs(vf);
            apply_replay_rtc(sys, cfg, vf);
            sys->finish_frame();
            ring.drain();
        }
        framevars fv; sys->get_framevars(fv);
        serialized_state s; machine.cataloged->save_state(s);
        FILE *f = fopen(cfg.ss_savefile.c_str(), "wb");
        if (!f) { printf("SSFILE: cannot open %s\n", cfg.ss_savefile.c_str()); return 1; }
        s.write_to_file(f); fclose(f);
        printf("SSFILE: saved frame %llu master_cycle=%llu sections=%zu -> %s\n",
               static_cast<unsigned long long>(cfg.frames), static_cast<unsigned long long>(fv.master_cycle), s.sections.size(), cfg.ss_savefile.c_str());
        return 0;
    });
    if (!cfg.ss_loadfile.empty()) return run_tool([&]() -> i32 {
        for (u64 f = 0; f < cfg.frames; f++) {
            u64 vf = f;
            if (!apply_topology(vf)) return 1;
            apply_frame_inputs(vf);
            apply_replay_rtc(sys, cfg, vf);
            sys->finish_frame();
            ring.drain();
        }
        serialized_state Sb; machine.cataloged->save_state(Sb);

        FILE *f = fopen(cfg.ss_loadfile.c_str(), "rb");
        if (!f) { printf("SSFILE: cannot open %s\n", cfg.ss_loadfile.c_str()); return 1; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        serialized_state S1; [[maybe_unused]] i32 rr = S1.read_from_file(f, static_cast<size_t>(sz)); fclose(f);
        deserialize_ret ret; memset(&ret, 0, sizeof(ret));
        machine.cataloged->load_state(S1, ret);
        printf("SSFILE: load_state OK (success=%d) -- no pointer crash on cross-process load\n", ret.success);
        serialized_state Sc; machine.cataloged->save_state(Sc);

        u32 dirty = 0;
        for (auto &a : S1.sections) {
            const serialized_state_section *pb = nullptr, *pc = nullptr;
            for (auto &c : Sb.sections) if (c.kind == a.kind) { pb = &c; break; }
            for (auto &c : Sc.sections) if (c.kind == a.kind) { pc = &c; break; }
            if (!pb || !pc || a.sz != pb->sz || a.sz != pc->sz) { printf("  section '%s' (kind %u): size/missing mismatch\n", a.friendly_name, a.kind); dirty++; continue; }
            u64 vol = 0, gen = 0; long gfirst = -1;
            for (u64 i = 0; i < a.sz; i++) {
                bool maskv = S1.buf[a.offset + i] != Sb.buf[pb->offset + i];
                bool realc = S1.buf[a.offset + i] != Sc.buf[pc->offset + i];
                if (maskv) vol++;
                if (realc && !maskv) { gen++; if (gfirst < 0) gfirst = static_cast<long>(i); }
            }
            printf("  section '%s' (kind %u): volatile=%llu  GENUINE-unrestored=%llu%s%s\n",
                   a.friendly_name, a.kind, static_cast<unsigned long long>(vol), static_cast<unsigned long long>(gen),
                   gen ? "  <-- BUG" : "", gen ? "" : "");
            if (gen) { printf("      first genuine diff @ section offset +%ld\n", gfirst); dirty++; }
        }
        printf("SSFILE: %u section(s) with genuine un-restored state\n", dirty);
        for (u64 f2 = 0; f2 < cfg.ss_window; f2++) {
            u64 vf = cfg.frames + f2;
            if (!apply_topology(vf)) return 1;
            apply_frame_inputs(vf);
            apply_replay_rtc(sys, cfg, vf);
            sys->finish_frame();
            ring.drain();
        }
        save_shot(sys, disps, cfg, cfg.frames + cfg.ss_window - 1, rgba.data(), w, h);
        return 0;
    });

    if (cfg.ss_test) return run_tool([&]() -> i32 {
        u32 W = 0, H = 0;
        auto present_fb = [&](u32 &Wo, u32 &Ho) {
            u32 Wl = 0, yy = 0;
            for (auto *d : disps) {
                u32 dw = 0, dh = 0; present_dims(d, cfg.kind, dw, dh);
                if (Wl == 0) Wl = dw;
                u32 oc = 0, orr = 0; bool uv = false;
                jsm_present(sys, cfg.kind, *d, rgba.data() + static_cast<size_t>(yy) * Wl * 4, 0, 0, Wl, dh, nullptr, oc, orr, uv);
                yy += dh;
            }
            Wo = Wl; Ho = yy;
        };
        bool topology_ok = true;
        auto step = [&](u64 abs_frame) {
            u64 vf = abs_frame;
            if (!apply_topology(vf)) {
                topology_ok = false;
                return;
            }
            apply_frame_inputs(vf);
            apply_replay_rtc(sys, cfg, vf);
            sys->finish_frame();
            ring.drain();
        };

        for (u64 f = 0; f < cfg.frames; f++) step(f);
        if (!topology_ok) return 1;
        framevars fv_save; sys->get_framevars(fv_save);
        serialized_state s; machine.cataloged->save_state(s);
        FILE *tf = tmpfile(); s.write_to_file(tf); long sz = ftell(tf);
        printf("SSTEST: saved at frame %llu (master_cycle=%llu) state=%ld bytes\n",
               static_cast<unsigned long long>(cfg.frames), static_cast<unsigned long long>(fv_save.master_cycle), sz);

        std::vector<u32> A(cfg.ss_window);
        std::vector<std::vector<u8>> fbA(cfg.ss_window);
        for (u64 f = 0; f < cfg.ss_window; f++) {
            step(cfg.frames + f); present_fb(W, H);
            size_t bytes = static_cast<size_t>(W) * H * 4;
            A[f] = crc32_buf(rgba.data(), bytes);
            fbA[f].assign(rgba.data(), rgba.data() + bytes);
        }
        if (!topology_ok) return 1;
        framevars fvA; sys->get_framevars(fvA);

        rewind(tf); serialized_state s2; [[maybe_unused]] i32 rr = s2.read_from_file(tf, static_cast<size_t>(sz));
        if (getenv("SS_RESET")) sys->reset();
        deserialize_ret ret; memset(&ret, 0, sizeof(ret)); machine.cataloged->load_state(s2, ret);

        { serialized_state s3; machine.cataloged->save_state(s3);
          for (auto &a : s.sections) {
              const serialized_state_section *b = nullptr;
              for (auto &c : s3.sections) if (c.kind == a.kind) { b = &c; break; }
              if (!b || a.sz != b->sz) { printf("SSTEST[state]: section '%s' (kind %u) missing/size-changed\n", a.friendly_name, a.kind); continue; }
              u64 nd = 0; long first = -1;
              for (u64 i = 0; i < a.sz; i++) if (s.buf[a.offset + i] != s3.buf[b->offset + i]) { nd++; if (first < 0) first = static_cast<long>(i); }
              if (nd) printf("SSTEST[state]: section '%s' (kind %u): %llu/%llu bytes differ after load (first @ +%ld)\n",
                             a.friendly_name, a.kind, static_cast<unsigned long long>(nd), static_cast<unsigned long long>(a.sz), first);
          } }

        std::vector<u32> B(cfg.ss_window);
        std::string pat(cfg.ss_window, '.');
        u64 firstdiff = static_cast<u64>(-1), ndiff = 0, lastdiff = 0, fd_px = 0; u32 fd_tot = 0, fd_y0 = 0, fd_y1 = 0, fd_x0 = 0, fd_x1 = 0;
        for (u64 f = 0; f < cfg.ss_window; f++) {
            step(cfg.frames + f); u32 Wb = 0, Hb = 0; present_fb(Wb, Hb);
            size_t bytes = static_cast<size_t>(Wb) * Hb * 4;
            B[f] = crc32_buf(rgba.data(), bytes);
            if (A[f] == B[f] || fbA[f].size() != bytes) continue;
            pat[f] = 'X'; ndiff++; lastdiff = f;
            if (firstdiff != static_cast<u64>(-1)) continue;
            firstdiff = f;
            const u8 *pa = fbA[f].data(); const u8 *pb = rgba.data();
            u32 y0 = Hb, y1 = 0, x0 = Wb, x1 = 0; u64 nd = 0;
            for (u32 y = 0; y < Hb; y++) for (u32 x = 0; x < Wb; x++) {
                size_t o = (static_cast<size_t>(y) * Wb + x) * 4;
                if (pa[o] != pb[o] || pa[o + 1] != pb[o + 1] || pa[o + 2] != pb[o + 2]) {
                    nd++; if (y < y0) y0 = y; if (y > y1) y1 = y; if (x < x0) x0 = x; if (x > x1) x1 = x;
                }
            }
            fd_px = nd; fd_tot = Wb * Hb; fd_y0 = y0; fd_y1 = y1; fd_x0 = x0; fd_x1 = x1;
            std::vector<u8> dif(bytes);
            for (size_t i = 0; i < bytes; i += 4) {
                bool d = pa[i] != pb[i] || pa[i + 1] != pb[i + 1] || pa[i + 2] != pb[i + 2];
                if (d) { dif[i] = 255; dif[i + 1] = 0; dif[i + 2] = 0; dif[i + 3] = 255; }
                else { u8 g = static_cast<u8>(((pa[i] * 77u + pa[i + 1] * 150u + pa[i + 2] * 29u) >> 8) / 3); dif[i] = dif[i + 1] = dif[i + 2] = g; dif[i + 3] = 255; }
            }
            std::string pA = cfg.out_prefix + "_ssA.png", pB = cfg.out_prefix + "_ssB.png", pD = cfg.out_prefix + "_ssDIFF.png";
            stbi_write_png(pA.c_str(), static_cast<i32>(Wb), static_cast<i32>(Hb), 4, pa, static_cast<i32>(Wb * 4));
            stbi_write_png(pB.c_str(), static_cast<i32>(Wb), static_cast<i32>(Hb), 4, pb, static_cast<i32>(Wb * 4));
            stbi_write_png(pD.c_str(), static_cast<i32>(Wb), static_cast<i32>(Hb), 4, dif.data(), static_cast<i32>(Wb * 4));
            printf("SSTEST: wrote %s_ss{A,B,DIFF}.png\n", cfg.out_prefix.c_str());
        }
        if (!topology_ok) return 1;
        framevars fvB; sys->get_framevars(fvB);

        { std::vector<u32> u = A; std::sort(u.begin(), u.end()); u.erase(std::unique(u.begin(), u.end()), u.end());
          printf("SSTEST: window animation: %zu distinct framebuffers over %llu frames\n", u.size(), static_cast<unsigned long long>(cfg.ss_window)); }
        i64 cyc_delta = static_cast<i64>(fvB.master_cycle) - static_cast<i64>(fvA.master_cycle);
        bool fb_ok = (firstdiff == static_cast<u64>(-1)), mc_ok = (cyc_delta == 0), mf_ok = (fvA.master_frame == fvB.master_frame);
        printf("SSTEST: master_cycle delta=%lld\n", static_cast<long long>(cyc_delta));
        if (fb_ok && mc_ok && mf_ok) printf("SSTEST PASS: bit-exact (%llu frames + master_cycle)\n", static_cast<unsigned long long>(cfg.ss_window));
        else {
            printf("SSTEST FAIL: fb=%s master_cycle=%s\n", fb_ok ? "ok" : "DIFF", mc_ok ? "ok" : "DIFF");
            if (!fb_ok) {
                printf("SSTEST: diff pattern [%s]\n", pat.c_str());
                printf("SSTEST: first diff @ frame %llu; %llu/%llu frames differ; last @ %llu; %s\n",
                       static_cast<unsigned long long>(firstdiff), static_cast<unsigned long long>(ndiff), static_cast<unsigned long long>(cfg.ss_window),
                       static_cast<unsigned long long>(lastdiff), pat[cfg.ss_window - 1] == '.' ? "RE-CONVERGED by window end" : "still divergent at end");
                printf("SSTEST: first-diff size: %llu/%u px (%.3f%%), rows %u..%u, cols %u..%u\n",
                       static_cast<unsigned long long>(fd_px), fd_tot, 100.0 * static_cast<f64>(fd_px) / static_cast<f64>(fd_tot ? fd_tot : 1), fd_y0, fd_y1, fd_x0, fd_x1);
            }
        }
        fclose(tf);
        return (fb_ok && mc_ok && mf_ok) ? 0 : 2;
    });


    std::vector<f32> audio_mono;
    std::vector<i16> audio_stereo;
    std::vector<i16> audio_51; // 5.1 frames: L R C LFE Ls Rs
    constexpr size_t AUDIO_CAP = 12u * 1024 * 1024;
    f64 a_sumsq = 0.0; f32 a_peak = 0.0f; u64 a_n = 0, a_silent = 0; bool a_capped = false;
    if (cfg.audio) { audio_mono.reserve(1u << 20); audio_stereo.reserve(1u << 21); if (ring.channels == 6) audio_51.reserve(3u << 21); }

    u64 last_frame = static_cast<u64>(-1);
    u64 stuck = 0;
#if EMUSYNE_HAS_CORE(dreamcast)
    DREAMCAST::core *dc_norender = ((cfg.no_render || cfg.parse_no_render) && cfg.kind == jsm::systems::DREAMCAST)
                                   ? static_cast<DREAMCAST::core *>(sys) : nullptr;
    if (cfg.kind == jsm::systems::DREAMCAST && !cfg.views.empty())
        static_cast<DREAMCAST::core *>(sys)->holly.capture_hw_snap = true;
#endif
    auto bench_t0 = std::chrono::steady_clock::now();
    u64 input_tick_last = 0;
    unsigned long long ta_prof_tsc0 = emu_rdtsc();
    FILE *ftf = nullptr;
    std::vector<f64> ft_wall_ms;
    std::vector<u64> ft_ins_pf;
    std::vector<u64> ft_mcyc;
    u64 ft_ins0 = 0, ft_prev_ins = 0, ft_prev_comp = 0, ft_prev_cns = 0;
#if EMUSYNE_HAS_CORE(dreamcast)
    if (dc_norender) {
        ftf = fopen("dc_frametimes.txt", "w");
        if (ftf) fprintf(ftf, "# frame\twall_ms\tsh4_ins\tmips\tcompiles\tcompile_ms\n");
        ft_ins0 = ft_prev_ins = dc_norender->master_cycles;
        ft_prev_comp = dc_norender->cpu.dbg_jit_compiles.load(std::memory_order_relaxed);
        ft_prev_cns = dc_norender->cpu.dbg_jit_compile_ns;
        ft_wall_ms.reserve(cfg.frames);
    }
#endif

    FILE *batch_rec = nullptr;
    std::string rec_spec; u64 rec_run = 0; i64 rec_rtc = -1;
    auto rec_flush = [&]() {
        if (!batch_rec || rec_run == 0) return;
        input_record_line rl; rl.spec = rec_spec; rl.nframes = rec_run; rl.rtc_epoch = rec_rtc;
        write_input_record_line(batch_rec, rl);
    };
    if (!cfg.record_file.empty()) {
        batch_rec = fopen(cfg.record_file.c_str(), "wb");
        if (!batch_rec) printf("--record: cannot open %s\n", cfg.record_file.c_str());
        else {
            input_record_header hdr;
            if (cfg.has_construction_request)
                input_record_set_machine_construction(
                        hdr, cfg.construction_request);
            { std::string d, n, s; split_path(cfg.rom_path, d, n, s); hdr.rom = n; }
            hdr.bios_dir = cfg.bios_dir; hdr.rtc_epoch = cfg.rtc_epoch; hdr.options = recording_options(cfg);
            if (live_devices) {
                input_record_set_hardware_topology(hdr, *live_devices);
                input_record_set_resource_bindings(hdr, *live_devices);
            }
            write_input_record_header(batch_rec, hdr);
            printf("--record: canonicalizing to %s "
                   "(device tree + observed RTC + sync barriers)\n",
                cfg.record_file.c_str());
        }
    }

    const bool frame_cycles_log = std::getenv("EMUSYNE_FRAME_CYCLES") != nullptr;
#if EMUSYNE_HAS_CORE(xbox)
    struct {
        std::chrono::steady_clock::time_point t0;
        u64 f0, flips0, starts0, overlay0, cycles, idle, fence, vblanks, behind, gpu_wait, render_busy, machine_wait,
            gpu_busy, timed;
    } window{bench_t0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    XBOX::auto_scale auto_scale;
#endif
    // The 360's dump of the run's last pictures (the frame loop): pictures counted from a second before it.
    struct { u64 mark{}, frames{}, at{~0ull}; } end_dump;
    auto el1_frame_loop = [&]() -> i32 {
    for (u64 f = 0; f < cfg.frames; f++) {
        if (frame_cycles_log) {
            framevars fv;
            sys->get_framevars(fv);
            fprintf(stderr, "[frame-cycles] %llu %llu\n", static_cast<unsigned long long>(f), static_cast<unsigned long long>(fv.master_cycle));
        }
#if EMUSYNE_HAS_CORE(dreamcast)
        if (dc_norender) {
            bool want_shot = false;
            for (u64 s : cfg.shots) if (s >= f && s <= f + 3) { want_shot = true; break; }
            if (!want_shot && cfg.interval) { u64 m = f % cfg.interval; want_shot = (m == 0 || m >= cfg.interval - 3); }
            dc_norender->holly.render_skip = !want_shot;
            if (cfg.parse_no_render) dc_norender->holly.bench_parse_only = !want_shot;
        }
#endif
        if (gstub.enabled()) {
            gstub.poll();
            while (gstub.is_halted()) { gstub.poll(); usleep(1000); }
        }
        u64 vf = f;
        size_t topology_before = cfg.topology_event_index;
        if (!apply_topology(vf)) return 1;
        if (batch_rec && topology_before != cfg.topology_event_index) {
            rec_flush();
            rec_run = 0;
            for (size_t event_index = topology_before;
                 event_index < cfg.topology_event_index; event_index++)
                write_input_record_line(
                        batch_rec,
                        cfg.topology_events[event_index].second);
        }
        u64 input_tick = vf, input_from = vf;
        if (cfg.input_real_time) {
            input_tick = static_cast<u64>(std::chrono::duration<f64>(std::chrono::steady_clock::now() - bench_t0).count() * 60.0);
            input_from = input_tick > input_tick_last ? input_tick_last + 1 : input_tick;
            input_tick_last = std::max(input_tick_last, input_tick);
            apply_inputs(pads, cfg, input_from, input_tick);
            apply_aux_inputs(keyboards, mice, touchscreens, cfg, input_tick);
        } else {
            apply_frame_inputs(vf);
        }
        apply_replay_rtc(sys, cfg, vf);
        if (batch_rec) {
            std::string sp = frame_spec(cfg, input_tick);
            i64 e = -1; sys->get_current_rtc_epoch(e);
            if (rec_run && sp == rec_spec && e == rec_rtc) rec_run++;
            else { rec_flush(); rec_spec = sp; rec_run = 1; rec_rtc = e; }
        }
#if EMUSYNE_HAS_CORE(xbox)
        if (cfg.kind == jsm::XBOX) {
            bool shown = f + 1 == cfg.frames || (cfg.interval && f % cfg.interval == 0);
            for (u64 s : cfg.shots) shown = shown || s == f;
            static_cast<XBOX::core *>(sys)->skip_frame_output = !shown && !g_xbox_scans_every_frame;
        }
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
        // A 360 run's last pictures dumped by default (xenos_dump.h, beside the stills as <out>_end.x3d): their
        // draws replayed with xenos-replay or the Render Inspector, without booting again. A dump is tens of MB
        // a frame, so it covers two of the game's pictures and a frame: its pictures (flips and resolves into
        // the front buffer) counted over the second before, k frames a picture (at most 30), 2k + 1 frames
        // dumped, ending a frame before the last so it closes whole. XBOX360_DUMP_END=0: none; not where
        // XBOX360_DUMP names its own.
        if (cfg.kind == jsm::XBOX360 && xenos_live && !cfg.out_prefix.empty() && !test_env("XBOX360_DUMP") &&
            !(test_env("XBOX360_DUMP_END") && !std::strcmp(test_env("XBOX360_DUMP_END"), "0")) && cfg.frames > 130) {
            auto *x = static_cast<XBOX360::core *>(sys);
            const u64 pictures = x->perf_flips.load(std::memory_order_relaxed) + x->xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
            if (f == cfg.frames - 130) end_dump.mark = pictures;
            if (f == cfg.frames - 70) {
                const u64 seen = pictures - end_dump.mark;
                const u64 k = seen ? std::clamp<u64>((60 + seen - 1) / seen, 1, 30) : 30;
                end_dump.frames = 2 * k + 1;
                end_dump.at = cfg.frames - 3 - end_dump.frames;
            }
            if (end_dump.frames && f == end_dump.at) {
                const std::string path = cfg.out_prefix + "_end.x3d";
                if (!x->xenos_gpu.cp.request_capture(path.c_str(), static_cast<u32>(end_dump.frames)))
                    std::fprintf(stderr, "[xenos dump] the run's last pictures not dumped: a capture is already running\n");
            }
        }
#endif
        auto ft_t0 = std::chrono::steady_clock::now();
        sys->finish_frame();
        el1::note_progress();
#if EMUSYNE_HAS_CORE(xbox360)
        // A stopped Xbox 360 runs nothing more (its own lines say what stopped it): its picture as it stopped, and the
        // run ends as failed.
        if (cfg.kind == jsm::XBOX360 && static_cast<XBOX360::core *>(sys)->stopped_why()) {
            std::fprintf(stderr, "[headless] the machine stopped in frame %llu of %llu: the run ends here\n",
                         static_cast<unsigned long long>(f), static_cast<unsigned long long>(cfg.frames));
            if (!cfg.out_prefix.empty()) save_shot(sys, disps, cfg, f, rgba.data(), w, h);
            return 1;
        }
#endif
        static const u64 trace_every = [] {
            const char *v = getenv("EL1_TRACE_CYCLE");
            return v ? strtoull(v, nullptr, 10) : 0ull;
        }();
        if (trace_every && f % trace_every == 0) {
            framevars tfv{}; sys->get_framevars(tfv);
            fprintf(stderr, "[cyc] f=%llu mc=%llu\n", static_cast<unsigned long long>(f),
                    static_cast<unsigned long long>(tfv.master_cycle));
        }
#if EMUSYNE_HAS_CORE(dreamcast)
        if (dc_norender) {
            f64 wall_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - ft_t0).count();
            u64 ins = dc_norender->master_cycles;
            u64 comp = dc_norender->cpu.dbg_jit_compiles.load(std::memory_order_relaxed);
            u64 cns = dc_norender->cpu.dbg_jit_compile_ns;
            u64 dins = ins - ft_prev_ins, dcomp = comp - ft_prev_comp, dcns = cns - ft_prev_cns;
            ft_prev_ins = ins; ft_prev_comp = comp; ft_prev_cns = cns;
            ft_wall_ms.push_back(wall_ms);
            ft_ins_pf.push_back(dins);
            { framevars mfv; sys->get_framevars(mfv); ft_mcyc.push_back(mfv.master_cycle); }
            if (ftf) fprintf(ftf, "%llu\t%.3f\t%llu\t%.1f\t%llu\t%.3f\n",
                             static_cast<unsigned long long>(f), wall_ms, static_cast<unsigned long long>(dins),
                             dins * 59.94 / 1e6, static_cast<unsigned long long>(dcomp), dcns / 1e6);
        }
#endif
        if (cfg.audio) {
            f32 buf[1024 * 8];
            for (u32 got; (got = ring.pop(buf, 1024)) != 0;) {
                for (u32 i = 0; i < got; i++) {
                    const f32 *frame = buf + i * ring.channels;
                    f32 l, r;
                    audio_frame_to_stereo(frame, ring.channels, l, r);
                    f32 m = 0.5f * (l + r);
                    a_sumsq += static_cast<f64>(m) * m; a_n++;
                    f32 am = m < 0 ? -m : m;
                    if (am > a_peak) a_peak = am;
                    if (am < 0.0025f) a_silent++;
                    if (audio_mono.size() < AUDIO_CAP) {
                        audio_mono.push_back(m);
                        auto f2i = [](f32 v) { v = v < -1 ? -1 : (v > 1 ? 1 : v); return static_cast<i16>(v * 32767.0f); };
                        audio_stereo.push_back(f2i(l)); audio_stereo.push_back(f2i(r));
                        // WAVE's 5.1 order: L R C LFE Ls Rs.
                        if (ring.channels == 6)
                            for (u32 c : {0u, 2u, 1u, 5u, 3u, 4u}) audio_51.push_back(f2i(frame[c]));
                    } else a_capped = true;
                }
                if (got < 1024) break;
            }
        } else {
            ring.drain(); // keep the headless ring from saturating
        }

        framevars fv;
        sys->get_framevars(fv);
        if (fv.master_frame == last_frame) stuck++; else stuck = 0;
        last_frame = fv.master_frame;

        bool want = (cfg.interval && (f % cfg.interval == 0));
        for (u64 s : cfg.shots) if (s == f) { want = true; break; }
#if EMUSYNE_HAS_CORE(xbox) && defined(JSM_VULKAN)
        if (cfg.kind == jsm::XBOX && (cfg.auto_scale || cfg.gpu_load) && f == 0) g_gf3_live.time_gpu.store(true);
        if (cfg.kind == jsm::XBOX && f && f == static_cast<u64>(std::max(0, run_option_value(cfg, "frame_limit_from", 0))))
            static_cast<XBOX::core *>(sys)->frame_limit.store(run_option_value(cfg, "frame_limit", 0));
        if (cfg.kind == jsm::XBOX && cfg.auto_scale) {
            XBOX::auto_scale::counts counts;
            counts.now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()) .count());
            const auto &gpu = static_cast<XBOX::core *>(sys)->gpu;
            counts.frames = fv.master_frame;
            counts.vblanks = g_gf3_live.vblanks.load(std::memory_order_relaxed);
            counts.behind = g_gf3_live.vblanks_behind.load(std::memory_order_relaxed);
            counts.gpu_wait_ns = g_gf3_live.gpu_wait_ns();
            counts.machine_wait_ns = g_gf3_live.render_wait_ns();
            counts.gpu_busy_ns = g_gf3_live.gpu_busy_ns();
            counts.gpu_timed = g_gf3_live.gpu_timed_renders();
            counts.cycles = fv.cpu_cycle;
            counts.idle = fv.cpu_idle_cycle;
            counts.fence = fv.cpu_fence_cycle;
            counts.board = fv.master_cycle;
            counts.flips = gpu.guest_frames();
            counts.starts = gpu.scanout_starts;
            counts.overlay = gpu.pvideo.frames_shown;
            counts.pipelines = jsm::render_census.pipelines.load(std::memory_order_relaxed);
            const u32 sixths = auto_scale.follow(counts, cfg.auto_scale,
                                                 static_cast<XBOX::core *>(sys)->held_frame_limit());
            if (sixths != g_gf3_live.render_sixths.load(std::memory_order_relaxed))
                g_gf3_live.render_sixths.store(sixths, std::memory_order_relaxed);
        }
#endif
#if EMUSYNE_HAS_CORE(xbox)
        if (cfg.kind == jsm::XBOX && cfg.interval && f % cfg.interval == 0) {
            const auto now = std::chrono::steady_clock::now();
            const f64 secs = std::chrono::duration<f64>(now - window.t0).count();
            const auto &gpu = static_cast<XBOX::core *>(sys)->gpu;
            const u64 flips = gpu.guest_frames();
            const u64 starts = gpu.scanout_starts, overlay = gpu.pvideo.frames_shown;
            if (f > window.f0 && secs > 0) {
                if (flips > window.flips0 || (starts == window.starts0 && overlay == window.overlay0))
                    printf("[interval] frames %llu-%llu: %.2f s, %.1f emulated fps (%.0f%% speed), %llu flips = %.1f game fps\n",
                           static_cast<unsigned long long>(window.f0), static_cast<unsigned long long>(f), secs, (f - window.f0) / secs,
                           (f - window.f0) / secs / 60.0 * 100.0, static_cast<unsigned long long>(flips - window.flips0),
                           (flips - window.flips0) / secs);
                else {
                    const u64 made = std::max(starts - window.starts0, overlay - window.overlay0);
                    printf("[interval] frames %llu-%llu: %.2f s, %.1f emulated fps (%.0f%% speed), 0 flips, %llu %s = %.1f game fps\n",
                           static_cast<unsigned long long>(window.f0), static_cast<unsigned long long>(f), secs, (f - window.f0) / secs,
                           (f - window.f0) / secs / 60.0 * 100.0, static_cast<unsigned long long>(made),
                           starts - window.starts0 >= overlay - window.overlay0 ? "scanout starts" : "overlay frames",
                           made / secs);
                }
            }
#if defined(JSM_VULKAN)
            const u64 vblanks = g_gf3_live.vblanks.load(std::memory_order_relaxed),
                      behind = g_gf3_live.vblanks_behind.load(std::memory_order_relaxed),
                      gpu_wait = g_gf3_live.gpu_wait_ns(), render_busy = g_gf3_live.render_busy_ns(),
                      machine_wait = g_gf3_live.render_wait_ns(), gpu_busy = g_gf3_live.gpu_busy_ns(),
                      timed = g_gf3_live.gpu_timed_renders();
            if (f > window.f0 && secs > 0 && fv.cpu_cycle > window.cycles && vblanks >= window.vblanks &&
                fv.cpu_idle_cycle >= window.idle && fv.cpu_fence_cycle >= window.fence) {
                const f64 ran = static_cast<f64>(fv.cpu_cycle - window.cycles), ns = secs * 1e9;
                printf("  [auto-scale] %.3gx: CPU idle %.0f%%, waiting at fences %.0f%%; renderer behind at %.0f%% of "
                       "the %llu vblanks it was handed; render thread busy %.0f%%, waiting on the GPU %.0f%%; machine "
                       "waiting on the renderer %.0f%%\n",
                       g_gf3_live.render_sixths.load(std::memory_order_relaxed) / static_cast<f64>(scales::one),
                       100.0 * static_cast<f64>(fv.cpu_idle_cycle - window.idle) / ran,
                       100.0 * static_cast<f64>(fv.cpu_fence_cycle - window.fence) / ran,
                       vblanks > window.vblanks ? 100.0 * static_cast<f64>(behind - window.behind) / static_cast<f64>(vblanks - window.vblanks) : 0.0,
                       static_cast<unsigned long long>(vblanks - window.vblanks),
                       100.0 * static_cast<f64>(render_busy - window.render_busy) / ns,
                       100.0 * static_cast<f64>(gpu_wait - window.gpu_wait) / ns,
                       100.0 * static_cast<f64>(machine_wait - window.machine_wait) / ns);
                if (timed > window.timed && gpu_busy >= window.gpu_busy)
                    printf("  [auto-scale] GPU load %.0f%%\n", 100.0 * static_cast<f64>(gpu_busy - window.gpu_busy) / ns);
            }
            window.cycles = fv.cpu_cycle;
            window.idle = fv.cpu_idle_cycle;
            window.fence = fv.cpu_fence_cycle;
            window.vblanks = vblanks;
            window.behind = behind;
            window.gpu_wait = gpu_wait;
            window.render_busy = render_busy;
            window.machine_wait = machine_wait;
            window.gpu_busy = gpu_busy;
            window.timed = timed;
#endif
            window.t0 = now;
            window.f0 = f;
            window.flips0 = flips;
            window.starts0 = starts;
            window.overlay0 = overlay;
        }
#endif
        if (want) {
            save_shot(sys, disps, cfg, f, rgba.data(), w, h);
            if (!cfg.views.empty()) save_debug_views(dbgr, cfg, f);
        }
        static const bool frame_means = test_env("FRAME_MEANS") != nullptr;
        if (frame_means && !want) frame_mean(sys, disps, cfg, f, rgba.data());

        if (stuck == 1) { // report the first time the frame counter fails to move
            printf("  [frame %llu] master_frame stuck at %llu (scanline=%u, cycle=%llu)\n",
                   static_cast<unsigned long long>(f), static_cast<unsigned long long>(fv.master_frame),
                   fv.scanline, static_cast<unsigned long long>(fv.master_cycle));
#if EMUSYNE_HAS_CORE(xbox)
            if (cfg.kind == jsm::XBOX)
                if (const auto &stop = static_cast<XBOX::core *>(sys)->stopped; stop.valid)
                    printf("  Xbox stopped: kind=%u address=%08x width=%u value=%08x CS:EIP=%04x:%08x\n",
                           static_cast<u32>(stop.kind), stop.address, stop.width, stop.value, stop.cs, stop.eip);
#endif
        }
    }
    return 0;
    };
#if EMUSYNE_HAS_CORE(dreamcast)
    const bool verify_in_el1 = cfg.el1 && cfg.verify_shot && dc_norender && cfg.frames;
#else
    const bool verify_in_el1 = false;
#endif
    const auto finish_el1 = [&]() {
#if EMUSYNE_HAS_CORE(xbox360)
        // The 360's CPU workers leave the VM before it closes.
        if (cfg.kind == jsm::XBOX360) el1::stop_x360_workers();
#endif
        const bool ok = el1::shutdown();
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
        if (el1_pc_memory) el1::remove_pc_memory();
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
        if (cfg.kind == jsm::DREAMCAST) el1::remove_dc_memory();
#endif
#if EMUSYNE_HAS_CORE(xbox360)
        if (cfg.kind == jsm::XBOX360) el1::remove_x360_memory();
#endif
        return ok;
    };
    {
        i32 loop_rc;
        if (cfg.el1) {
            printf("[el1] entering guest for the frame loop\n");
            fflush(stdout);
            auto tramp = [](void *p) -> i32 {
                const i32 rc = (*static_cast<decltype(&el1_frame_loop)>(p))();
#if EMUSYNE_HAS_CORE(xbox360)
                // The 360's CPU workers, if any, leave the VM with the frame loop.
                el1::leave_x360_workers();
#endif
                return rc;
            };
            g_shots_through_host = true;
            loop_rc = el1::enter(tramp, &el1_frame_loop);
            g_shots_through_host = false;
            if ((!verify_in_el1 || loop_rc) && !finish_el1()) loop_rc = 1;
            if (loop_rc < 0) { printf("[el1] guest bring-up/run failed\n"); loop_rc = 1; }
        } else {
            loop_rc = el1_frame_loop();
        }
        if (loop_rc) return loop_rc;
    }
#if EMUSYNE_HAS_CORE(dreamcast) && DC_JIT_STATS
    // The link counts a change under the JIT must leave as they were (a diagnostic build's run).
    if (cfg.kind == jsm::DREAMCAST) {
        const auto &sh4 = static_cast<DREAMCAST::core *>(sys)->cpu;
        printf("[dc-link-counts] hl_fill=%llu hl_detect=%llu link_calls=%llu link_fast=%llu compiles=%llu "
               "recompiles=%llu jit_compiles=%llu jit_flushes=%llu demotes=%llu\n",
               (unsigned long long)sh4.dbg_hl_fill, (unsigned long long)sh4.dbg_hl_detect,
               (unsigned long long)sh4.dbg_link_calls, (unsigned long long)sh4.dbg_link_fast,
               (unsigned long long)sh4.dbg_compiles, (unsigned long long)sh4.dbg_recompiles,
               (unsigned long long)sh4.dbg_jit_compiles.load(), (unsigned long long)sh4.dbg_jit_flushes,
#if DC_HOSTMMU_DIAG
               (unsigned long long)sh4.dbg_hm_demotes
#else
               0ull
#endif
        );
    }
#endif
    if (batch_rec) { rec_flush(); fclose(batch_rec);
        printf("--record: canonical recording saved to %s\n", cfg.record_file.c_str()); }

#if DC_TA_PROF
#if EMUSYNE_HAS_CORE(dreamcast)
    if (dc_norender) {
        auto &h = dc_norender->holly;
        f64 sub = h.dbg_ta_fifo_ns / 1e6, dr = h.dbg_ta_drain_ns / 1e6;
        printf("[ta-prof] bursts=%llu dmas=%llu | TA_FIFO_load(submit/inline)=%.1f ms  drain-spin=%.1f ms  total=%.1f ms | per-burst: fifo=%.1f ns\n",
               (unsigned long long)h.dbg_ta_bursts, (unsigned long long)h.dbg_ta_dmas, sub, dr, sub + dr,
               h.dbg_ta_bursts ? (f64)h.dbg_ta_fifo_ns / h.dbg_ta_bursts : 0.0);
        u64 dma = h.dbg_ta_bursts, sq = h.dbg_ta_sq_bursts, wr = h.dbg_ta_wr_bursts, tot = dma + sq + wr;
        printf("[ta-src] bursts by source: DMA=%llu (%.1f%%)  SQ-pref-flush=%llu (%.1f%%)  direct-MMIO-write=%llu (%.1f%%)  total=%llu\n",
               (unsigned long long)dma, tot ? 100.0 * dma / tot : 0.0,
               (unsigned long long)sq, tot ? 100.0 * sq / tot : 0.0,
               (unsigned long long)wr, tot ? 100.0 * wr / tot : 0.0, (unsigned long long)tot);
        unsigned long long span = emu_rdtsc() - ta_prof_tsc0;
        printf("[ta-share] TA parse (SQ+DMA, emu thread) = %.2f%% of total run  (ta_tsc=%llu / run_tsc=%llu)%s\n",
               span ? 100.0 * (f64)h.dbg_ta_tsc / (f64)span : 0.0,
               (unsigned long long)h.dbg_ta_tsc, span, cfg.parse_no_render ? "  [parse-no-render]" : (cfg.no_render ? "  [no-render]" : ""));
    }
#endif
#endif
#if EMUSYNE_HAS_CORE(dreamcast)
    if (dc_norender && !ft_wall_ms.empty()) {
        if (ftf) { fclose(ftf); ftf = nullptr; }
        std::vector<f64> s = ft_wall_ms;
        std::sort(s.begin(), s.end());
        size_t n = s.size();
        f64 sum = 0; for (f64 v : s) sum += v;
        f64 mean = sum / n, med = s[n / 2], p99 = s[static_cast<size_t>(n * 0.99)], mx = s[n - 1];
        size_t mxi = 0; for (size_t i = 0; i < ft_wall_ms.size(); i++) if (ft_wall_ms[i] == mx) { mxi = i; break; }
        u64 tot_comp = dc_norender->cpu.dbg_jit_compiles.load(std::memory_order_relaxed);
        f64 tot_cns_ms = dc_norender->cpu.dbg_jit_compile_ns / 1e6;
        u64 tot_ins = dc_norender->master_cycles - ft_ins0;
        f64 host_mips = sum > 0 ? tot_ins / (sum / 1000.0) / 1e6 : 0;
        f64 emu_mips = tot_ins * 59.94 / static_cast<f64>(n) / 1e6;
        if (cfg.bench_from && cfg.bench_from < ft_ins_pf.size()) {
            f64 wsum = 0; u64 wins = 0;
            for (size_t i = cfg.bench_from; i < ft_ins_pf.size(); i++) { wsum += ft_wall_ms[i]; wins += ft_ins_pf[i]; }
            // eq-MHz: 200.0 = realtime on DC.
            f64 eq_mhz = 0;
            if (cfg.bench_from < ft_mcyc.size() && wsum > 0)
                eq_mhz = static_cast<f64>(ft_mcyc.back() - ft_mcyc[cfg.bench_from]) / (wsum / 1000.0) / 1e6;
            // Near-null guest data faults: a crashed WinCE guest idles FAST.
            printf("[bench-window] frames %llu..%zu  eq %.1f MHz  (wall %.1f ms, %llu cyc)%s\n",
                   static_cast<unsigned long long>(cfg.bench_from), ft_ins_pf.size(), eq_mhz, wsum, static_cast<unsigned long long>(wins),
                   dc_norender->cpu.dbg_nullfaults ? "  *** GUEST-FAULTED: NUMBERS INVALID ***" : "");
        }
        printf("\n[judder] frames=%zu  host eq %.1f MHz (emu %.1f, ~200=realtime)  wall_ms: mean=%.3f median=%.3f p99=%.3f MAX=%.3f (@f%zu)\n"
               "[judder] JIT compiles=%llu total  inline-compile=%.1f ms total (%.4f ms/frame avg, worst frame %.3f ms)  arena-flushes=%llu\n"
               "[judder] ICI=%llu\n"
               "[compile-class] CI-compiles=%llu: first=%llu slice=%llu own-hash=%llu devirt-stub=%llu | mirror-va-demotions=%llu\n",
               n, host_mips, emu_mips, mean, med, p99, mx, mxi,
               static_cast<unsigned long long>(tot_comp), tot_cns_ms, tot_cns_ms / n, mx,
               static_cast<unsigned long long>(dc_norender->cpu.dbg_jit_flushes),
               static_cast<unsigned long long>(dc_norender->cpu.dbg_ici_count),
               static_cast<unsigned long long>(dc_norender->cpu.dbg_compiles),
               static_cast<unsigned long long>(dc_norender->cpu.dbg_c_first), static_cast<unsigned long long>(dc_norender->cpu.dbg_c_slice),
               static_cast<unsigned long long>(dc_norender->cpu.dbg_c_hash), static_cast<unsigned long long>(dc_norender->cpu.dbg_c_stub),
               static_cast<unsigned long long>(dc_norender->cpu.dbg_mirror_va));
#if DC_SUBSYS_TIMING
        printf("[judder] drains=%llu drain-stall=%.1f ms total (%.4f ms/frame)\n",
               (unsigned long long)dc_norender->cpu.dbg_drain_calls,
               dc_norender->cpu.dbg_drain_ns / 1e6, dc_norender->cpu.dbg_drain_ns / 1e6 / n);
#endif
#if DC_FD_COUNT
        if (dc_norender->cpu.dbg_fd_windows)
            printf("[fd-lazy] arms=%llu traps=%llu interp-ins=%llu  (per frame: %.1f arms, %.0f ins; %.0f ins/window)  guard-elided-compiles=%llu\n",
                   (unsigned long long)dc_norender->cpu.dbg_fd_windows, (unsigned long long)dc_norender->cpu.dbg_fd_traps,
                   (unsigned long long)dc_norender->cpu.dbg_fd_interp_ins,
                   dc_norender->cpu.dbg_fd_windows / (f64)n, dc_norender->cpu.dbg_fd_interp_ins / (f64)n,
                   dc_norender->cpu.dbg_fd_interp_ins / (f64)(dc_norender->cpu.dbg_fd_windows ? dc_norender->cpu.dbg_fd_windows : 1),
                   (unsigned long long)dc_norender->cpu.dbg_fdg_omit);
#endif
#if DC_HOSTMMU_DIAG
        dc_fastmem::hm_stats hm; dc_fastmem::hostmmu_stats(hm);
        if (hm.map_faults || hm.mmio_faults || hm.flushes || dc_norender->cpu.dbg_hm_demotes) {
            u64 tot_flt = hm.map_faults + hm.mmio_faults + hm.true_bails + hm.chain_faults;
            printf("[hostmmu] faults=%llu (map=%llu mmio=%llu bail=%llu chain=%llu)  mmap=%llu unmap=%llu granules=%llu\n"
                   "[hostmmu] flushes=%llu (ranges=%llu wholepool=%llu)  asid_switch=%llu evict=%llu  nofast_demotes=%llu (pc-ovf=%llu)  decode_fallbacks=%llu\n",
                   (unsigned long long)tot_flt, (unsigned long long)hm.map_faults, (unsigned long long)hm.mmio_faults,
                   (unsigned long long)hm.true_bails, (unsigned long long)hm.chain_faults,
                   (unsigned long long)hm.mmap_calls, (unsigned long long)hm.unmap_calls, (unsigned long long)hm.mapped_granules,
                   (unsigned long long)hm.flushes, (unsigned long long)hm.flush_ranges, (unsigned long long)hm.flush_wholepool,
                   (unsigned long long)hm.asid_switches, (unsigned long long)hm.asid_evicts,
                   (unsigned long long)dc_norender->cpu.dbg_hm_demotes, (unsigned long long)dc_norender->cpu.dbg_hm_pc_ovf,
                   (unsigned long long)hm.decode_fallbacks);
            printf("[hostmmu] PREF: sq_region_flushes=%llu (post-inline-guard: only real SQ PREFs call the trampoline; each = 8 bus writes)\n",
                   (unsigned long long)dc_norender->cpu.dbg_pref_calls);
            printf("[hostmmu] ICI-walk: entries_visited=%llu (avg %llu entries/ICI, list=%zu)\n",
                   (unsigned long long)dc_norender->cpu.dbg_ici_scanned,
                   (unsigned long long)(dc_norender->cpu.dbg_ici_count ? dc_norender->cpu.dbg_ici_scanned / dc_norender->cpu.dbg_ici_count : 0),
                   dc_norender->cpu.susp_list.size());
            const auto &C = dc_norender->cpu.dbg_hm_pccnt; const auto &P = dc_norender->cpu.dbg_hm_pc;
            u32 topPc[8]{}, top_cnt[8]{}; i32 have = 0;
            for (i32 i = 0; i < SH4::core::DBG_HM_PCN; i++) {
                if (!C[i] || (have == 8 && C[i] <= top_cnt[7])) continue;
                i32 j = have < 8 ? have++ : 7;
                for (; j > 0 && top_cnt[j - 1] < C[i]; j--) { top_cnt[j] = top_cnt[j - 1]; topPc[j] = topPc[j - 1]; }
                top_cnt[j] = C[i]; topPc[j] = P[i];
            }
            if (have) { printf("[hostmmu] top demoted PCs:");
                for (i32 k = 0; k < have; k++) printf(" %08x=%u", topPc[k], top_cnt[k]);
                printf("\n"); }

            const auto &bk = dc_norender->cpu.dbg_bail_kind;
            auto ksum = [&](i32 kd) { return bk[kd][0][0] + bk[kd][0][1] + bk[kd][1][0] + bk[kd][1][1]; };
            unsigned long long miss = ksum(0), prot = ksum(1), ipw = ksum(2), tot = miss + prot + ipw;
            if (tot || dc_norender->cpu.dbg_wince_tlb_fill) {
                unsigned long long nat = bk[0][0][1] + bk[0][1][1] + bk[1][0][1] + bk[1][1][1] + bk[2][0][1] + bk[2][1][1];
                unsigned long long rd = bk[0][0][0] + bk[0][0][1] + bk[1][0][0] + bk[1][0][1] + bk[2][0][0] + bk[2][0][1];
                printf("[hostmmu-bail] total=%llu  TLBmiss=%llu prot=%llu IPW=%llu | read=%llu write=%llu | native=%llu cached=%llu\n",
                       tot, miss, prot, ipw, rd, tot - rd, nat, tot - nat);
                printf("[hostmmu-bail] wince-walk: fills=%llu (data=%llu instr=%llu) fails=%llu\n",
                       (unsigned long long)dc_norender->cpu.dbg_wince_tlb_fill, (unsigned long long)dc_norender->cpu.dbg_wince_tlb_data_fill,
                       (unsigned long long)dc_norender->cpu.dbg_wince_tlb_instr_fill, (unsigned long long)dc_norender->cpu.dbg_wince_tlb_fail);
                auto top8 = [](const char *label, const u32 *keys, const u32 *cnts, u64 ovf, i32 shift) {
                    u32 tk[8]{}, tc[8]{}; i32 h = 0;
                    for (u32 i = 0; i < SH4::core::DBG_BAIL_N; i++) { if (!cnts[i] || (h == 8 && cnts[i] <= tc[7])) continue;
                        i32 j = h < 8 ? h++ : 7; for (; j > 0 && tc[j - 1] < cnts[i]; j--) { tc[j] = tc[j - 1]; tk[j] = tk[j - 1]; } tc[j] = cnts[i]; tk[j] = keys[i]; }
                    printf("%s", label);
                    for (i32 k = 0; k < h; k++) printf(" %08x=%u", tk[k] << shift, tc[k]);
                    if (ovf) printf(" (+%llu ovf)", (unsigned long long)ovf);
                    printf("\n");
                };
                top8("[hostmmu-bail] top PCs:  ", dc_norender->cpu.dbg_bail_pc, dc_norender->cpu.dbg_bail_pccnt, dc_norender->cpu.dbg_bail_pc_ovf, 0);
                top8("[hostmmu-bail] top pages:", dc_norender->cpu.dbg_bail_pg, dc_norender->cpu.dbg_bail_pgcnt, dc_norender->cpu.dbg_bail_pg_ovf, 12);
            }
        }
#endif
        fflush(stdout);
    }
#endif

    auto bench_t1 = std::chrono::steady_clock::now();
    f64 bench_secs = std::chrono::duration<f64>(bench_t1 - bench_t0).count();

    framevars fv;
    sys->get_framevars(fv);
    printf("ran %llu frames; final master_frame=%llu scanline=%u cycle=%llu\n",
           static_cast<unsigned long long>(cfg.frames), static_cast<unsigned long long>(fv.master_frame),
           fv.scanline, static_cast<unsigned long long>(fv.master_cycle));
    if (fv.executed_instructions && bench_secs > 0.0) {
        f64 mips = static_cast<f64>(fv.executed_instructions) / bench_secs / 1.0e6;
        printf("BENCH: %llu instrs in %.3f s host -> %.1f MIPS (%.1f host fps)\n",
               static_cast<unsigned long long>(fv.executed_instructions), bench_secs, mips,
               static_cast<f64>(cfg.frames) / bench_secs);
    }

#if EMUSYNE_HAS_CORE(pc)
    if (const char *dump_dir = getenv("PC_DUMP_AT_END"); dump_dir && *dump_dir && jsm::pc_system(cfg.kind))
        printf("dump at end -> %s %s\n", dump_dir,
               pc_dump_state(*static_cast<PC::core *>(sys), dump_dir) ? "ok" : "failed");
#endif

#if EMUSYNE_HAS_CORE(dreamcast)
    if (cfg.verify_shot && dc_norender && cfg.frames) {
        const u64 VF = 7200, NSHOTS = 10, step = VF / NSHOTS;
        printf("[verify] post-bench phase: %llu frames (~120s emulated), %llu shots, data collection stopped\n",
               static_cast<unsigned long long>(VF), static_cast<unsigned long long>(NSHOTS));
        auto verify_phase = [&]() -> i32 {
        for (u64 vf = 0; vf < VF; vf++) {
            u64 gf = cfg.frames + vf;
            bool shoot = ((vf + 1) % step == 0);
            // A double-buffered game scans out the FRONT buffer, a PREVIOUS frame's render.
            // A 30fps title renders every other frame and flips, so both buffers only become
            // current after several.
            constexpr u64 RENDER_WIN = 6;
            u64 to_shot = (step - 1) - (vf % step);
            bool render_now = (to_shot < RENDER_WIN);
            dc_norender->holly.render_skip = !render_now;
            u64 tf = gf;
            apply_frame_inputs(tf);
            apply_replay_rtc(sys, cfg, tf);
            sys->finish_frame();
            if (shoot) save_shot(sys, disps, cfg, gf, rgba.data(), w, h);
        }
        return 0;
        };
        if (verify_in_el1) {
            auto tramp = [](void *p) -> i32 { return (*static_cast<decltype(verify_phase) *>(p))(); };
            g_shots_through_host = true;
            i32 rc = el1::enter(tramp, &verify_phase);
            g_shots_through_host = false;
            if (!finish_el1()) rc = 1;
            if (rc) return 1;
        } else verify_phase();
    }
#endif
    else if (cfg.shots.empty() && cfg.frames) {
        save_shot(sys, disps, cfg, cfg.frames - 1, rgba.data(), w, h);
        if (!cfg.views.empty()) save_debug_views(dbgr, cfg, cfg.frames - 1);
    }

    if (cfg.audio) {
        f32 rms = a_n ? static_cast<f32>(sqrt(a_sumsq / static_cast<f64>(a_n))) : 0.0f;
        f32 sil = a_n ? static_cast<f32>(a_silent) / static_cast<f32>(a_n) : 1.0f;
        char apath[600];
        snprintf(apath, sizeof(apath), "%s_audio.png", cfg.out_prefix.c_str());
        f32 bands[8];
        bool have = audio_analyze(audio_mono, audio_rate, apath, bands);
        printf("AUDIO samples=%llu rate=%u rms=%.5f peak=%.5f silence=%.4f bands=%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f%s\n",
               static_cast<unsigned long long>(a_n), audio_rate, rms, a_peak, sil,
               bands[0], bands[1], bands[2], bands[3], bands[4], bands[5], bands[6], bands[7],
               a_capped ? " (capped)" : "");
        if (have) printf("  wrote %s\n", apath);

        if (!audio_stereo.empty()) {
            char wpath[600]; snprintf(wpath, sizeof(wpath), "%s_audio.wav", cfg.out_prefix.c_str());
            if (FILE *wf = fopen(wpath, "wb")) {
                u32 ndata = static_cast<u32>(audio_stereo.size() * sizeof(i16));
                u32 srate = audio_rate, byterate = audio_rate * 4, riff = 36 + ndata, fmtlen = 16;
                u16 blockalign = 4, bits = 16, fmt = 1, ch = 2;
                fwrite("RIFF", 1, 4, wf); fwrite(&riff, 4, 1, wf); fwrite("WAVE", 1, 4, wf);
                fwrite("fmt ", 1, 4, wf); fwrite(&fmtlen, 4, 1, wf);
                fwrite(&fmt, 2, 1, wf); fwrite(&ch, 2, 1, wf); fwrite(&srate, 4, 1, wf);
                fwrite(&byterate, 4, 1, wf); fwrite(&blockalign, 2, 1, wf); fwrite(&bits, 2, 1, wf);
                fwrite("data", 1, 4, wf); fwrite(&ndata, 4, 1, wf);
                fwrite(audio_stereo.data(), 1, ndata, wf);
                fclose(wf); printf("  wrote %s\n", wpath);
            }
        }
        if (!audio_51.empty()) { // WAVE_FORMAT_EXTENSIBLE, mask 3Fh: FL FR FC LFE BL BR
            char wpath[600]; snprintf(wpath, sizeof(wpath), "%s_audio51.wav", cfg.out_prefix.c_str());
            if (FILE *wf = fopen(wpath, "wb")) {
                const u32 ndata = static_cast<u32>(audio_51.size() * sizeof(i16));
                const u32 srate = audio_rate, byterate = audio_rate * 12, fmtlen = 40, riff = 4 + 8 + fmtlen + 8 + ndata;
                const u16 fmt = 0xfffe, ch = 6, blockalign = 12, bits = 16, cbsize = 22, valid = 16;
                const u32 mask = 0x3f;
                // KSDATAFORMAT_SUBTYPE_PCM
                const u8 guid[16]{0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
                fwrite("RIFF", 1, 4, wf); fwrite(&riff, 4, 1, wf); fwrite("WAVE", 1, 4, wf);
                fwrite("fmt ", 1, 4, wf); fwrite(&fmtlen, 4, 1, wf);
                fwrite(&fmt, 2, 1, wf); fwrite(&ch, 2, 1, wf); fwrite(&srate, 4, 1, wf);
                fwrite(&byterate, 4, 1, wf); fwrite(&blockalign, 2, 1, wf); fwrite(&bits, 2, 1, wf);
                fwrite(&cbsize, 2, 1, wf); fwrite(&valid, 2, 1, wf); fwrite(&mask, 4, 1, wf); fwrite(guid, 1, 16, wf);
                fwrite("data", 1, 4, wf); fwrite(&ndata, 4, 1, wf);
                fwrite(audio_51.data(), 1, ndata, wf);
                fclose(wf); printf("  wrote %s\n", wpath);
            }
        }
    }

    for (physical_io_device *pio : live_pios(machine)) {
        persistent_store *ps = pio_store(*pio);
        if (!ps || !ps->ready_to_use || !ps->data) continue;
        const char *ext = ps->ext[0] ? ps->ext : "store";
        u32 sc = crc32_buf(ps->data, static_cast<size_t>(ps->actual_size));
        printf("STORE %s %08X %llu\n", ext, sc, static_cast<unsigned long long>(ps->actual_size));
    }

    // Flush persistent stores back to disk (cart SRAM if dirtied, NGP work RAM, ...) so a
    // subsequent run loads them -- the headless analogue of close_persistent_storage().
    for (physical_io_device *pio : live_pios(machine)) {
        persistent_store *ps = pio_store(*pio);
        if (ps) flush_store(*ps);
    }

    ring.destroy();
    return 0;
}
} // namespace headless
