#include "headless.h"
#include "host_memory.h"
#include "stb_image_write.h"

namespace headless {
namespace {

#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
struct gf3_texture_census {
    struct texture_use { u64 draws{}; u32 example_offset{}, example_format{}, example_palette{}; };
    std::map<u32, texture_use> texture_census;
    u64 census_draws{};
    u32 describe_left{};
    u32 geom_left{};
    u64 flushes{};
    static void place(u64 flush, u32 index, const NVxx::graphics::draw_capture_t *d) {
        f32 x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f, w0 = 1e30f, w1 = -1e30f;
        f32 a0 = 1e30f, a1 = -1e30f;
        u32 behind = 0, nan = 0;
        if (d->vertices.empty()) {
            printf("GEOM f%llu d%u prim=%u n=%u surf=%08x (vertex arrays the renderer decodes)\n", static_cast<unsigned long long>(flush),
                   index, d->prim, d->count, d->surface_state.color_offset);
            return;
        }
        for (u32 i = 0; i < d->records; ++i) {
            const auto v = NVxx_renderer::transform_vertex(*d, i);
            const auto &p = v.position;
            a0 = std::min(a0, v.diffuse[3]); a1 = std::max(a1, v.diffuse[3]);
            if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || !std::isfinite(p[3])) { ++nan; continue; }
            w0 = std::min(w0, p[3]); w1 = std::max(w1, p[3]);
            if (p[3] <= 0) { ++behind; continue; }
            x0 = std::min(x0, p[0]); x1 = std::max(x1, p[0]);
            y0 = std::min(y0, p[1]); y1 = std::max(y1, p[1]);
            z0 = std::min(z0, p[2]); z1 = std::max(z1, p[2]);
        }
        const auto &rs = d->rs;
        printf("GEOM f%llu d%u prim=%u n=%u %s surf=%08x x=[%.0f,%.0f] y=[%.0f,%.0f] z=[%.0f,%.0f] w=[%g,%g] behind=%u nan=%u "
               "da=[%g,%g] cull=%u/%04x/%04x depth=%u/%04x/%u blend=%u/%04x/%04x atest=%u/%04x/%02x stencil=%u cmask=%08x tsp=%08x\n",
               static_cast<unsigned long long>(flush), index, d->prim, d->count, d->execution_mode ? "prog" : "ff",
               d->surface_state.color_offset, x0, x1, y0, y1, z0, z1, w0, w1, behind, nan, a0, a1, rs.cull_enable, rs.cull_face,
               rs.front_face, rs.depth_test_enable, rs.depth_func, rs.depth_mask, rs.blend_enable, rs.blend_sfactor,
               rs.blend_dfactor, rs.alpha_test_enable, rs.alpha_func, rs.alpha_ref, rs.stencil_test_enable, rs.color_mask,
               d->stage_program);
    }

    static void describe(const NVxx::graphics::draw_capture_t *d) {
        const auto &sf = d->surface_state;
        printf("DESC prim=%u n=%u exec=%u surf=%08x fmt=%08x prog=%08x input=%08x dotmap=%03x comb=%08x final=%08x/%08x "
               "ff=%08x/%08x blend=%u/%04x/%04x/%04x depth=%u/%u/%u cmask=%08x poly=%04x/%04x\n",
               d->prim, d->count, d->execution_mode, sf.color_offset, sf.format, d->stage_program, d->stage_input,
               d->dot_rgbmapping, d->combiner_control, d->final0, d->final1, d->final_factor0, d->final_factor1,
               d->rs.blend_enable, d->rs.blend_sfactor, d->rs.blend_dfactor, d->rs.blend_equation, d->rs.depth_test_enable,
               d->rs.depth_func, d->rs.depth_mask, d->rs.color_mask, d->rs.front_polygon_mode, d->rs.back_polygon_mode);
        printf("DESC   surface pitch=%u zeta=%08x zpitch=%u clip=%u,%u %ux%u type=%u\n", sf.pitch, sf.zeta_offset,
               sf.zeta_pitch, sf.clip_x, sf.clip_y, sf.clip_w, sf.clip_h, sf.type);
        if (d->rs.stencil_test_enable || d->rs.stencil_write_enable)
            printf("DESC   stencil test=%u write=%u func=%04x ref=%02x rmask=%02x wmask=%02x ops=%04x/%04x/%04x alpha_test=%u/%04x/%02x\n",
                   d->rs.stencil_test_enable, d->rs.stencil_write_enable, d->rs.stencil_func, d->rs.stencil_ref,
                   d->rs.stencil_read_mask, d->rs.stencil_write_mask, d->rs.stencil_op_fail, d->rs.stencil_op_zfail,
                   d->rs.stencil_op_zpass, d->rs.alpha_test_enable, d->rs.alpha_func, d->rs.alpha_ref);
        if (d->count && !d->vertices.empty() && d->slot[3] >= 0) {
            printf("DESC   colours:");
            for (u32 v = 0; v < std::min(d->count, 12u); ++v) {
                const auto c = d->attribute(3, d->record(v)), p = d->attribute(0, d->record(v));
                printf(" (%g,%g %g %g %g %g)", p[0], p[1], c[0], c[1], c[2], c[3]);
            }
            printf("\n");
        }
        for (u32 t = 0; t < 4; ++t)
            if (d->stages[t].control0 & (1u << 30))
                printf("DESC   stage%u off=%08x fmt=%08x ctl0=%08x ctl1=%08x rect=%08x filt=%08x addr=%08x pal=%08x\n", t,
                       d->stages[t].offset, d->stages[t].format, d->stages[t].control0, d->stages[t].control1,
                       d->stages[t].image_rect, d->stages[t].filter, d->stages[t].address, d->stages[t].palette);
        for (u32 st = 0; st < std::min(d->combiner_control & 0xffu, 8u); ++st)
            printf("DESC   comb%u ci=%08x co=%08x ai=%08x ao=%08x c0=%08x c1=%08x\n", st, d->color_icw[st], d->color_ocw[st],
                   d->alpha_icw[st], d->alpha_ocw[st], d->factor0[st], d->factor1[st]);
        printf("DESC   vfmt:");
        for (u32 a = 0; a < 16; ++a) if (d->slot[a] >= 0) printf(" %u=%08x", a, d->vfmt[a]);
        printf(" const:");
        for (u32 a = 0; a < 16; ++a)
            if (d->slot[a] < 0 && d->constant[a] != std::array<f32, 4>{0, 0, 0, 1})
                printf(" %u=(%g %g %g %g)", a, d->constant[a][0], d->constant[a][1], d->constant[a][2], d->constant[a][3]);
        printf("\n");
        if (!d->execution_mode && d->fixed_function) {
            const auto &ff = *d->fixed_function;
            printf("DESC   ff lighting=%u lights=%08x model=%08x colmat=%08x normalize=%u sep_spec=%u two_side=%u "
                   "scene=(%g %g %g) factor=(%g %g %g) alpha=%g shin=(%g %g %g %g %g %g)\n",
                   ff.lighting, ff.enabled_lights, ff.light_model, ff.color_material, ff.normalize,
                   ff.specular, ff.two_side, ff.scene[0], ff.scene[1], ff.scene[2], ff.factor[0],
                   ff.factor[1], ff.factor[2], ff.alpha, ff.shininess[0], ff.shininess[1], ff.shininess[2],
                   ff.shininess[3], ff.shininess[4], ff.shininess[5]);
            printf("DESC   fog enable=%u mode=%08x coord=%08x color=%08x coefficients=(%g %g %g) plane=(%g %g %g %g)\n",
                   ff.fog_enable, ff.fog_mode, ff.fog_coord, ff.fog_color, ff.fog_coefficients[0], ff.fog_coefficients[1],
                   ff.fog_coefficients[2], ff.fog_plane[0], ff.fog_plane[1], ff.fog_plane[2], ff.fog_plane[3]);
            if (d->constants && d->count && !d->vertices.empty()) {
                std::array<std::array<f32, 4>, 16> in{};
                for (u32 a = 0; a < 16; ++a) in[a] = d->attribute(a, d->record(0));
                const auto out = NVxx::run_fixed_function(ff, *d->constants, in);
                printf("DESC   v0 pos=(%g %g %g %g) normal=(%g %g %g) in-diffuse=(%g %g %g %g) -> pos=(%g %g %g %g) "
                       "diffuse=(%g %g %g %g) specular=(%g %g %g %g) fog=(%g %g %g %g)\n", in[0][0], in[0][1], in[0][2], in[0][3],
                       in[2][0], in[2][1], in[2][2], in[3][0], in[3][1], in[3][2], in[3][3], out.position[0],
                       out.position[1], out.position[2], out.position[3], out.diffuse[0], out.diffuse[1],
                       out.diffuse[2], out.diffuse[3], out.specular[0], out.specular[1], out.specular[2],
                       out.specular[3], out.fog[0], out.fog[1], out.fog[2], out.fog[3]);
            }
            for (u32 l = 0; l < 8; ++l) {
                if (!((ff.enabled_lights >> (2 * l)) & 3)) continue;
                const auto &li = ff.lights[l];
                printf("DESC   light%u amb=(%g %g %g) dif=(%g %g %g) spec=(%g %g %g) dir=(%g %g %g) half=(%g %g %g) "
                       "pos=(%g %g %g) att=(%g %g %g)\n", l, li.ambient[0], li.ambient[1], li.ambient[2],
                       li.diffuse[0], li.diffuse[1], li.diffuse[2], li.specular[0], li.specular[1], li.specular[2],
                       li.direction[0], li.direction[1], li.direction[2], li.half_vector[0], li.half_vector[1],
                       li.half_vector[2], li.position[0], li.position[1], li.position[2], li.attenuation[0],
                       li.attenuation[1], li.attenuation[2]);
            }
        }
    }

    static void observe(void *context, const NVxx::core &gpu) {
        auto &self = *static_cast<gf3_texture_census *>(context);
        u32 index = 0;
        ++self.flushes;
        for (const auto &recorded : gpu.host.render_commands) {
            const auto *command = std::get_if<NVxx::graphics::draw_capture_t>(&recorded);
            if (!command) {
                if (self.geom_left) printf("GEOM f%llu clear\n", static_cast<unsigned long long>(self.flushes));
                continue;
            }
            if (self.geom_left) {
                --self.geom_left;
                place(self.flushes, index, command);
            }
            ++index;
            if (self.describe_left) {
                --self.describe_left;
                describe(command);
            }
            ++self.census_draws;
            for (const auto &stage : command->stages) {
                if (!(stage.control0 & (1u << 30))) continue;
                const u32 key = (stage.format >> 8 & 0xff) << 16 | (stage.format >> 20 & 0xff);
                texture_use &use = self.texture_census[key];
                if (!use.draws++) { use.example_offset = stage.offset; use.example_format = stage.format; use.example_palette = stage.palette; }
            }
        }
    }

    void print() {
        printf("interactive: vkstats %llu draws\n", static_cast<unsigned long long>(census_draws));
        for (const auto &[key, use] : texture_census)
            printf("  colour %02x  2^%u x 2^%u  %8llu stage uses  e.g. offset %08x format %08x palette %08x\n",
                   key >> 16, key & 0xf, key >> 4 & 0xf, static_cast<unsigned long long>(use.draws), use.example_offset,
                   use.example_format, use.example_palette);
        texture_census.clear();
        census_draws = 0;
    }
};
static gf3_texture_census g_gf3_census;
#if EMUSYNE_HAS_CORE(pc)
static bool pc_vk_shot(NVxx::core &gpu, const std::string &dir) {
    std::set<u32> targets;
    u32 draws = 0;
    for (const auto &command : gpu.host.render_commands) {
        targets.insert(NVxx::command_surface(command).color_offset);
        draws += std::holds_alternative<NVxx::graphics::draw_capture_t>(command);
    }
    printf("interactive: vkshot %zu commands (%u draws), %zu targets\n", gpu.host.render_commands.size(), draws,
           targets.size());
    vk_context vk;
    NVxx_renderer renderer;
    if (!vk.init(nullptr, false) || !renderer.setup(&vk)) return false;
    renderer.render(gpu);
    for (u32 address : targets) {
        std::vector<u32> pixels;
        u32 width = 0, height = 0;
        if (!renderer.read_surface_rgba(address, pixels, width, height)) continue;
        char path[640];
        snprintf(path, sizeof path, "%s/pc_vk_%08x.ppm", dir.c_str(), address);
        FILE *f = fopen(path, "wb");
        if (!f) continue;
        fprintf(f, "P6\n%u %u\n255\n", width, height);
        u32 nonzero = 0;
        for (u32 pixel : pixels) {
            nonzero += (pixel & 0xffffff) != 0;
            const u8 rgb[3] = {static_cast<u8>(pixel), static_cast<u8>(pixel >> 8), static_cast<u8>(pixel >> 16)};
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
        printf("interactive: vkshot surface %08x %ux%u -> %s (nonzero=%u)\n", address, width, height, path, nonzero);
    }
    renderer.teardown();
    vk.destroy();
    gpu.drop_render_commands();
    return true;
}
#endif
#endif

} // namespace

i32 run_interactive(const run_config &cfg, machine_instance &machine, jsm_system *sys, emulation_session *devices,
    physical_io_device *pad, const std::vector<physical_io_device *> &disps, audio_output_ring &ring,
    std::vector<u8> &rgba) {
    namespace fs = std::filesystem;
    const std::string dir = cfg.io_dir.empty() ? std::string("/tmp/jh_repl") : cfg.io_dir;
    fs::create_directories(dir);
    const std::string cmd_path = dir + "/cmd.txt", png_path = dir + "/frame.png", status_path = dir + "/status.txt";
    u64 abs_frame = 0;

    // A test microphone for voice peripherals (the Communicator, the karaoke module): REPL "mic tone <Hz> [level]",
    // "mic wav <file>" (16-bit PCM, looped) or "mic off". Each emulated frame the host side of every voice device's
    // microphone ring gets a frame's samples at the device's current rate, as the GUI's capture would deliver.
    struct test_mic {
        enum { off, tone, wav } source{off};
        f64 hz{}, level{0.3}, phase{}, wav_pos{}, carry{};
        u32 wav_rate{};
        std::vector<f32> wav_samples;
    } mic_source;
    const auto feed_mic = [&] {
        if (mic_source.source == test_mic::off) return;
        for (physical_io_device *pio : devices->physical_io_devices(HID_VOICE)) {
            JSM_VOICE &v = pio->voice;
            if (!pio->enabled || !v.mic || !v.sample_rate) continue;
            // An emulated frame is 1/59.94 s; a hair more than that keeps the device's backlog from running dry.
            mic_source.carry += v.sample_rate / 59.9;
            const u32 count = static_cast<u32>(mic_source.carry);
            mic_source.carry -= count;
            std::vector<f32> block(count);
            for (f32 &sample : block) {
                if (mic_source.source == test_mic::tone) {
                    sample = static_cast<f32>(mic_source.level * std::sin(mic_source.phase));
                    mic_source.phase += 2.0 * M_PI * mic_source.hz / v.sample_rate;
                    if (mic_source.phase > 2.0 * M_PI) mic_source.phase -= 2.0 * M_PI;
                } else if (!mic_source.wav_samples.empty()) {
                    sample = mic_source.wav_samples[static_cast<size_t>(mic_source.wav_pos)];
                    mic_source.wav_pos += static_cast<f64>(mic_source.wav_rate) / v.sample_rate;
                    if (mic_source.wav_pos >= mic_source.wav_samples.size()) mic_source.wav_pos = 0;
                }
            }
            if (count) v.mic->push(block.data(), count);
            break;
        }
    };
    const auto load_mic_wav = [&](const std::string &path) {
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) return false;
        std::vector<u8> bytes;
        u8 chunk[65536];
        for (size_t got; (got = fread(chunk, 1, sizeof chunk, f)) > 0;) bytes.insert(bytes.end(), chunk, chunk + got);
        fclose(f);
        if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) || std::memcmp(bytes.data() + 8, "WAVE", 4)) return false;
        u16 channels = 0, bits = 0;
        u32 rate = 0;
        for (size_t at = 12; at + 8 <= bytes.size();) {
            u32 size;
            std::memcpy(&size, bytes.data() + at + 4, 4);
            const u8 *body = bytes.data() + at + 8;
            if (!std::memcmp(bytes.data() + at, "fmt ", 4) && size >= 16) {
                std::memcpy(&channels, body + 2, 2);
                std::memcpy(&rate, body + 4, 4);
                std::memcpy(&bits, body + 14, 2);
            } else if (!std::memcmp(bytes.data() + at, "data", 4) && channels && bits == 16) {
                const size_t frames = std::min<size_t>(size, bytes.size() - at - 8) / (2u * channels);
                mic_source.wav_samples.resize(frames);
                for (size_t n = 0; n < frames; ++n) {
                    i16 value;
                    std::memcpy(&value, body + n * 2 * channels, 2);
                    mic_source.wav_samples[n] = value / 32768.0f;
                }
                mic_source.wav_rate = rate;
                mic_source.wav_pos = 0;
                return frames > 0;
            }
            at += 8 + size + (size & 1);
        }
        return false;
    };

    physical_io_device *kbd = nullptr;
    std::vector<physical_io_device *> mice;
    for (physical_io_device *pio : devices->physical_io_devices()) {
        if (pio->kind == HID_KEYBOARD && !kbd) kbd = pio;
        if (pio->kind == HID_MOUSE) mice.push_back(pio);
    }
    std::vector<physical_io_device *> touchscreens = devices->physical_io_devices(HID_TOUCHSCREEN);
    physical_io_device *ts = touchscreens.empty() ? nullptr : touchscreens.front();
    i32 g_tx = 0, g_ty = 0; bool g_tdown = false;
    i32 g_mabs_x = 0, g_mabs_y = 0; bool g_mabs_down = false, g_mabs_valid = false;
    std::vector<physical_io_device *> pads = devices->physical_io_devices(HID_CONTROLLER);
    if (pads.empty() && pad) pads.push_back(pad);
    auto set_held = [&](const std::vector<std::string> &held) {
        if (pads.empty()) return;
        for (physical_io_device *each : pads) {
            for (HID_digital_button &button : each->controller.digital_buttons) {
                button.virtual_state = 0;
                button.resolve_input();
            }
            for (HID_analog_axis &axis : each->controller.analog_axes) {
                axis.virtual_active = 0;
                axis.resolve_input();
            }
        }
        if (g_gun_pio) gun_idle(g_gun_pio->lightgun);
        for (auto &prefixed : held) {
            std::string_view control;
            const u32 player = input_record_token_player(prefixed, control);
            if (player >= pads.size()) continue;
            JSM_CONTROLLER &controller = pads[player]->controller;
            const std::string name(control);
            if (g_gun_pio && gun_pseudo(name, g_gun_pio->lightgun)) continue;
            if (const size_t eq = name.find('='); eq != std::string::npos) {
                const std::string axis = name.substr(0, eq);
                for (HID_analog_axis &target : controller.analog_axes)
                    if (axis == target.name) {
                        target.virtual_value = static_cast<u32>(strtol(name.c_str() + eq + 1, nullptr, 0));
                        target.virtual_active = 1;
                        break;
                    }
                continue;
            }
            if (press_analog(controller, name)) continue;
            for (size_t index = 0; index < controller.digital_buttons.size(); index++)
                if (name == controller.digital_buttons[index].name) {
                    controller.digital_buttons[index].virtual_state = 1;
                    break;
                }
        }
        for (physical_io_device *each : pads) {
            for (HID_digital_button &button : each->controller.digital_buttons) button.resolve_input();
            for (HID_analog_axis &axis : each->controller.analog_axes)
                if (axis.virtual_active) axis.resolve_input();
        }
    };
    auto set_keys = [&](const std::vector<std::string> &keys) {
        if (!kbd) return;
        JSM_KEYBOARD &k = kbd->keyboard;
        memset(k.virtual_key_states, 0, sizeof(k.virtual_key_states));
        for (auto &name : keys) {
            JKEYS jk = recorded_key_name_to_jkey(name);
            if (jk == JK_NONE) continue;
            for (u32 i = 0; i < k.num_keys; i++)
                if (k.key_defs[i] == jk) {
                    k.virtual_key_states[i] = 1;
                    break;
                }
        }
        for (u32 i = 0; i < k.num_keys; i++) k.resolve_key(i);
    };
    auto set_mouse = [&](i32 dx, i32 dy, u32 btn) {
        for (physical_io_device *pio : mice) {
            JSM_MOUSE &m = pio->mouse;
            m.new_x += dx; m.new_y += dy; m.buttons = btn;
        }
    };
    auto snapshot = [&](bool quitting) {
        u32 W = 0, y = 0;
        for (auto *d : disps) {
            u32 dw = 0, dh = 0; present_dims(d, cfg.kind, dw, dh);
            if (W == 0) W = dw;
            u32 oc = 0, orr = 0; bool uv = false;
            jsm_present(sys, cfg.kind, *d, rgba.data() + static_cast<size_t>(y) * W * 4, 0, 0, W, dh, nullptr, oc, orr, uv);
            y += dh;
        }
        const u32 *px = reinterpret_cast<const u32 *>(rgba.data());
        u32 first = px[0]; bool uniform = true;
        for (u32 i = 1; i < W * y; i++) if (px[i] != first) { uniform = false; break; }
        stbi_write_png(png_path.c_str(), static_cast<i32>(W), static_cast<i32>(y), 4, rgba.data(), static_cast<i32>(W * 4));
        std::ofstream st(status_path);
        st << "frame=" << abs_frame << " dims=" << W << "x" << y << " uniform=" << (uniform ? 1 : 0)
           << " px0=" << std::hex << std::uppercase << first << std::dec << (quitting ? " QUIT" : "");
        framevars fv;
        sys->get_framevars(fv);
        st << " master_frame=" << fv.master_frame << " master_cycle=" << fv.master_cycle;
        if (fv.cpu_cycle_valid) st << " cpu_cycle=" << fv.cpu_cycle << " cpu_idle=" << fv.cpu_idle_cycle;
#if EMUSYNE_HAS_CORE(xbox)
        if (cfg.kind == jsm::XBOX)
            st << " guest_flips=" << static_cast<XBOX::core *>(sys)->gpu.guest_flips
               << " scanout_starts=" << static_cast<XBOX::core *>(sys)->gpu.scanout_starts
               << " front_presents=" << static_cast<XBOX::core *>(sys)->gpu.front_presents
               << " overlay_frames=" << static_cast<XBOX::core *>(sys)->gpu.pvideo.frames_shown
               << " clock_anchors=" << static_cast<XBOX::core *>(sys)->dynamic.slips;
        if (cfg.kind == jsm::XBOX) {
            const auto w = static_cast<XBOX::core *>(sys)->frame_stats.take_window();
            if (w.frames) {
                char text[160];
                const f64 c = w.worst.cycles ? static_cast<f64>(w.worst.cycles) : 1.0;
                snprintf(text, sizeof(text), " slow_frames=%llu worst_frame=%llu worst_mhz=%.0f worst_ms=%.2f worst_idle=%.0f",
                         static_cast<unsigned long long>(w.slow), static_cast<unsigned long long>(w.worst.frame), w.worst.mhz(),
                         w.worst.run_ns / 1e6, 100.0 * w.worst.idle / c);
                st << text;
            }
        }
        for (physical_io_device *pio : devices->physical_io_devices(HID_VOICE))
            if (pio->enabled)
                st << " voice=" << pio->voice.label << ",rate:" << pio->voice.sample_rate
                   << ",mic_reads:" << pio->voice.mic_reads << ",earpiece_writes:" << pio->voice.earpiece_writes;
        if (cfg.kind == jsm::XBOX)
            if (const auto &stop = static_cast<XBOX::core *>(sys)->stopped; stop.valid) {
                char text[128];
                snprintf(text, sizeof(text), " xbox_stopped=kind:%u,address:%08x,width:%u,value:%08x,cs_eip:%04x:%08x",
                         static_cast<u32>(stop.kind), stop.address, stop.width, stop.value, stop.cs, stop.eip);
                st << text;
            }
#endif
        st << "\n";
    };
    const auto in_guest = [&](const std::function<void()> &work, const char *what) {
        if (!cfg.el1) { work(); return; }
        auto tramp = [](void *p) -> i32 { (*static_cast<const std::function<void()> *>(p))(); return 0; };
        if (el1::enter(tramp, const_cast<void *>(static_cast<const void *>(&work))) < 0)
            printf("interactive: [el1] %s failed\n", what);
    };
    std::vector<i16> capture;
    std::string capture_path;
    u32 capture_rate = 44100;
    for (physical_io_device *pio : devices->physical_io_devices(HID_AUDIO_CHANNEL))
        if (pio->audio_channel.sample_rate) capture_rate = pio->audio_channel.sample_rate;
    const auto capture_frame = [&]() {
        if (capture_path.empty()) { ring.drain(); return; }
        f32 buf[1024 * 8];
        for (u32 got; (got = ring.pop(buf, 1024)) != 0;) {
            for (u32 i = 0; i < got && capture.size() + 2 <= capture.capacity(); i++) {
                f32 pair[2];
                audio_frame_to_stereo(buf + i * ring.channels, ring.channels, pair[0], pair[1]);
                for (const f32 sample : pair) {
                    const f32 v = sample < -1.0f ? -1.0f : sample > 1.0f ? 1.0f : sample;
                    capture.push_back(static_cast<i16>(v * 32767.0f));
                }
            }
            if (got < 1024) break;
        }
    };
    const auto write_capture = [&]() {
        if (capture_path.empty()) return;
        if (FILE *wf = fopen(capture_path.c_str(), "wb")) {
            const u32 ndata = static_cast<u32>(capture.size() * sizeof(i16));
            const u32 srate = capture_rate, byterate = capture_rate * 4, riff = 36 + ndata, fmtlen = 16;
            const u16 blockalign = 4, bits = 16, fmt = 1, ch = 2;
            fwrite("RIFF", 1, 4, wf); fwrite(&riff, 4, 1, wf); fwrite("WAVE", 1, 4, wf);
            fwrite("fmt ", 1, 4, wf); fwrite(&fmtlen, 4, 1, wf);
            fwrite(&fmt, 2, 1, wf); fwrite(&ch, 2, 1, wf); fwrite(&srate, 4, 1, wf);
            fwrite(&byterate, 4, 1, wf); fwrite(&blockalign, 2, 1, wf); fwrite(&bits, 2, 1, wf);
            fwrite("data", 1, 4, wf); fwrite(&ndata, 4, 1, wf);
            fwrite(capture.data(), 1, ndata, wf);
            fclose(wf);
            printf("interactive: audio %.1f s -> %s\n", capture.size() / 2.0 / capture_rate, capture_path.c_str());
        } else printf("interactive: audio cannot open %s\n", capture_path.c_str());
        capture_path.clear();
        capture = {};
    };
    auto advance = [&](const std::vector<std::string> &ctrl, const std::vector<std::string> &keys,
                       i32 mdx, i32 mdy, u32 mbtn, u64 n) {
        // The machine stops between commands: told so, as the GUI tells it, so the wait is not guest time.
        sys->play();
        in_guest([&] {
            for (u64 i = 0; i < n; i++) {
                set_held(ctrl); set_keys(keys); set_mouse(mdx, mdy, mbtn);
                if (ts) { ts->touchscreen.touch.down = g_tdown; ts->touchscreen.touch.x = g_tx; ts->touchscreen.touch.y = g_ty; }
                for (physical_io_device *pio : mice) {
                    pio->mouse.abs.x = g_mabs_x; pio->mouse.abs.y = g_mabs_y;
                    pio->mouse.abs.down = g_mabs_down; pio->mouse.abs.valid = g_mabs_valid;
                }
#if EMUSYNE_HAS_CORE(xbox)
                if (cfg.kind == jsm::XBOX)
                    static_cast<XBOX::core *>(sys)->skip_frame_output = i + 1 < n && !g_xbox_scans_every_frame;
#endif
                feed_mic();
                sys->finish_frame(); capture_frame(); abs_frame++;
                el1::note_progress();
            }
        }, "guest run");
        sys->pause();
    };

    FILE *rec = nullptr;
    if (!cfg.record_file.empty()) {
        rec = fopen(cfg.record_file.c_str(), "wb");
        if (!rec) { printf("--record: cannot open %s\n", cfg.record_file.c_str()); }
        else {
            input_record_header hdr;
            if (cfg.has_construction_request)
                input_record_set_machine_construction(
                        hdr, cfg.construction_request);
            { std::string d, n, s; split_path(cfg.rom_path, d, n, s); hdr.rom = n; }
            hdr.bios_dir = cfg.bios_dir;
            hdr.rtc_epoch = cfg.rtc_epoch;
            hdr.options = recording_options(cfg);
            if (devices) {
                input_record_set_hardware_topology(hdr, *devices);
                input_record_set_resource_bindings(hdr, *devices);
            }
            write_input_record_header(rec, hdr);
            fflush(rec);
            printf("interactive: recording to %s\n", cfg.record_file.c_str());
        }
    }
    auto rec_line = [&](const std::string &spec, u64 nf) {
        if (!rec) return;
        input_record_line rl; rl.spec = spec; rl.nframes = nf; rl.rtc_epoch = -1;
        i64 e; if (sys->get_current_rtc_epoch(e)) rl.rtc_epoch = e;
        write_input_record_line(rec, rl); fflush(rec);
    };

    std::remove(cmd_path.c_str());
    snapshot(false);
    printf("interactive: watching %s  (write '<buttons> <nframes>' lines; reply in frame.png + status.txt)\n", cmd_path.c_str());
    fflush(stdout);

    const auto t_start = std::chrono::steady_clock::now();
    for (;;) {
        if (!fs::exists(cmd_path)) {
            if (std::chrono::steady_clock::now() - t_start > std::chrono::hours(2)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }
        std::ifstream in(cmd_path);
        if (!in) { // held by another program for a moment (a virus scanner looks at each new file): it was removed unread
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }
        std::stringstream ss; ss << in.rdbuf(); in.close();
        bool quit = false;
        std::istringstream lines(ss.str()); std::string line;
        while (std::getline(lines, line)) {
            size_t a = line.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) continue;
            size_t b = line.find_last_not_of(" \t\r\n");
            line = line.substr(a, b - a + 1);
            if (line.empty() || line[0] == '#') continue;
            if (line.rfind("audio ", 0) == 0) {
                const std::string target = line.substr(6);
                write_capture();
                if (target != "off") {
                    capture.reserve(static_cast<size_t>(capture_rate) * 2 * 600);
                    capture_path = target;
                }
                continue;
            }
            if (line == "quit" || line == "q") {
                write_capture();
                for (physical_io_device *pio : devices->physical_io_devices()) {
                    persistent_store *ps = pio_store(*pio);
                    if (ps) flush_store(*ps);
                }
                quit = true; break; }
            if (line == "reset") { in_guest([&] { sys->reset(); }, "reset"); abs_frame = 0; continue; }
            if (line.rfind("mic ", 0) == 0) {
                std::istringstream words(line.substr(4));
                std::string verb, arg;
                words >> verb >> arg;
                if (verb == "tone" && !arg.empty()) {
                    mic_source.source = test_mic::tone;
                    mic_source.hz = std::atof(arg.c_str());
                    if (std::string level; words >> level) mic_source.level = std::atof(level.c_str());
                    printf("interactive: mic tone %.1f Hz level %.2f\n", mic_source.hz, mic_source.level);
                } else if (verb == "wav" && !arg.empty()) {
                    if (load_mic_wav(arg)) {
                        mic_source.source = test_mic::wav;
                        printf("interactive: mic wav %s (%zu samples at %u Hz)\n", arg.c_str(),
                               mic_source.wav_samples.size(), mic_source.wav_rate);
                    } else printf("interactive: mic wav cannot read %s (16-bit PCM WAV)\n", arg.c_str());
                } else if (verb == "off") {
                    mic_source.source = test_mic::off;
                    printf("interactive: mic off\n");
                } else printf("interactive: mic tone <Hz> [level] | mic wav <file> | mic off\n");
                continue;
            }
            if (line.rfind("attach ", 0) == 0) {
                const std::string assignment = line.substr(7);
                const size_t equals = assignment.find('=');
                session_error attach_error;
                if (equals == std::string::npos)
                    printf("interactive: attach <port>=<device-type>\n");
                else if (!set_headless_port_device(*devices, machine.root_device_id, assignment.substr(0, equals),
                                                   assignment.substr(equals + 1), attach_error))
                    printf("interactive: attach %s failed: %s\n", assignment.c_str(), attach_error.message.c_str());
                else
                    printf("interactive: attach %s\n", assignment.c_str());
                pads = devices->physical_io_devices(HID_CONTROLLER);
                continue;
            }
            if (line.rfind("option ", 0) == 0) {
                char key[128] = {0};
                i32 value = 0;
                if (sscanf(line.c_str(), "option %127s %d", key, &value) == 2) sys->option_changed(key, value);
                else printf("interactive: option <key> <value>\n");
                continue;
            }
            if (line.rfind("savestate", 0) == 0) {
                char fp[512] = {0};
                if (sscanf(line.c_str(), "%*s %511[^\r\n]", fp) == 1) {
                    serialized_state s; machine.save_state(s);
                    FILE *f = fopen(fp, "wb");
                    if (f) { s.write_to_file(f); fclose(f); printf("interactive: savestate -> %s\n", fp); }
                    else printf("interactive: savestate cannot open %s\n", fp);
                    fflush(stdout);
                }
                continue;
            }
            if (line.rfind("loadstate", 0) == 0) {
                char fp[512] = {0};
                if (sscanf(line.c_str(), "%*s %511[^\r\n]", fp) == 1) {
                    FILE *f = fopen(fp, "rb");
                    if (f) {
                        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
                        serialized_state s; i32 rr = s.read_from_file(f, static_cast<size_t>(sz)); fclose(f);
                        if (rr == 0) { deserialize_ret ret{}; machine.load_state(s, ret);
                            printf("interactive: loadstate %s success=%u %s\n", fp, ret.success, ret.reason); }
                        else printf("interactive: loadstate %s read failed (%d)\n", fp, rr);
                    } else printf("interactive: loadstate cannot open %s\n", fp);
                    fflush(stdout);
                }
                continue;
            }
#if EMUSYNE_HAS_CORE(xbox)
            if (line.rfind("framestats", 0) == 0 && cfg.kind == jsm::XBOX) {
                char fp[512] = {0};
                auto &xbox = *static_cast<XBOX::core *>(sys);
                if (sscanf(line.c_str(), "%*s %511[^\r\n]", fp) != 1 || !*fp)
                    printf("interactive: framestats needs <file.csv> or off\n");
                else if (std::strcmp(fp, "off") == 0) {
                    xbox.frame_stats.open_csv(nullptr);
                    printf("interactive: framestats off\n");
                } else
                    printf("interactive: framestats -> %s %s\n", fp, xbox.frame_stats.open_csv(fp) ? "ok" : "failed");
                fflush(stdout);
                continue;
            }
#endif
            if (line.rfind("dump", 0) == 0) {
#if EMUSYNE_HAS_CORE(pc)
                char fp[512] = {0};
                if (jsm::pc_system(cfg.kind) && sscanf(line.c_str(), "%*s %511[^\r\n]", fp) == 1)
                    printf("interactive: dump -> %s %s\n", fp,
                           pc_dump_state(*static_cast<PC::core *>(sys), fp) ? "ok" : "failed");
                else
#endif
                printf("interactive: dump needs a PC machine and a directory\n");
                fflush(stdout);
                continue;
            }
#ifdef JSM_VULKAN
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
            if (line.rfind("vkdescribe", 0) == 0) {
                const unsigned long count = line.size() > 11 ? std::strtoul(line.c_str() + 11, nullptr, 10) : 40ul;
                g_gf3_census.describe_left = static_cast<u32>(count ? count : 40ul);
                g_gf3_live.observe = &gf3_texture_census::observe;
                g_gf3_live.observe_context = &g_gf3_census;
                printf("interactive: describing the next %u draws\n", g_gf3_census.describe_left);
                continue;
            }
#endif
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
            if (line.rfind("vkgeom", 0) == 0) {
                const unsigned long count = line.size() > 7 ? std::strtoul(line.c_str() + 7, nullptr, 10) : 400ul;
                g_gf3_census.geom_left = static_cast<u32>(count ? count : 400ul);
                g_gf3_live.observe = &gf3_texture_census::observe;
                g_gf3_live.observe_context = &g_gf3_census;
                printf("interactive: placing the next %u draws\n", g_gf3_census.geom_left);
                continue;
            }
#endif
#if EMUSYNE_HAS_CORE(xbox)
            if (line.rfind("inspect", 0) == 0 && cfg.kind == jsm::XBOX) {
                char verb[16] = {0}, dir[512] = {0};
                u32 count = 1;
                long long last = -1;
                sscanf(line.c_str(), "%*s %15s %511s %u %lld", verb, dir, &count, &last);
                if (!std::strcmp(verb, "on") || !std::strcmp(verb, "off")) {
                    if (verb[1] == 'n') g_gf3_live.inspect_memory(host_memory_quarters(1));
                    g_gf3_live.inspecting.store(verb[1] == 'n', std::memory_order_relaxed);
                    printf("interactive: inspect %s\n", verb);
                } else if (!std::strcmp(verb, "save") && *dir) {
                    printf("interactive: inspect save -> %s: %s\n", dir, inspect_save(dir, count ? count : 1, last).c_str());
                } else {
                    printf("interactive: inspect on|off|save <dir> [frames] [last command]\n");
                }
                fflush(stdout);
                continue;
            }
            if (line.rfind("tray ", 0) == 0 && cfg.kind == jsm::XBOX) {
                const std::string verb = line.substr(5);
                if (verb == "open" || verb == "close") {
                    static_cast<XBOX::core *>(sys)->move_tray(verb == "open");
                    printf("interactive: tray %s\n", verb.c_str());
                } else {
                    printf("interactive: tray open|close\n");
                }
                fflush(stdout);
                continue;
            }
            if (line.rfind("ram ", 0) == 0 && cfg.kind == jsm::XBOX) {
                auto &xbox = *static_cast<XBOX::core *>(sys);
                const std::string file = line.substr(4);
                bool written = false;
                if (FILE *f = std::fopen(file.c_str(), "wb")) {
                    written = std::fwrite(xbox.ram_data(), 1, xbox.ram_size, f) == xbox.ram_size;
                    std::fclose(f);
                }
                printf("interactive: ram -> %s: %s, cr3=%08x eip=%08x\n", file.c_str(), written ? "written" : "FAILED",
                       xbox.cpu.regs.CR3, xbox.cpu.regs.EIP);
                fflush(stdout);
                continue;
            }
#endif
            if (line.rfind("el1prof", 0) == 0) {
                char path[512] = {0};
                u32 hz = 1000, seconds = 600;
                if (sscanf(line.c_str(), "%*s %511s %u %u", path, &hz, &seconds) < 1 || !std::strcmp(path, "off")) {
                    el1::stop_profile();
                    printf("interactive: el1prof off\n");
                } else {
                    printf("interactive: el1prof -> %s %s\n", path,
                           el1::start_profile(path, hz, seconds) ? "armed" : "refused");
                }
                fflush(stdout);
                continue;
            }
#if EMUSYNE_HAS_CORE(pc)
            if (line.rfind("gf3trace", 0) == 0) {
                PC::geforce3 *card = jsm::pc_system(cfg.kind) ? static_cast<PC::core *>(sys)->agp_card.get() : nullptr;
                char path[512] = {0};
                if (!card) printf("interactive: gf3trace needs a PC with a GeForce3\n");
                else if (sscanf(line.c_str(), "%*s %511[^\r\n]", path) != 1 || !std::strcmp(path, "off")) {
                    card->set_trace(nullptr);
                    printf("interactive: gf3trace off\n");
                } else {
                    std::FILE *file = std::fopen(path, "w");
                    card->set_trace(file);
                    printf("interactive: gf3trace -> %s %s\n", path, file ? "on" : "failed");
                }
                fflush(stdout);
                continue;
            }
#endif
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
            if (line == "vkstats") {
                g_gf3_census.print();
                fflush(stdout);
                continue;
            }
#endif
#if EMUSYNE_HAS_CORE(pc)
            if (line == "vkcapture" || line == "vklive" || line.rfind("vkshot", 0) == 0) {
                PC::geforce3 *card = jsm::pc_system(cfg.kind) ? static_cast<PC::core *>(sys)->agp_card.get() : nullptr;
                char dir[512] = {0};
                if (!card) printf("interactive: %s needs a PC with a GeForce3\n", line.c_str());
                else if (line == "vkcapture") {
                    card->gpu.host.capture_render_commands = true;
                    printf("interactive: vkcapture on\n");
                } else if (line == "vklive") {
                    g_gf3_live.observe = &gf3_texture_census::observe;
                    g_gf3_live.observe_context = &g_gf3_census;
                    g_gf3_live.attach(card->gpu, !cfg.el1 ? nullptr : +[](void *request) {
                        el1::call_host_service(el1::host_service::nvxx_flush, request);
                    });
                    const bool force_32bit = run_option_value(cfg, "force_32bit", 1) != 0;
                    g_gf3_live.full_precision = force_32bit;
                    printf("interactive: vklive on%s\n", force_32bit ? " (32-bit presentation)" : "");
                } else if (sscanf(line.c_str(), "%*s %511[^\r\n]", dir) == 1)
                    printf("interactive: vkshot -> %s %s\n", dir, pc_vk_shot(card->gpu, dir) ? "ok" : "failed");
                else printf("interactive: vkshot needs a directory\n");
                fflush(stdout);
                continue;
            }
#endif
#endif
            if (line.rfind("touch", 0) == 0) {
                i32 tx = 0, ty = 0; unsigned long long tn = 1;
                if (sscanf(line.c_str(), "touch %d %d %llu", &tx, &ty, &tn) >= 2) {
                    g_tdown = true; g_tx = tx; g_ty = ty; if (tn == 0) tn = 1;
                    char sp[64]; snprintf(sp, sizeof(sp), "touch %d %d", tx, ty);
                    rec_line(sp, tn);
                    advance({}, {}, 0, 0, 0, tn);
                }
                continue;
            }
            if (line.rfind("untouch", 0) == 0 ||
                (!touchscreens.empty() && (line.rfind("up ", 0) == 0 || line == "up"))) {
                unsigned long long tn = 1; sscanf(line.c_str(), "%*s %llu", &tn); if (tn == 0) tn = 1;
                g_tdown = false;
                rec_line("untouch", tn);
                advance({}, {}, 0, 0, 0, tn);
                continue;
            }
            if (line.rfind("mouseabs", 0) == 0) {
                unsigned long long tn = 1;
                if (line.find("off") != std::string::npos) {
                    sscanf(line.c_str(), "%*s %*s %llu", &tn); if (tn == 0) tn = 1;
                    g_mabs_valid = false;
                    rec_line("mouseabs off", tn);
                } else {
                    i32 mx = 0, my = 0, md = 0;
                    if (sscanf(line.c_str(), "mouseabs %d %d %d %llu", &mx, &my, &md, &tn) >= 3) {
                        g_mabs_x = mx; g_mabs_y = my; g_mabs_down = md != 0; g_mabs_valid = true;
                        if (tn == 0) tn = 1;
                        char sp[64]; snprintf(sp, sizeof(sp), "mouseabs %d %d %d", mx, my, md);
                        rec_line(sp, tn);
                    }
                }
                advance({}, {}, 0, 0, 0, tn);
                continue;
            }
            std::istringstream ls(line); std::string spec; unsigned long long nf = 0;
            ls >> spec >> nf;
            if (nf == 0) nf = 1;
            std::vector<std::string> ctrl, keys; i32 mdx = 0, mdy = 0; u32 mbtn = 0;
            decode_button_spec(spec, ctrl, keys, mdx, mdy, mbtn);
            rec_line(spec, nf);
            advance(ctrl, keys, mdx, mdy, mbtn, nf);
        }
        snapshot(quit);
        std::remove(cmd_path.c_str());
        if (quit) { printf("interactive: quit\n"); break; }
    }
    if (rec) { fclose(rec); printf("interactive: recording saved to %s\n", cfg.record_file.c_str()); }
    return 0;
}
} // namespace headless
