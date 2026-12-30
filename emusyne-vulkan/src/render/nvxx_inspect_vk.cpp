#include "render/nvxx_inspect_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <type_traits>
#include <unordered_map>

#include "component/gpu/nvxx/inspect.h"
#include "helpers/test_env.h"

bool NVxx_inspector::setup(vk_context *context) {
    if (renderer.ready()) return true;
    if (!renderer.setup(context)) {
        renderer.teardown();
        return false;
    }
    // The inspector's replays leave the frontend's pipeline cache alone; a test naming one of its own
    // (NVXX_PIPELINE_CACHE: the corpus, one file per worker and mode) keeps it, written as the renderer closes, so its
    // next pass starts with the pipelines this one compiled.
    if (!test_env("NVXX_PIPELINE_CACHE")) renderer.pipeline_cache_path.clear();
    return true;
}

void NVxx_inspector::teardown() { renderer.teardown(); }

bool NVxx_inspector::replay(const NVxx_inspect_frame &frame, const NVxx_inspect_frame *warm, const options &chosen,
                            const std::vector<NVxx_inspect_seed> &seeds, f64 *frame_gpu_ms, f64 *frame_cpu_ms) {
    if (!renderer.ready()) return false;
    if (!keep_images) renderer.forget_images();
    for (const auto &seed : seeds) renderer.seed_target(seed.target, seed.pixels);
    if (warm) draw(*warm, nullptr, chosen.fog);
    // Timed, the frame alone: the warm frame's renders finish first.
    if (frame_gpu_ms || frame_cpu_ms) renderer.complete(true);
    const f64 before = renderer.timed_gpu_ms();
    const u64 cpu_before = renderer.draw_cpu_ns.load();
    draw(frame, &chosen, chosen.fog);
    renderer.complete(true);
    if (frame_gpu_ms) *frame_gpu_ms = renderer.timed_gpu_ms() - before;
    if (frame_cpu_ms) *frame_cpu_ms = static_cast<f64>(renderer.draw_cpu_ns.load() - cpu_before) / 1e6;
    return true;
}

std::vector<u32> NVxx_inspector::unseeded(const NVxx_inspect_frame &frame, const NVxx_inspect_frame *warm) {
    std::vector<u32> drawn, wanted;
    for (const NVxx_inspect_frame *each : {warm, &frame}) {
        if (!each) continue;
        for (const auto &batch : each->batches) {
            const auto &work = *batch.work;
            const bool sampled = work.sampled_targets.size() == work.commands.size();
            for (u32 c = batch.first; c < batch.end; ++c) {
                const auto &command = work.commands[c];
                if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command); draw && sampled)
                    for (u32 stage = 0; stage < 4; ++stage) {
                        const u32 offset = draw->stages[stage].offset;
                        if (((work.sampled_targets[c] >> stage) & 1) && (draw->stages[stage].control0 & (1u << 30)) &&
                            std::find(drawn.begin(), drawn.end(), offset) == drawn.end() &&
                            std::find(wanted.begin(), wanted.end(), offset) == wanted.end())
                            wanted.push_back(offset);
                    }
                if (!std::holds_alternative<NVxx::graphics::report_capture_t>(command) && NVxx::writes_colour(command))
                    drawn.push_back(NVxx::command_surface(command).color_offset);
            }
        }
    }
    return wanted;
}

// The targets the frame's draws read, a cube map's six faces and a mipmapped texture's levels among them (Yager's
// water reads its normal map's levels, each a target drawn while the game runs, not while it is paused).
std::vector<u32> NVxx_inspector::sampled(const NVxx_inspect_frame &frame) {
    std::vector<u32> offsets;
    for (const auto &batch : frame.batches) {
        const auto &work = *batch.work;
        if (work.sampled_targets.size() != work.commands.size()) continue;
        for (u32 c = batch.first; c < batch.end; ++c)
            if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&work.commands[c]))
                for (u32 stage = 0; stage < 4; ++stage) {
                    const auto &read = draw->stages[stage];
                    if (!((work.sampled_targets[c] >> stage) & 1) || !(read.control0 & (1u << 30))) continue;
                    const NVxx::texture_layout layout = NVxx::layout_of(read);
                    for (u32 face = 0; face < layout.faces; ++face) {
                        size_t at = face * layout.face_bytes;
                        for (u32 level = 0; level < std::max(layout.levels, 1u); at += layout.level_bytes(level++)) {
                            const u32 offset = read.offset + static_cast<u32>(at);
                            if (std::find(offsets.begin(), offsets.end(), offset) == offsets.end()) offsets.push_back(offset);
                        }
                    }
                }
    }
    return offsets;
}

NVxx_inspector::plan NVxx_inspector::plan_for(const std::vector<std::shared_ptr<const NVxx_inspect_frame>> &frames,
                                              size_t index) {
    plan chosen;
    const auto follows = [&](size_t later) {
        return later > 0 && later < frames.size() && frames[later - 1]->number + 1 == frames[later]->number;
    };
    if (!follows(index)) return chosen;
    const NVxx_inspect_frame &before = *frames[index - 1];
    if (follows(index - 1)) {
        chosen.warm = &before;
        if (frames[index - 2]->end_state) chosen.seeds = frames[index - 2]->end_state.get();
    } else if (before.end_state) {
        chosen.seeds = before.end_state.get();
    }
    return chosen;
}

namespace {
// The final combiner gives the constant: D = C0, alpha G = C0's.
void show_as(NVxx::graphics::draw_capture_t &draw, u32 argb, bool on_top) {
    draw.final0 = 0x00000001u;
    draw.final1 = 0x00001100u;
    draw.final_factor0 = argb;
    draw.stage_program = 0;
    for (auto &stage : draw.stages) stage.control0 &= ~(1u << 30);
    auto &rs = draw.rs;
    rs.color_mask = 0x01010101u;
    rs.blend_enable = 0;
    rs.alpha_test_enable = 0;
    rs.dither_enable = 0;
    rs.depth_replace = 0;
    draw.raster.stipple_enable = 0;
    draw.raster.logic_op_enable = 0;
    draw.raster.window_clip_type = 0;
    draw.raster.window_clip_horizontal = {0x0fff0000};
    draw.raster.window_clip_vertical = {0x0fff0000};
    draw.count_zpass = false;
    if (on_top) {
        rs.depth_test_enable = rs.depth_mask = 0;
        rs.stencil_test_enable = rs.stencil_write_enable = 0;
        rs.depth_clamp = 1;
        rs.cull_enable = 0;
    }
}

void as_edges(NVxx::graphics::draw_capture_t &draw) {
    draw.rs.front_polygon_mode = draw.rs.back_polygon_mode = 0x1b01;
    draw.raster.line_width = 8;
    draw.raster.line_smooth = 0;
}
}

u32 NVxx_inspector::false_color(u32 coloring, u32 number, const NVxx::graphics::render_command &command) {
    if (coloring == 2) {
        switch (NVxx::inspect::category_of(command)) {
            case NVxx::inspect::opaque: return 0xff40a0ffu;
            case NVxx::inspect::blended: return 0xffffd040u;
            case NVxx::inspect::depth_only: return 0xff909090u;
            case NVxx::inspect::stencil_write: {
                const auto &rs = std::get<NVxx::graphics::draw_capture_t>(command).rs;
                const auto decrements = [](u32 op) { return op == 5 || op == 8; };
                return decrements(rs.stencil_op_zfail) || decrements(rs.stencil_op_zpass) ? 0xffff40ffu : 0xffff3030u;
            }
            case NVxx::inspect::stencil_tested: return 0xff40ff60u;
            default: return 0xffffffffu;
        }
    }
    const f32 hue = std::fmod(static_cast<f32>(number) * 0.618034f, 1.f) * 6.f;
    const f32 x = 1.f - std::fabs(std::fmod(hue, 2.f) - 1.f);
    f32 r = 0, g = 0, b = 0;
    switch (static_cast<i32>(hue)) {
        case 0: r = 1; g = x; break;
        case 1: r = x; g = 1; break;
        case 2: g = 1; b = x; break;
        case 3: g = x; b = 1; break;
        case 4: r = x; b = 1; break;
        default: r = 1; b = x; break;
    }
    return 0xff000000u | static_cast<u32>(r * 255) << 16 | static_cast<u32>(g * 255) << 8 | static_cast<u32>(b * 255);
}

void NVxx_inspector::draw(const NVxx_inspect_frame &frame, const options *chosen, bool fog) {
    u64 number = 0;
    bool first = true;
    NVxx::render_batch edges;
    std::unordered_map<const NVxx::fixed_function_state *, std::shared_ptr<const NVxx::fixed_function_state>> fogless;
    for (const auto &kept : frame.batches) {
        const NVxx::render_batch &work = *kept.work;
        NVxx::render_batch batch;
        if (!kept.first) renderer.set_fog_carry(work.fog_carry);
        if (first && !keep_images)
            for (const auto &[key, bytes] : frame.textures)
                if (bytes) batch.textures.push_back({key, *bytes});
        first = false;
        for (const auto &[key, bytes] : kept.textures)
            if (bytes) batch.textures.push_back({key, *bytes});
        batch.targets = work.targets;
        batch.commands.reserve(kept.end - kept.first);
        const bool sampled = work.sampled_targets.size() == work.commands.size();
        for (size_t i = kept.first; i < kept.end; ++i, ++number) {
            const auto &command = work.commands[i];
            if (chosen) {
                if (chosen->last >= 0 && static_cast<i64>(number) > chosen->last) continue;
                if (number < chosen->muted.size() && chosen->muted[number]) continue;
                if (chosen->hidden & NVxx::inspect::category_of(command)) continue;
            }
            batch.commands.push_back(command);
            if (sampled) batch.sampled_targets.push_back(work.sampled_targets[i]);
            auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&batch.commands.back());
#if defined(NVXX_KEPT_VERTICES)
            if (draw) draw->raw_span = ~0u;
#endif
            // A draw with the same vertices as one before it in the kept batch reads them through that draw,
            // whose input_record a renderer sets as it draws it. The copy takes the vertices itself, so no
            // replay reads or writes the kept draws.
            if (draw && draw->input_provider) {
                draw->vertices = draw->input_provider->vertices;
                draw->input_provider = nullptr;
            }
            if (draw && !fog && draw->fixed_function && draw->fixed_function->fog_enable) {
                auto &copy = fogless[draw->fixed_function.get()];
                if (!copy) {
                    auto state = std::make_shared<NVxx::fixed_function_state>(*draw->fixed_function);
                    state->fog_enable = 0;
                    copy = std::move(state);
                }
                draw->fixed_function = copy;
            }
            if (!chosen || !draw) continue;
            const u32 color = chosen->coloring ? false_color(chosen->coloring, static_cast<u32>(number), command) : 0;
            if (chosen->wireframe == 2) {
                edges.commands.push_back(*draw);
                auto &edge = std::get<NVxx::graphics::draw_capture_t>(edges.commands.back());
                as_edges(edge);
                show_as(edge, chosen->coloring ? color : 0xffffffffu, true);
                edges.sampled_targets.push_back(0);
                continue;
            }
            if (chosen->wireframe == 1) as_edges(*draw);
            if (chosen->coloring) show_as(*draw, color, chosen->wireframe == 1);
        }
        if (batch.commands.empty()) renderer.take_textures(batch);
        else renderer.draw_to_memory(batch, nullptr, true);
    }
    if (!edges.commands.empty()) renderer.draw_to_memory(edges, nullptr, true);
}

std::string NVxx_inspector::dump(const NVxx_inspect_frame &frame) {
    std::string out;
    char line[512];
    size_t commands = 0;
    for (const auto &batch : frame.batches) commands += batch.end - batch.first;
    std::snprintf(line, sizeof line, "Xbox frame %llu: %zu batches, %zu commands, scanned %08x %ux%u pitch %u\n\n",
                  static_cast<unsigned long long>(frame.number), frame.batches.size(), commands, frame.scanned.start,
                  frame.scanned.width, frame.scanned.height, frame.scanned.pitch);
    out += line;
    out += "textures held as the frame began:";
    for (const auto &[key, bytes] : frame.textures) {
        std::snprintf(line, sizeof line, " %08x/%02x", key.offset, (key.format >> 8) & 0xff);
        out += line;
    }
    out += "\n\n";
    std::map<std::pair<const void *, u32>, u32> programs;
    std::map<const void *, u32> constants;
    size_t number = 0;
    for (size_t b = 0; b < frame.batches.size(); ++b)
        for (u32 c = frame.batches[b].first; c < frame.batches[b].end; ++c) {
            const auto &command = frame.batches[b].work->commands[c];
            u32 program_id = 0, constants_id = 0;
            const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command);
            if (draw && draw->execution_mode && draw->program) {
                auto [at, added] = programs.try_emplace({draw->program.get(), draw->prog_start}, static_cast<u32>(programs.size() + 1));
                program_id = at->second;
                if (added) {
                    std::snprintf(line, sizeof line, "program #%u (from %u):\n", program_id, draw->prog_start);
                    out += line;
                    out += NVxx::inspect::disassemble(*draw->program, draw->prog_start);
                    out += '\n';
                }
            }
            if (draw && draw->constants) {
                auto [at, added] = constants.try_emplace(draw->constants.get(), static_cast<u32>(constants.size() + 1));
                constants_id = at->second;
                if (added) {
                    std::snprintf(line, sizeof line, "constants #%u (c0 is Direct3D's c-96):\n", constants_id);
                    out += line;
                    out += NVxx::inspect::constants(*draw->constants);
                    out += '\n';
                }
            }
            std::snprintf(line, sizeof line, "#%zu [batch %zu, %s] ", number++, b,
                          NVxx::inspect::category_name(NVxx::inspect::category_of(command)));
            out += line;
            out += NVxx::inspect::describe(command, program_id, constants_id);
            if (const auto &sampled = frame.batches[b].work->sampled_targets; draw && sampled.size() > c && sampled[c]) {
                out += "  stages reading a render target's image:";
                for (u32 stage = 0; stage < 4; ++stage)
                    if (((sampled[c] >> stage) & 1) && (draw->stages[stage].control0 & (1u << 30))) {
                        std::snprintf(line, sizeof line, " t%u", stage);
                        out += line;
                    }
                out += "\n";
            }
            if (draw && !draw->vertices.empty()) {
                const u32 shown = std::min<u32>(draw->count, 12);
                for (u32 v = 0; v < shown; ++v) {
                    const u32 record = draw->record(v);
                    const auto in = draw->attribute(0, record);
                    const auto p = NVxx_renderer::transform_vertex(*draw, record).position;
                    std::snprintf(line, sizeof line, "  v%-3u r%-5u in (%g %g %g %g) -> (%g %g %g %g)\n", v, record, in[0],
                                  in[1], in[2], in[3], p[0], p[1], p[2], p[3]);
                    out += line;
                }
                if (draw->count > shown) out += "  ...\n";
            }
            out += '\n';
        }
    return out;
}

void NVxx_inspector::depth_image(const std::vector<f32> &depth, std::vector<u32> &rgba, f32 &low, f32 &high,
                                 bool automatic) {
    if (automatic) {
        f32 near = 1.f, far = 0.f;
        for (f32 d : depth)
            if (d < 1.f) { near = std::min(near, d); far = std::max(far, d); }
        if (near > far) { near = 0.f; far = 1.f; }
        low = near;
        high = std::max(far, near + 1e-6f);
    }
    const f32 range = std::max(high - low, 1e-9f);
    rgba.resize(depth.size());
    for (size_t i = 0; i < depth.size(); ++i) {
        const f32 d = depth[i];
        const f32 t = d >= 1.f ? 0.f : 1.f - std::clamp((d - low) / range, 0.f, 1.f);
        const u32 v = static_cast<u32>(std::lround(t * 255.f));
        rgba[i] = 0xff000000u | v << 16 | v << 8 | v;
    }
}

void NVxx_inspector::stencil_image(const std::vector<u8> &stencil, std::vector<u32> &rgba) {
    rgba.resize(stencil.size());
    for (size_t i = 0; i < stencil.size(); ++i) {
        const u32 v = stencil[i];
        if (!v) { rgba[i] = 0xff000000u; continue; }
        const f32 hue = std::fmod(static_cast<f32>(v) * 0.618034f, 1.f) * 6.f;
        const f32 x = 1.f - std::fabs(std::fmod(hue, 2.f) - 1.f);
        f32 r = 0, g = 0, b = 0;
        switch (static_cast<i32>(hue)) {
            case 0: r = 1; g = x; break;
            case 1: r = x; g = 1; break;
            case 2: g = 1; b = x; break;
            case 3: g = x; b = 1; break;
            case 4: r = x; b = 1; break;
            default: r = 1; b = x; break;
        }
        rgba[i] = 0xff000000u | static_cast<u32>(b * 255) << 16 | static_cast<u32>(g * 255) << 8 | static_cast<u32>(r * 255);
    }
}

namespace {
constexpr u32 capture_magic = 0x4658564e, capture_version = 12;

struct capture_writer {
    std::FILE *file{};
    bool ok{true};
    void bytes(const void *data, size_t size) {
        if (ok && size && std::fwrite(data, 1, size, file) != size) ok = false;
    }
    template<class T> void pod(const T &value) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&value, sizeof value);
    }
    template<class T> void vec(const std::vector<T> &values) {
        static_assert(std::is_trivially_copyable_v<T>);
        pod(u64(values.size()));
        bytes(values.data(), values.size() * sizeof(T));
    }
    std::unordered_map<const void *, u32> numbers;
    template<class T> void shared(const std::shared_ptr<const T> &block) {
        if (!block) return pod(static_cast<u32>(0));
        auto [at, added] = numbers.try_emplace(block.get(), static_cast<u32>(numbers.size() + 1));
        pod(at->second);
        if (added) pod(*block);
    }
};

struct capture_reader {
    const u8 *at{}, *end{};
    bool ok{true};
    void bytes(void *data, size_t size) {
        if (!ok || static_cast<size_t>(end - at) < size) { ok = false; return; }
        if (size) std::memcpy(data, at, size);
        at += size;
    }
    template<class T> void pod(T &value) { bytes(&value, sizeof value); }
    template<class T> void vec(std::vector<T> &values) {
        u64 count = 0;
        pod(count);
        if (!ok || count > static_cast<u64>(end - at) / sizeof(T)) { ok = false; return; }
        values.resize(static_cast<size_t>(count));
        bytes(values.data(), values.size() * sizeof(T));
    }
    std::vector<std::shared_ptr<const void>> blocks;
    // stored: the block's length as an older version wrote it.
    template<class T> void shared(std::shared_ptr<const T> &block, size_t stored = sizeof(T)) {
        u32 number = 0;
        pod(number);
        if (!ok || !number) { block.reset(); return; }
        if (number == blocks.size() + 1) {
            auto made = std::make_shared<T>();
            bytes(made.get(), stored);
            blocks.push_back(made);
        }
        if (number > blocks.size()) { ok = false; return; }
        block = std::static_pointer_cast<const T>(blocks[number - 1]);
    }
};

#define NVXX_DRAW_VALUES(X) X(slot) X(stride) X(constant) X(records) X(raw_pending) X(raw_at) X(raw_format) X(raw_low) \
    X(raw_high) X(raw_first) X(count) X(prim) X(prog_start) X(execution_mode) X(stages) X(rs) X(surface_state)        \
    X(color_icw) X(color_ocw) X(alpha_icw) X(alpha_ocw) X(factor0) X(factor1) X(combiner_control) X(final0) X(final1) \
    X(final_factor0) X(final_factor1) X(stage_program) X(stage_input) X(shadow_func) X(dot_rgbmapping)                \
    X(clip_plane_mode) X(eye_vector) X(vfmt) X(count_zpass) X(blend_color) X(offset_factor) X(offset_bias)          \
    X(clip_min) X(clip_max) X(raster)

void write_command(capture_writer &out, const NVxx::graphics::render_command &command) {
    out.pod(static_cast<u32>(command.index()));
    if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command)) {
        out.shared(draw->program);
        out.shared(draw->constants);
        out.shared(draw->fixed_function);
#define NVXX_WRITE(field) out.pod(draw->field);
        NVXX_DRAW_VALUES(NVXX_WRITE)
#undef NVXX_WRITE
        // A draw that shares an earlier draw's vertices (input_provider) holds none of its own.
        out.vec(draw->input_provider ? draw->input_provider->vertices : draw->vertices);
        out.vec(draw->elements);
        out.vec(draw->raw_pending ? draw->raw : std::vector<u8>{});
        out.vec(draw->raw_pending ? draw->raw_indices : std::vector<u32>{});
        out.vec(draw->parts);
        out.vec(draw->raw_pending ? draw->raw_parts : std::vector<NVxx::graphics::draw_capture_t::raw_part>{});
        out.vec(draw->raw_pending ? draw->raw_layouts : std::vector<std::array<u32, 16>>{});
    } else {
        std::visit([&](const auto &other) {
            if constexpr (!std::is_same_v<std::decay_t<decltype(other)>, NVxx::graphics::draw_capture_t>) out.pod(other);
        }, command);
    }
}

bool read_command(capture_reader &in, u32 version, NVxx::graphics::render_command &command) {
    u32 kind = 0;
    in.pod(kind);
    switch (kind) {
        case 0: {
            NVxx::graphics::draw_capture_t draw;
            in.shared(draw.program);
            in.shared(draw.constants);
            // Before version 12 it ended before the eye direction.
            in.shared(draw.fixed_function, version < 12 ? offsetof(NVxx::fixed_function_state, eye_direction)
                                                        : sizeof(NVxx::fixed_function_state));
            // Before version 8 the render state ended with SET_POLY_SMOOTH_ENABLE's copy; before version 10 it ended
            // before color_space_convert, and YUV textures were converted as they were read: the conversion on for a
            // draw sampling a YUV texture keeps such a capture's pictures.
#define NVXX_READ(field)                                                                                 \
            if constexpr (std::is_same_v<decltype(draw.field), decltype(draw.rs)>) {                     \
                if (version < 10) {                                                                      \
                    in.bytes(&draw.rs, offsetof(decltype(draw.rs), color_space_convert));                \
                } else in.pod(draw.rs);                                                                  \
                if (version < 8) { u32 poly_smooth = 0; in.pod(poly_smooth); }                           \
            } else if constexpr (std::is_same_v<decltype(draw.field), decltype(draw.raster)>) {          \
                in.bytes(&draw.raster, version < 12 ? offsetof(decltype(draw.raster), affine) : sizeof draw.raster); \
            } else in.pod(draw.field);
            NVXX_DRAW_VALUES(NVXX_READ)
#undef NVXX_READ
            // Before version 11 the blend factors were kept as written: a target storing no alpha is marked now.
            if (version < 11) {
                draw.rs.blend_sfactor = NVxx::blend_factor_on(draw.rs.blend_sfactor, draw.surface_state.format);
                draw.rs.blend_dfactor = NVxx::blend_factor_on(draw.rs.blend_dfactor, draw.surface_state.format);
            }
            if (version < 10)
                for (u32 stage = 0; stage < 4; ++stage)
                    if (const u32 color = draw.stages[stage].format >> 8 & 0xff;
                        (draw.stage_program >> (stage * 5) & 31) != 0 && (color == 0x24 || color == 0x25))
                        draw.rs.color_space_convert = 1;
            in.vec(draw.vertices);
            in.vec(draw.elements);
            in.vec(draw.raw);
            in.vec(draw.raw_indices);
            if (version >= 9) in.vec(draw.parts);
            else if (version >= 4) {
                struct part7 { u32 count, cull_face; };
                std::vector<part7> parts;
                in.vec(parts);
                for (const auto &p : parts) draw.parts.push_back({p.count, draw.prim, p.cull_face});
            } else if (version == 3) {
                std::vector<u32> counts;
                in.vec(counts);
                for (const u32 count : counts) draw.parts.push_back({count, draw.prim, draw.rs.cull_face});
            }
            if (version >= 6) {
                in.vec(draw.raw_parts);
                in.vec(draw.raw_layouts);
            } else if (version == 5) {
                struct portion5 { u32 bytes_at, index_at, low, high, first, count; };
                std::vector<portion5> portions;
                in.vec(portions);
                for (const auto &p : portions) draw.raw_parts.push_back({p.bytes_at, p.index_at, p.low, p.high, p.first, p.count, 0});
            }
            command = std::move(draw);
            break;
        }
        case 1: { NVxx::graphics::clear_capture_t clear; in.pod(clear); command = clear; break; }
        case 2: { NVxx::graphics::report_capture_t report; in.pod(report); command = report; break; }
        case 3: {
            NVxx::graphics::blit_capture_t blit;
            if (version >= 7) in.pod(blit);
            else in.bytes(&blit, offsetof(NVxx::graphics::blit_capture_t, beta));
            command = blit;
            break;
        }
        default: in.ok = false;
    }
    return in.ok;
}
#undef NVXX_DRAW_VALUES

void write_texture(capture_writer &out, std::unordered_map<const void *, u32> &numbers,
                   const NVxx_inspect_frame::texture &texture) {
    out.pod(texture.first);
    if (!texture.second) return out.pod(static_cast<u32>(0));
    auto [at, added] = numbers.try_emplace(texture.second.get(), static_cast<u32>(numbers.size() + 1));
    out.pod(at->second);
    if (added) out.vec(*texture.second);
}

bool read_texture(capture_reader &in, std::vector<std::shared_ptr<const std::vector<u8>>> &table,
                  NVxx_inspect_frame::texture &texture) {
    in.pod(texture.first);
    u32 number = 0;
    in.pod(number);
    if (!in.ok || !number) return in.ok;
    if (number == table.size() + 1) {
        auto bytes = std::make_shared<std::vector<u8>>();
        in.vec(*bytes);
        table.push_back(std::move(bytes));
    }
    if (number > table.size()) return in.ok = false;
    texture.second = table[number - 1];
    return in.ok;
}
}

bool NVxx_inspector::save(const std::vector<const NVxx_inspect_frame *> &frames, const char *path, std::string &error,
                          const std::vector<NVxx_inspect_seed> &seeds) {
    capture_writer out;
    out.file = std::fopen(path, "wb");
    if (!out.file) {
        error = std::string("cannot write ") + path;
        return false;
    }
    std::unordered_map<const void *, u32> textures, batches;
    out.pod(capture_magic);
    out.pod(capture_version);
    out.pod(static_cast<u32>(frames.size()));
    for (const NVxx_inspect_frame *frame : frames) {
        out.pod(frame->number);
        out.pod(frame->scanned);
        out.pod(static_cast<u32>(frame->textures.size()));
        for (const auto &texture : frame->textures) write_texture(out, textures, texture);
        out.pod(static_cast<u32>(frame->batches.size()));
        for (const auto &batch : frame->batches) {
            out.pod(batch.first);
            out.pod(batch.end);
            out.pod(static_cast<u32>(batch.textures.size()));
            for (const auto &texture : batch.textures) write_texture(out, textures, texture);
            auto [at, added] = batches.try_emplace(batch.work.get(), static_cast<u32>(batches.size() + 1));
            out.pod(at->second);
            if (!added) continue;
            const NVxx::render_batch &work = *batch.work;
            out.pod(static_cast<u32>(work.commands.size()));
            for (const auto &command : work.commands) write_command(out, command);
            out.vec(work.sampled_targets);
            out.pod(static_cast<u32>(work.targets.size()));
            for (const auto &target : work.targets) {
                out.pod(target.state);
                out.pod(target.width);
                out.pod(target.height);
                out.pod(target.dithered);
                out.vec(target.memory);
                out.pod(target.memory_pitch);
                out.pod(target.memory_newest);
                out.pod(target.store);
            }
        }
    }
    out.pod(static_cast<u32>(seeds.size()));
    for (const auto &seed : seeds) {
        out.pod(seed.target);
        out.vec(seed.pixels);
    }
    const bool closed = std::fclose(out.file) == 0;
    if (!out.ok || !closed) error = std::string("writing ") + path + " failed";
    return out.ok && closed;
}

std::vector<std::shared_ptr<NVxx_inspect_frame>> NVxx_inspector::load(const char *path, std::string &error,
                                                                       std::vector<NVxx_inspect_seed> *seeds) {
    std::vector<std::shared_ptr<NVxx_inspect_frame>> frames;
    std::FILE *file = std::fopen(path, "rb");
    if (!file) {
        error = std::string("cannot open ") + path;
        return frames;
    }
    std::vector<u8> data;
    std::fseek(file, 0, SEEK_END);
    data.resize(static_cast<size_t>(std::max<long>(0, std::ftell(file))));
    std::fseek(file, 0, SEEK_SET);
    const bool read = std::fread(data.data(), 1, data.size(), file) == data.size();
    std::fclose(file);
    capture_reader in;
    in.at = data.data();
    in.end = data.data() + data.size();
    in.ok = read;
    u32 magic = 0, version = 0, count = 0;
    in.pod(magic);
    in.pod(version);
    if (!in.ok || magic != capture_magic || version < 1 || version > capture_version) {
        error = std::string(path) + " is not a capture this build reads";
        return frames;
    }
    in.pod(count);
    std::vector<std::shared_ptr<const std::vector<u8>>> textures;
    std::vector<std::shared_ptr<NVxx::render_batch>> batches;
    for (u32 f = 0; f < count && in.ok; ++f) {
        auto frame = std::make_shared<NVxx_inspect_frame>();
        in.pod(frame->number);
        in.pod(frame->scanned);
        u32 texture_count = 0;
        in.pod(texture_count);
        for (u32 t = 0; t < texture_count && in.ok; ++t) {
            NVxx_inspect_frame::texture texture;
            if (read_texture(in, textures, texture)) frame->textures.push_back(std::move(texture));
        }
        u32 batch_count = 0;
        in.pod(batch_count);
        for (u32 b = 0; b < batch_count && in.ok; ++b) {
            NVxx_inspect_frame::batch batch;
            in.pod(batch.first);
            in.pod(batch.end);
            u32 batch_textures = 0;
            in.pod(batch_textures);
            for (u32 t = 0; t < batch_textures && in.ok; ++t) {
                NVxx_inspect_frame::texture texture;
                if (read_texture(in, textures, texture)) batch.textures.push_back(std::move(texture));
            }
            u32 number = 0;
            in.pod(number);
            if (!in.ok) break;
            if (number == batches.size() + 1) {
                auto work = std::make_shared<NVxx::render_batch>();
                u32 commands = 0;
                in.pod(commands);
                for (u32 c = 0; c < commands && in.ok; ++c) {
                    NVxx::graphics::render_command command;
                    if (read_command(in, version, command)) work->commands.push_back(std::move(command));
                }
                in.vec(work->sampled_targets);
                u32 targets = 0;
                in.pod(targets);
                for (u32 t = 0; t < targets && in.ok; ++t) {
                    NVxx::render_batch::target target;
                    in.pod(target.state);
                    in.pod(target.width);
                    in.pod(target.height);
                    in.pod(target.dithered);
                    in.vec(target.memory);
                    in.pod(target.memory_pitch);
                    in.pod(target.memory_newest);
                    in.pod(target.store);
                    work->targets.push_back(std::move(target));
                }
                batches.push_back(std::move(work));
            }
            if (number == 0 || number > batches.size()) { in.ok = false; break; }
            batch.work = batches[number - 1];
            if (batch.first > batch.end || batch.end > batch.work->commands.size()) { in.ok = false; break; }
            frame->batches.push_back(std::move(batch));
        }
        frames.push_back(std::move(frame));
    }
    if (in.ok && version >= 2) {
        u32 count = 0;
        in.pod(count);
        for (u32 n = 0; n < count && in.ok; ++n) {
            NVxx_inspect_seed seed;
            in.pod(seed.target);
            in.vec(seed.pixels);
            if (seeds) seeds->push_back(std::move(seed));
        }
    }
    if (!in.ok) {
        error = std::string(path) + " is cut short or damaged";
        frames.clear();
        if (seeds) seeds->clear();
    }
    return frames;
}
#endif
