#include "headless.h"
#include "stb_image_write.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <thread>
#include "helpers/test_env.h"
#ifdef JSM_VULKAN
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
#include "component/gpu/nvxx/inspect.h"
#include "component/gpu/nvxx/primitive_faces.h"
#endif
#endif

namespace headless {
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox)
// Files a command could not write: the first few are named, and the command reports their count.
struct unwritten {
    u32 count{};
    bool operator()(bool written, const std::string &path) {
        if (!written && count++ < 8) fprintf(stderr, "inspect: could not write %s\n", path.c_str());
        return written;
    }
};

static bool write_text(const std::string &path, const std::string &text, unwritten &check) {
    FILE *file = std::fopen(path.c_str(), "w");
    bool written = file && std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (file) written = std::fclose(file) == 0 && written;
    return check(written, path);
}

static bool write_bytes(const std::string &path, const void *data, size_t size, unwritten &check) {
    FILE *file = std::fopen(path.c_str(), "wb");
    bool written = file && std::fwrite(data, 1, size, file) == size;
    if (file) written = std::fclose(file) == 0 && written;
    return check(written, path);
}

static bool write_png(const std::string &path, u32 w, u32 h, const u32 *rgba, unwritten &check) {
    return check(stbi_write_png(path.c_str(), static_cast<i32>(w), static_cast<i32>(h), 4, rgba, static_cast<i32>(w * 4)) != 0,
                 path);
}

std::string inspect_save(const char *dir, u32 count, long long last) {
    static vk_context *device = nullptr;
    static NVxx_inspector inspector;
    if (!device) {
        device = new vk_context();
        if (!device->init(nullptr, false)) return "no Vulkan device for the inspector";
    }
    if (!inspector.ready() && !inspector.setup(device)) return "the inspector's renderer could not start";
    std::vector<std::shared_ptr<const NVxx_inspect_frame>> frames;
    for (i32 tries = 0; tries < 1000; ++tries) {
        frames = g_gf3_live.inspect_frames();
        if (!frames.empty() && frames.back()->last_job() <= g_gf3_live.finished_job()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const u64 finished = g_gf3_live.finished_job();
    std::erase_if(frames, [&](const auto &frame) { return frame->last_job() > finished; });
    if (frames.empty()) return "no frames kept (inspect on first)";
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    std::string written;
    unwritten check;
    for (size_t i = frames.size() > count ? frames.size() - count : 0; i < frames.size(); ++i) {
        const auto &frame = *frames[i];
        const NVxx_inspector::plan plan = NVxx_inspector::plan_for(frames, i);
        const NVxx_inspect_frame *warm = plan.warm;
        const std::string base = std::string(dir) + "/frame-" + std::to_string(frame.number);
        write_text(base + ".txt", NVxx_inspector::dump(frame), check);
        static const std::vector<NVxx_inspect_seed> no_seeds;
        const std::vector<NVxx_inspect_seed> &seeds = plan.seeds ? *plan.seeds : no_seeds;
        std::vector<const NVxx_inspect_frame *> captured;
        if (warm) captured.push_back(warm);
        captured.push_back(&frame);
        std::string capture_error;
        if (!check(NVxx_inspector::save(captured, (base + ".nvxf").c_str(), capture_error, seeds), base + ".nvxf"))
            fprintf(stderr, "inspect save: %s\n", capture_error.c_str());
        NVxx_inspector::options chosen;
        chosen.last = last;
        inspector.replay(frame, warm, chosen, seeds);
        std::vector<u32> rgba;
        std::vector<f32> depth;
        std::vector<u8> stencil;
        for (const auto &target : inspector.targets()) {
            char name[96];
            std::snprintf(name, sizeof name, "-%08x-%08x", target.color_offset, target.zeta_offset);
            if (inspector.renderer.read_target_rgba(target, rgba)) {
                for (u32 &pixel : rgba) pixel |= 0xff000000u;
                write_png(base + name + "-color.png", target.width, target.height, rgba.data(), check);
            }
            u32 w = 0, h = 0;
            if (inspector.renderer.read_depth_stencil(target.zeta_offset, target.zeta_pitch, depth, stencil, w, h)) {
                f32 low = 0, high = 1;
                NVxx_inspector::depth_image(depth, rgba, low, high, true);
                write_png(base + name + "-depth.png", w, h, rgba.data(), check);
                NVxx_inspector::stencil_image(stencil, rgba);
                write_png(base + name + "-stencil.png", w, h, rgba.data(), check);
            }
        }
        written += (written.empty() ? "" : ", ") + std::to_string(frame.number);
    }
    if (check.count) return "frames " + written + ", but " + std::to_string(check.count) + " files could not be written";
    return "frames " + written;
}

// Every command of a capture in words, a line or more each, with no GPU: what a set of captures uses is found by text.
i32 inspect_list(i32 argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s inspect-list <capture.nvxf>\n", argv[0]);
        return 2;
    }
    std::string error;
    const auto frames = NVxx_inspector::load(argv[2], error);
    if (frames.empty()) { fprintf(stderr, "inspect-list: %s\n", error.c_str()); return 1; }
    for (const auto &frame : frames) {
        u64 number = 0;
        for (const auto &batch : frame->batches)
            for (u32 c = batch.first; c < batch.end; ++c, ++number)
                printf("frame %llu #%llu %s\n", static_cast<unsigned long long>(frame->number), static_cast<unsigned long long>(number),
                       NVxx::inspect::describe(batch.work->commands[c]).c_str());
    }
    return 0;
}

i32 inspect_vertices(i32 argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s inspect-vertices <capture.nvxf> <command> [frame]\n", argv[0]);
        return 2;
    }
    std::string error;
    const auto frames = NVxx_inspector::load(argv[2], error);
    if (frames.empty()) { fprintf(stderr, "inspect-vertices: %s\n", error.c_str()); return 1; }
    const NVxx_inspect_frame *frame = frames.back().get();
    if (argc > 4)
        for (const auto &each : frames)
            if (each->number == std::strtoull(argv[4], nullptr, 10)) frame = each.get();
    const u64 wanted = std::strtoull(argv[3], nullptr, 10);
    u64 number = 0;
    for (const auto &batch : frame->batches)
        for (u32 c = batch.first; c < batch.end; ++c, ++number) {
            if (number != wanted) continue;
            auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&batch.work->commands[c]);
            if (!draw) { fprintf(stderr, "inspect-vertices: #%llu is not a draw\n", static_cast<unsigned long long>(wanted)); return 1; }
            NVxx::decode_vertices(*draw);
            for (u32 record = 0; record < draw->records; ++record) {
                const auto v = NVxx_renderer::transform_vertex(*draw, record);
                printf("%u pos %.9g %.9g %.9g %.9g", record, v.position[0], v.position[1], v.position[2], v.position[3]);
                for (u32 stage = 0; stage < 4; ++stage)
                    printf(" t%u %g %g %g %g", stage, v.tex[stage][0], v.tex[stage][1], v.tex[stage][2], v.tex[stage][3]);
                printf(" d %g %g %g %g\n", v.diffuse[0], v.diffuse[1], v.diffuse[2], v.diffuse[3]);
            }
            // The faces, as the records each takes, each part with its own primitive.
            const auto faces = [&](u32 from, u32 n, u32 prim) {
                NVxx::primitive_faces(prim, n, true, NVxx::flat_quads::none, [&](u32 a, u32 b, u32 c, u32) {
                    printf("face %u %u %u\n", draw->record(from + a), draw->record(from + b), draw->record(from + c));
                });
            };
            if (draw->parts.empty()) faces(0, draw->count, draw->prim);
            else for (u32 from = 0; const auto &part : draw->parts) faces(from, part.count, part.prim), from += part.count;
            f32 clip_min, clip_max;
            std::memcpy(&clip_min, &draw->clip_min, 4);
            std::memcpy(&clip_max, &draw->clip_max, 4);
            printf("cull %u %04x front %04x, depth clip %.9g..%.9g%s\n", draw->rs.cull_enable, draw->rs.cull_face,
                   draw->rs.front_face, clip_min, clip_max, draw->rs.depth_clamp ? " clamp" : "");
            return 0;
        }
    fprintf(stderr, "inspect-vertices: no command #%llu\n", static_cast<unsigned long long>(wanted));
    return 1;
}

// A draw's vertex program in words, from the instruction it starts at, and the constants it ran with (or the fixed
// function's state), as the app's Vertex Program window shows them; then its pixel program. No GPU.
i32 inspect_program(i32 argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s inspect-program <capture.nvxf> <command> [frame]\n", argv[0]);
        return 2;
    }
    std::string error;
    const auto frames = NVxx_inspector::load(argv[2], error);
    if (frames.empty()) { fprintf(stderr, "inspect-program: %s\n", error.c_str()); return 1; }
    const NVxx_inspect_frame *frame = frames.back().get();
    if (argc > 4)
        for (const auto &each : frames)
            if (each->number == std::strtoull(argv[4], nullptr, 10)) frame = each.get();
    const u64 wanted = std::strtoull(argv[3], nullptr, 10);
    u64 number = 0;
    for (const auto &batch : frame->batches)
        for (u32 c = batch.first; c < batch.end; ++c, ++number) {
            if (number != wanted) continue;
            const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&batch.work->commands[c]);
            if (!draw) { fprintf(stderr, "inspect-program: #%llu is not a draw\n", static_cast<unsigned long long>(wanted)); return 1; }
            if (draw->execution_mode && draw->program) {
                printf("vertex program from instruction %u\n%s\n", draw->prog_start,
                       NVxx::inspect::disassemble(*draw->program, draw->prog_start).c_str());
                if (draw->constants) printf("constants (c0 is Direct3D's c-96)\n%s\n", NVxx::inspect::constants(*draw->constants).c_str());
            } else {
                printf("fixed function\n%s\n", NVxx::inspect::fixed_function(*draw).c_str());
            }
            printf("pixel program\n%s\n", NVxx::inspect::fragment_program(*draw).c_str());
            return 0;
        }
    fprintf(stderr, "inspect-program: no command #%llu\n", static_cast<unsigned long long>(wanted));
    return 1;
}

// modelview 0 (c8-c11, rows)
i32 inspect_geometry(i32 argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s inspect-geometry <capture.nvxf> [frame]\n", argv[0]);
        return 2;
    }
    std::string error;
    const auto frames = NVxx_inspector::load(argv[2], error);
    if (frames.empty()) { fprintf(stderr, "inspect-geometry: %s\n", error.c_str()); return 1; }
    const NVxx_inspect_frame *frame = frames.back().get();
    if (argc > 3)
        for (const auto &each : frames)
            if (each->number == std::strtoull(argv[3], nullptr, 10)) frame = each.get();
    u64 number = 0;
    for (const auto &batch : frame->batches)
        for (u32 c = batch.first; c < batch.end; ++c, ++number) {
            auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&batch.work->commands[c]);
            if (!draw || draw->execution_mode || !draw->constants) continue;
            NVxx::decode_vertices(*draw);
            if (draw->vertices.empty()) continue;
            const auto row = [&](u32 r, u32 k) {
                f32 value;
                std::memcpy(&value, &(*draw->constants)[r * 4 + k], 4);
                return value;
            };
            const u32 parts = draw->parts.empty() ? 1 : static_cast<u32>(draw->parts.size());
            for (u32 part = 0, first = 0; part < parts; first += draw->parts.empty() ? 0 : draw->parts[part].count, ++part) {
                const u32 records = draw->parts.empty() ? draw->records : draw->parts[part].count;
                u64 hash = 1469598103934665603ull;
                f32 low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
                for (u32 record = first; record < first + records; ++record) {
                    const auto &v = draw->attribute(0, record);
                    for (f32 component : v) {
                        u32 bits;
                        std::memcpy(&bits, &component, 4);
                        hash = (hash ^ bits) * 1099511628211ull;
                    }
                    for (u32 axis = 0; axis < 3; ++axis) {
                        const f32 eye = row(8 + axis, 0) * v[0] + row(8 + axis, 1) * v[1] + row(8 + axis, 2) * v[2] +
                                          row(8 + axis, 3) * v[3];
                        low[axis] = std::min(low[axis], eye);
                        high[axis] = std::max(high[axis], eye);
                    }
                }
                if (draw->parts.empty()) printf("%llu", static_cast<unsigned long long>(number));
                else printf("%llu.%u", static_cast<unsigned long long>(number), part);
                printf(" %08x %08x %u %016llx mv", draw->surface_state.color_offset,
                       (draw->stages[0].control0 & (1u << 30)) ? draw->stages[0].offset : 0u, records,
                       static_cast<unsigned long long>(hash));
                for (u32 r = 0; r < 4; ++r)
                    for (u32 k = 0; k < 4; ++k) printf(" %.9g", row(8 + r, k));
                f32 fog_low = 1e30f, fog_high = -1e30f;
                for (u32 record = first; record < first + records; ++record) {
                    const f32 term = NVxx_renderer::transform_vertex(*draw, record).fog[3];
                    const f32 factor = draw->fixed_function->fog_enable ? NVxx::fog_factor(*draw->fixed_function, term) : 1.f;
                    fog_low = std::min(fog_low, factor);
                    fog_high = std::max(fog_high, factor);
                }
                const auto &ff = *draw->fixed_function;
                printf(" eye %.6g %.6g %.6g %.6g %.6g %.6g fog %u %04x %u %.6g %.6g %.6g plane %.6g %.6g %.6g %.6g factor %.4g %.4g\n",
                       low[0], low[1], low[2], high[0], high[1], high[2], ff.fog_enable, ff.fog_mode, ff.fog_coord,
                       ff.fog_coefficients[0], ff.fog_coefficients[1], ff.fog_coefficients[2], ff.fog_plane[0], ff.fog_plane[1],
                       ff.fog_plane[2], ff.fog_plane[3], fog_low, fog_high);
            }
        }
    return 0;
}

// depth at the point, interpolated across the screen as the rasteriser does.
i32 inspect_pick(i32 argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s inspect-pick <capture.nvxf> <command> <x> <y>\n", argv[0]);
        return 2;
    }
    std::string error;
    const auto frames = NVxx_inspector::load(argv[2], error);
    if (frames.empty()) { fprintf(stderr, "inspect-pick: %s\n", error.c_str()); return 1; }
    const long long wanted = std::atoll(argv[3]);
    const f64 px = std::atof(argv[4]), py = std::atof(argv[5]);
    long long number = 0;
    for (const auto &batch : frames.back()->batches)
        for (u32 c = batch.first; c < batch.end; ++c, ++number) {
            if (number != wanted) continue;
            auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&batch.work->commands[c]);
            if (!draw) { fprintf(stderr, "inspect-pick: #%lld is not a draw\n", wanted); return 1; }
            NVxx::decode_vertices(*draw);
            std::vector<std::array<f32, 4>> at(draw->records);
            for (u32 r = 0; r < draw->records; ++r) at[r] = NVxx_renderer::transform_vertex(*draw, r).position;
            std::vector<u32> faces, part_of;
            const auto assemble = [&](u32 from, u32 n, u32 prim) {
                NVxx::primitive_faces(prim, n, true, NVxx::flat_quads::none, [&](u32 a, u32 b, u32 c, u32) {
                    faces.insert(faces.end(), {from + a, from + b, from + c});
                });
            };
            if (draw->parts.empty()) assemble(0, draw->count, draw->prim);
            else for (u32 part = 0, from = 0; part < draw->parts.size(); from += draw->parts[part++].count) {
                assemble(from, draw->parts[part].count, draw->parts[part].prim);
                part_of.resize(faces.size() / 3, part);
            }
            const f64 depth_scale = ((draw->surface_state.format >> 4) & 0xf) == 1 ? 65535.0 : 16777215.0;
            printf("#%lld %s, %u faces, cull %u %04x front %04x; point (%.3f, %.3f)\n", wanted,
                   NVxx::inspect::summary(batch.work->commands[c]).c_str(), static_cast<u32>(faces.size() / 3), draw->rs.cull_enable,
                   draw->rs.cull_face, draw->rs.front_face, px, py);
            for (size_t f = 0; f + 2 < faces.size(); f += 3) {
                const auto &a = at[draw->record(faces[f])], &b = at[draw->record(faces[f + 1])], &d = at[draw->record(faces[f + 2])];
                const f64 area = (static_cast<f64>(b[0]) - a[0]) * (static_cast<f64>(d[1]) - a[1]) - (static_cast<f64>(d[0]) - a[0]) * (static_cast<f64>(b[1]) - a[1]);
                if (area == 0) continue;
                const f64 wb = ((px - a[0]) * (static_cast<f64>(d[1]) - a[1]) - (static_cast<f64>(d[0]) - a[0]) * (py - a[1])) / area;
                const f64 wd = ((static_cast<f64>(b[0]) - a[0]) * (py - a[1]) - (px - a[0]) * (static_cast<f64>(b[1]) - a[1])) / area;
                const f64 wa = 1.0 - wb - wd;
                const bool behind = a[3] <= 0 || b[3] <= 0 || d[3] <= 0;
                if (!behind && (wa < 0 || wb < 0 || wd < 0)) continue;
                const f64 z = (wa * a[2] + wb * b[2] + wd * d[2]) / depth_scale;
                if (!part_of.empty())
                    printf("  part %u prim %u cull %04x", part_of[f / 3], static_cast<u32>(draw->parts[part_of[f / 3]].prim),
                           draw->parts[part_of[f / 3]].cull_face);
                printf("  face %zu %s area %+.1f weights %.3f %.3f %.3f depth %.7f%s\n", f / 3,
                       area < 0 ? "ccw" : "cw", area, wa, wb, wd, z, behind ? "  (a vertex behind the eye: screen weights do not hold)" : "");
                for (const auto *v : {&a, &b, &d})
                    printf("    (%.3f, %.3f) depth %.7f w %g\n", (*v)[0], (*v)[1], (*v)[2] / depth_scale, (*v)[3]);
            }
            return 0;
        }
    fprintf(stderr, "inspect-pick: no command #%lld\n", wanted);
    return 1;
}

i32 inspect_replay(i32 argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s inspect-replay <capture.nvxf> <dir> [steps|all] [hidden mask] [wireframe 0|1|2] "
                        "[coloring 0|1|2] [fog 1|0]\n", argv[0]);
        return 2;
    }
    std::string error;
    std::vector<NVxx_inspect_seed> seeds;
    const auto frames = NVxx_inspector::load(argv[2], error, &seeds);
    if (frames.empty()) {
        fprintf(stderr, "inspect-replay: %s\n", error.empty() ? "no frames" : error.c_str());
        return 1;
    }
    if (!seeds.empty()) printf("inspect-replay: %zu target%s from earlier frames\n", seeds.size(), seeds.size() == 1 ? "" : "s");
    size_t chosen_frame = frames.size() - 1;
    // INSPECT_FRAME=n: the capture's frame n. A number that is malformed or not in the capture is an error, so a
    // script never takes another frame's exports for it.
    if (const char *wanted = std::getenv("INSPECT_FRAME")) {
        char *end = nullptr;
        errno = 0;
        const unsigned long long number = std::strtoull(wanted, &end, 10);
        if (!*wanted || *end || errno == ERANGE || *wanted == '-' || *wanted == '+' || *wanted == ' ') {
            fprintf(stderr, "inspect-replay: INSPECT_FRAME=%s is not a frame number\n", wanted);
            return 1;
        }
        size_t found = frames.size();
        for (size_t i = 0; i < frames.size(); ++i)
            if (frames[i]->number == number) found = i;
        if (found == frames.size()) {
            fprintf(stderr, "inspect-replay: the capture holds no frame %llu (it holds frames", number);
            for (const auto &f : frames) fprintf(stderr, " %llu", static_cast<unsigned long long>(f->number));
            fprintf(stderr, ")\n");
            return 1;
        }
        chosen_frame = found;
    }
    if (chosen_frame != frames.size() - 1) seeds.clear();
    const auto &frame = *frames[chosen_frame];
    const NVxx_inspect_frame *warm = chosen_frame > 0 && frames[chosen_frame - 1]->number + 1 == frame.number
        ? frames[chosen_frame - 1].get() : nullptr;
    std::vector<long long> steps;
    if (argc > 4) {
        std::istringstream list(argv[4]);
        for (std::string item; std::getline(list, item, ',');)
            if (!item.empty()) steps.push_back(item == "all" ? -1 : std::strtoll(item.c_str(), nullptr, 10));
    }
    if (steps.empty()) steps.push_back(-1);
    vk_context device;
    if (!device.init(nullptr, false)) { fprintf(stderr, "inspect-replay: no Vulkan device\n"); return 1; }
    NVxx_inspector inspector;
    // INSPECT_REPEAT=n (tests): the GPU time of the frame's renders over n replays, after replays enough to build
    // and specialize its pipelines, for A/B comparisons of the renderer.
    const char *repeat = test_env("INSPECT_REPEAT");
    const bool whole = test_env("INSPECT_WHOLE") != nullptr;
    const u32 repeats = repeat ? static_cast<u32>(std::strtoul(repeat, nullptr, 10)) : 0;
    inspector.renderer.gpu_timing = repeats > 0;
    // INSPECT_CPU_REPEAT=n (tests): the CPU time of the frame's NVxx_renderer::draw() calls over n replays, their
    // waits on the GPU left out, each replay on the textures and targets of the one before, as in a running machine.
    const char *cpu_repeat = test_env("INSPECT_CPU_REPEAT");
    const u32 cpu_repeats = cpu_repeat ? static_cast<u32>(std::strtoul(cpu_repeat, nullptr, 10)) : 0;
    inspector.renderer.cpu_timing = cpu_repeats > 0;
    if (!inspector.setup(&device)) { fprintf(stderr, "inspect-replay: the renderer could not start\n"); return 1; }
    // INSPECT_SCALE=s (tests): the frame at a render scale, 2, 1.5 or 3/2 as the frontend takes it.
    if (const u32 sixths = scales::sixths_of(test_env("INSPECT_SCALE"))) inspector.renderer.set_render_scale(sixths);
    // INSPECT_TINY_TARGETS=shrink or both (tests): "Tiny blur targets" Shrink when read, or Draw both.
    if (const char *tiny = test_env("INSPECT_TINY_TARGETS"); tiny && !std::strcmp(tiny, "shrink"))
        inspector.renderer.set_tiny_shrunk(true);
    else if (tiny && !std::strcmp(tiny, "both")) // Draw both
        inspector.renderer.set_tiny_draw_both(true);
    // Replays until one leaves no pipeline to build, so every draw has its own pipeline: the images and timings
    // are then the same run to run, not stand-ins for some draws in one run and not in the next. NVXX_SPECIALIZE=0
    // gives the frame with no specialized pipelines at all.
    const NVxx_inspector::options everything;
    for (u32 round = 0; round < 8; ++round) {
        inspector.replay(frame, warm, everything, seeds);
        if (!inspector.renderer.compiling()) break;
        while (inspector.renderer.compiling()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (repeats) {
        std::vector<f64> ms;
        const u64 renders = inspector.renderer.timed_renders();
        for (u32 i = 0; i < repeats; ++i) {
            f64 each = 0;
            inspector.replay(frame, warm, everything, seeds, &each);
            ms.push_back(each);
        }
        std::sort(ms.begin(), ms.end());
        printf("inspect-replay: frame %llu GPU ms over %u replays: median %.4f, p10 %.4f, p90 %.4f (%.1f renders timed a replay)\n",
               static_cast<unsigned long long>(frame.number), repeats, ms[ms.size() / 2], ms[ms.size() / 10],
               ms[ms.size() * 9 / 10], static_cast<f64>(inspector.renderer.timed_renders() - renders) / repeats);
    }
    if (cpu_repeats) {
        u64 draws = 0;
        for (const auto &batch : frame.batches)
            for (size_t c = batch.first; c < batch.end; ++c)
                draws += std::holds_alternative<NVxx::graphics::draw_capture_t>(batch.work->commands[c]);
        inspector.keep_images = true;
        inspector.replay(frame, warm, everything, seeds);
        std::vector<f64> ms;
        for (u32 i = 0; i < cpu_repeats; ++i) {
            f64 each = 0;
            inspector.replay(frame, warm, everything, seeds, nullptr, &each);
            ms.push_back(each);
        }
        inspector.keep_images = false;
        std::sort(ms.begin(), ms.end());
        printf("inspect-replay: frame %llu CPU ms over %u replays: median %.4f, p10 %.4f, p90 %.4f (%llu draws)\n",
               static_cast<unsigned long long>(frame.number), cpu_repeats, ms[ms.size() / 2], ms[ms.size() / 10],
               ms[ms.size() * 9 / 10], static_cast<unsigned long long>(draws));
    }
    std::error_code made;
    std::filesystem::create_directories(argv[3], made);
    const std::string base = std::string(argv[3]) + "/frame-" + std::to_string(frame.number);
    unwritten check;
    for (const auto &each : frames)
        write_text(std::string(argv[3]) + "/frame-" + std::to_string(each->number) + ".txt", NVxx_inspector::dump(*each), check);
    for (long long step : steps) {
        NVxx_inspector::options chosen;
        chosen.last = step;
        chosen.hidden = argc > 5 ? static_cast<u32>(std::strtoul(argv[5], nullptr, 0)) : 0;
        chosen.wireframe = argc > 6 ? static_cast<u32>(std::atoi(argv[6])) : 0;
        chosen.coloring = argc > 7 ? static_cast<u32>(std::atoi(argv[7])) : 0;
        chosen.fog = argc > 8 ? std::atoi(argv[8]) != 0 : true;
        inspector.replay(frame, warm, chosen, seeds);
        std::vector<u32> rgba;
        std::vector<f32> depth;
        std::vector<u8> stencil;
        const std::string at = base + (step < 0 ? std::string("-all") : "-step" + std::to_string(step));
        for (const auto &target : inspector.targets()) {
            char name[96];
            std::snprintf(name, sizeof name, "-%08x-%08x", target.color_offset, target.zeta_offset);
            if (inspector.renderer.read_target_rgba(target, rgba)) {
                for (u32 &pixel : rgba) pixel |= 0xff000000u;
                write_png(at + name + "-color.png", target.width, target.height, rgba.data(), check);
            }
            u32 w = 0, h = 0;
            // INSPECT_WHOLE=1 (tests): each target also at the render scale, its own pixels, as -whole.png.
            if (whole && inspector.renderer.read_target_whole(target, rgba, w, h)) {
                for (u32 &pixel : rgba) pixel |= 0xff000000u;
                write_png(at + name + "-whole.png", w, h, rgba.data(), check);
            }
            if (inspector.renderer.read_depth_stencil(target.zeta_offset, target.zeta_pitch, depth, stencil, w, h)) {
                f32 low = 0, high = 1;
                NVxx_inspector::depth_image(depth, rgba, low, high, true);
                write_png(at + name + "-depth.png", w, h, rgba.data(), check);
                NVxx_inspector::stencil_image(stencil, rgba);
                write_png(at + name + "-stencil.png", w, h, rgba.data(), check);
                write_bytes(at + name + "-depth.f32", depth.data(), depth.size() * sizeof(f32), check);
                write_bytes(at + name + "-stencil.u8", stencil.data(), stencil.size(), check);
            }
        }
        printf("inspect-replay: frame %llu through %s -> %s-*\n", static_cast<unsigned long long>(frame.number),
               step < 0 ? "all commands" : std::to_string(step).c_str(), at.c_str());
    }
    inspector.teardown();
    if (check.count) {
        fprintf(stderr, "inspect-replay: %u files could not be written\n", check.count);
        return 1;
    }
    return 0;
}

// inspect-replay-many: many captures in one process, for a corpus. Each stdin line names a capture and a directory,
// tab-separated; the capture's last frame is replayed until no pipeline is left to build, as inspect-replay does,
// and its targets' colours go to the directory as frame-N-all-<color>-<zeta>-color.png. The Vulkan device and the
// renderer stay up between captures, so pipelines built for one serve the next; each replay forgets the images of
// the one before. A line on stdout reports each capture: "done <dir> <targets>" or "failed <dir> <why>". The
// environment chooses the renderer as for inspect-replay (NVXX_SPECIALIZE=0, INSPECT_SCALE).
i32 inspect_replay_many(i32, char **) {
    vk_context device;
    if (!device.init(nullptr, false)) { fprintf(stderr, "inspect-replay-many: no Vulkan device\n"); return 1; }
    NVxx_inspector inspector;
    if (!inspector.setup(&device)) { fprintf(stderr, "inspect-replay-many: the renderer could not start\n"); return 1; }
    if (const u32 sixths = scales::sixths_of(test_env("INSPECT_SCALE"))) inspector.renderer.set_render_scale(sixths);
    if (const char *tiny = test_env("INSPECT_TINY_TARGETS"); tiny && !std::strcmp(tiny, "shrink"))
        inspector.renderer.set_tiny_shrunk(true);
    else if (tiny && !std::strcmp(tiny, "both")) // Draw both
        inspector.renderer.set_tiny_draw_both(true);
    const NVxx_inspector::options everything;
    std::string line;
    char buffer[4096];
    while (std::fgets(buffer, sizeof buffer, stdin)) {
        line.assign(buffer);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        const size_t tab = line.find('\t');
        if (line.empty()) continue;
        if (tab == std::string::npos) { printf("failed - no tab in: %s\n", line.c_str()); fflush(stdout); continue; }
        const std::string path = line.substr(0, tab), dir = line.substr(tab + 1);
        std::string error;
        std::vector<NVxx_inspect_seed> seeds;
        const auto frames = NVxx_inspector::load(path.c_str(), error, &seeds);
        if (frames.empty()) { printf("failed %s %s\n", dir.c_str(), error.empty() ? "no frames" : error.c_str()); fflush(stdout); continue; }
        const auto &frame = *frames.back();
        const NVxx_inspect_frame *warm = frames.size() > 1 && frames[frames.size() - 2]->number + 1 == frame.number
            ? frames[frames.size() - 2].get() : nullptr;
        for (u32 round = 0; round < 8; ++round) {
            inspector.replay(frame, warm, everything, seeds);
            if (!inspector.renderer.compiling()) break;
            while (inspector.renderer.compiling()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        // The images come from one more replay, as inspect-replay's do: a pipeline asked for during the last
        // round may finish just after it, and that round drew with its stand-in.
        inspector.replay(frame, warm, everything, seeds);
        std::error_code made;
        std::filesystem::create_directories(dir, made);
        const std::string at = dir + "/frame-" + std::to_string(frame.number) + "-all";
        unwritten check;
        u32 written = 0;
        std::vector<u32> rgba;
        for (const auto &target : inspector.targets()) {
            char name[96];
            std::snprintf(name, sizeof name, "-%08x-%08x", target.color_offset, target.zeta_offset);
            if (!inspector.renderer.read_target_rgba(target, rgba)) continue;
            for (u32 &pixel : rgba) pixel |= 0xff000000u;
            written += write_png(at + name + "-color.png", target.width, target.height, rgba.data(), check);
        }
        if (check.count) printf("failed %s %u files could not be written\n", dir.c_str(), check.count);
        else printf("done %s %u\n", dir.c_str(), written);
        fflush(stdout);
    }
    inspector.teardown();
    return 0;
}
#endif
} // namespace headless
