#include "build.h"
#include "emusyne_build_config.h"
#include "application.h"

#if EMUSYNE_HAS_CORE(xbox) && defined(JSM_VULKAN)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <unordered_map>

#include "imgui.h"
#include "my_texture.h"
#include "component/gpu/nvxx/inspect.h"
#include "component/gpu/nvxx/primitive_faces.h"
#include "component/gpu/nvxx/texture/format.h"
#include "render/nvxx_host_renderer_vk.h"
#include "render/nvxx_inspect_vk.h"
#include "render/vk_context.h"
#include "host_memory.h"
#include "system/xbox/xbox_bus.h"

// The Xbox's Render Inspector. While its window is open the host renderer keeps the frames it draws
// (NVxx_host_renderer::inspecting); this draws a kept frame again on a renderer of its own (NVxx_inspector)
// with the commands chosen here (up to a step, without muted commands or hidden kinds, as wireframe) and
// shows any target it drew: color, alpha, depth or stencil. The Texture Inspector, Vertex Program and
// Pixel Program windows follow the selected draw.
namespace {
using frame_ptr = std::shared_ptr<const NVxx_inspect_frame>;
using clock_type = std::chrono::steady_clock;

// A frame replayed without the targets of the one before.
const std::vector<NVxx_inspect_seed> no_seeds;

// A kept frame as text, and as a capture (with the frame before it, where kept) that headless's inspect-replay draws
// again, at the next numbered name under folder: what was saved, or why not.
std::string save_frame(full_system &fsys, const std::string &folder, const std::vector<frame_ptr> &frames, size_t index) {
    namespace fs = std::filesystem;
    const fs::path base = fsys.numbered_dump_base((fs::path(folder) / "inspector").string(), {".txt", ".nvxf"});
    const NVxx_inspect_frame &frame = *frames[index];
    const std::string text = NVxx_inspector::dump(frame);
    bool saved = false;
    if (FILE *file = std::fopen((base.string() + ".txt").c_str(), "w")) {
        saved = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        saved &= std::fclose(file) == 0;
    }
    // As the inspector draws it again: after the frame before, from the state it begins at.
    const NVxx_inspector::plan plan = NVxx_inspector::plan_for(frames, index);
    std::vector<const NVxx_inspect_frame *> captured;
    if (plan.warm) captured.push_back(plan.warm);
    captured.push_back(&frame);
    std::string capture_error;
    saved &= NVxx_inspector::save(captured, (base.string() + ".nvxf").c_str(), capture_error, plan.seeds ? *plan.seeds : no_seeds);
    return saved ? "Saved " + base.string() + ".txt and .nvxf"
                 : "Could not save " + base.string() + (capture_error.empty() ? "" : ": " + capture_error);
}

// A shown image: an RGBA texture remade when its size changes.
struct shown_image {
    std::unique_ptr<my_texture> texture;
    u32 width{}, height{};
    void show(vk_context *device, const char *label, const std::vector<u32> &rgba, u32 w, u32 h) {
        if (!w || !h || rgba.size() < size_t(w) * h) return;
        if (!texture || width != w || height != h) {
            if (texture) vkDeviceWaitIdle(device->device);  // a frame in flight may sample the old one
            texture = std::make_unique<my_texture>();
            texture->setup(device, label, w, h);
            width = w;
            height = h;
        }
        texture->upload_data(const_cast<u32 *>(rgba.data()), rgba.size() * 4, w, h);
    }
};

struct command_entry {
    const NVxx::graphics::render_command *command{};
    u32 batch{}, category{};
    u8 sampled{0xff};  // the stages that sample a render target (NVxx::render_batch::sampled_targets)
    std::string summary;
};
}

struct xbox_inspector_state {
    NVxx_inspector replay;
    bool replay_failed{};
    // The kept frames that are drawn (decoded), oldest first; the one shown, by its number while pinned.
    std::vector<frame_ptr> frames;
    frame_ptr shown;
    // The frame held, by number (0: follow the newest). Resuming the machine lets go of it, as does its
    // leaving the kept frames while the machine runs.
    u64 pinned{};
    bool was_paused{};
    std::vector<command_entry> entries;
    // The commands drawn: up to step (-1: all), without muted ones or hidden kinds.
    i64 step{-1};
    std::vector<u8> muted;
    u32 hidden{};
    int wireframe{}, coloring{};  // NVxx_inspector::options
    bool fog{true}, warm{true}, overlay{true};
    i64 selected{-1};
    // What was last drawn again, so a change draws it again; and when, as live frames are drawn a few
    // times a second.
    struct drawn_with {
        u64 frame{};
        i64 step{-1};
        u64 muted{};
        u32 hidden{};
        int wireframe{}, coloring{};
        bool fog{}, warm{};
        bool operator==(const drawn_with &) const = default;
    } drawn;
    clock_type::time_point drawn_at{};
    u64 muted_generation{};
    // The targets the replay holds and the one shown, and how.
    std::vector<NVxx_renderer::target_info> targets;
    NVxx_renderer::target_info viewed{};
    bool viewed_chosen{};
    int mode{};  // 0 color, 1 alpha, 2 depth, 3 stencil
    bool depth_auto{true};
    float depth_low{0.f}, depth_high{1.f};
    std::vector<u32> color, rgba;
    std::vector<float> depth;
    std::vector<u8> stencil;
    u32 width{}, height{};
    bool view_dirty{true};
    shown_image image;
    // The selected draw's positions (CPU transform), and every draw's for picking, by entry.
    std::unordered_map<size_t, std::vector<std::array<float, 4>>> positions;
    // The draws covering the pixel last picked or wheeled over (pick_x, pick_y), topmost first.
    std::vector<i64> picked;
    i64 pick_x{-1}, pick_y{-1};
    // The Texture Inspector's stages, for the draw they show.
    std::array<shown_image, 4> stage_images;
    std::array<std::string, 4> stage_labels;
    i64 stage_draw{-2};
    u64 stage_frame{};
    std::string dump_message;
    // Its machine gone (another's renderer coming): the frames and what was drawn from them go.
    void forget_frames() {
        frames.clear();
        shown.reset();
        entries.clear();
        positions.clear();
        picked.clear();
        pick_x = pick_y = -1;
        selected = -1;
        drawn = {};
        targets.clear();
    }
};

namespace {
const NVxx::graphics::draw_capture_t *selected_draw(const xbox_inspector_state &s) {
    if (s.selected < 0 || size_t(s.selected) >= s.entries.size()) return nullptr;
    return std::get_if<NVxx::graphics::draw_capture_t>(s.entries[size_t(s.selected)].command);
}

void list_commands(xbox_inspector_state &s) {
    s.entries.clear();
    s.positions.clear();
    s.picked.clear();
    s.pick_x = s.pick_y = -1;
    if (!s.shown) return;
    u32 batch_number = 0;
    for (const auto &batch : s.shown->batches) {
        const auto &work = *batch.work;
        for (size_t i = batch.first; i < batch.end; ++i) {
            command_entry entry;
            entry.command = &work.commands[i];
            entry.batch = batch_number;
            entry.category = NVxx::inspect::category_of(work.commands[i]);
            if (work.sampled_targets.size() == work.commands.size()) entry.sampled = work.sampled_targets[i];
            entry.summary = NVxx::inspect::summary(work.commands[i]);
            s.entries.push_back(std::move(entry));
        }
        ++batch_number;
    }
    if (s.muted.size() != s.entries.size()) s.muted.assign(s.entries.size(), 0);
    if (s.selected >= i64(s.entries.size())) s.selected = -1;
    if (s.step >= i64(s.entries.size())) s.step = -1;
}

bool included(const xbox_inspector_state &s, size_t index) {
    if (s.step >= 0 && i64(index) > s.step) return false;
    if (index < s.muted.size() && s.muted[index]) return false;
    return !(s.hidden & s.entries[index].category);
}

// The draw's vertex records through the CPU's reference transform: surface pixels (x, y) and depth units.
const std::vector<std::array<float, 4>> &positions_of(xbox_inspector_state &s, size_t index) {
    auto [at, added] = s.positions.try_emplace(index);
    if (!added) return at->second;
    const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(s.entries[index].command);
    if (!draw || draw->vertices.empty()) return at->second;
    at->second.reserve(draw->records);
    for (u32 record = 0; record < draw->records; ++record)
        at->second.push_back(NVxx_renderer::transform_vertex(*draw, record).position);
    return at->second;
}

// The draw's faces as vertex numbers (0 to count - 1), three a face: each part of a draw recorded with
// others as one (draw_capture_t::parts) its own primitives.
std::vector<u32> faces_of(const NVxx::graphics::draw_capture_t &draw) {
    std::vector<u32> faces;
    const auto assemble = [&](u32 from, u32 n, u32 prim) {
        NVxx::primitive_faces(prim, n, true, NVxx::flat_quads::none, [&](u32 a, u32 b, u32 c, u32) {
            faces.insert(faces.end(), {from + a, from + b, from + c});
        });
    };
    if (draw.parts.empty()) assemble(0, draw.count, draw.prim);
    else for (u32 from = 0; const auto &part : draw.parts) assemble(from, part.count, part.prim), from += part.count;
    return faces;
}

bool usable(const std::array<float, 4> &p) {
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::fabs(p[0]) < 1e5f && std::fabs(p[1]) < 1e5f;
}

// The commands of the shown frame that draw on the viewed target.
bool on_viewed(const xbox_inspector_state &s, const NVxx::graphics::render_command &command) {
    const auto &surface = NVxx::command_surface(command);
    return surface.color_offset == s.viewed.color_offset && surface.zeta_offset == s.viewed.zeta_offset;
}

// Reads back the viewed target in the chosen mode into the shown image.
void read_view(xbox_inspector_state &s, vk_context *device) {
    s.view_dirty = false;
    s.width = s.height = 0;
    auto &renderer = s.replay.renderer;
    if (s.mode <= 1) {
        if (!renderer.read_target_rgba(s.viewed, s.color)) return;
        s.width = s.viewed.width;
        s.height = s.viewed.height;
        s.rgba.resize(s.color.size());
        for (size_t i = 0; i < s.color.size(); ++i) {
            const u32 c = s.color[i];
            if (s.mode == 0) s.rgba[i] = c | 0xff000000u;
            else { const u32 a = c >> 24; s.rgba[i] = 0xff000000u | a << 16 | a << 8 | a; }
        }
    } else {
        u32 w = 0, h = 0;
        if (!renderer.read_depth_stencil(s.viewed.zeta_offset, s.viewed.zeta_pitch, s.depth, s.stencil, w, h)) return;
        s.width = w;
        s.height = h;
        s.rgba.resize(size_t(w) * h);
        if (s.mode == 2) NVxx_inspector::depth_image(s.depth, s.rgba, s.depth_low, s.depth_high, s.depth_auto);
        else NVxx_inspector::stencil_image(s.stencil, s.rgba);
    }
    s.image.show(device, "xbox-inspector", s.rgba, s.width, s.height);
}

void replay_frame(xbox_inspector_state &s, vk_context *device) {
    if (!s.shown) return;
    if (!s.replay.ready() && !s.replay_failed && !s.replay.setup(device)) s.replay_failed = true;
    if (!s.replay.ready()) return;
    NVxx_inspector::options chosen;
    chosen.last = s.step;
    chosen.muted = s.muted;
    chosen.hidden = s.hidden;
    chosen.wireframe = u32(s.wireframe);
    chosen.coloring = u32(s.coloring);
    chosen.fog = s.fog;
    // After the frame before, from the end state of the frame before that (NVxx_inspector::plan_for).
    size_t index = 0;
    while (index < s.frames.size() && s.frames[index] != s.shown) ++index;
    NVxx_inspector::plan plan = NVxx_inspector::plan_for(s.frames, index);
    if (!s.warm) {
        // Without the frame before: from its end state, where it is kept.
        plan = {};
        if (index > 0 && index < s.frames.size() && s.frames[index - 1]->number + 1 == s.shown->number &&
            s.frames[index - 1]->end_state)
            plan.seeds = s.frames[index - 1]->end_state.get();
    }
    s.replay.replay(*s.shown, plan.warm, chosen, plan.seeds ? *plan.seeds : no_seeds);
    s.targets = s.replay.targets();
    // The target chosen before, else the one the CRTC scans, else the largest.
    const auto same = [&](const NVxx_renderer::target_info &t) {
        return t.color_offset == s.viewed.color_offset && t.zeta_offset == s.viewed.zeta_offset;
    };
    if (!s.viewed_chosen || std::none_of(s.targets.begin(), s.targets.end(), same)) {
        const NVxx_renderer::target_info *best = nullptr;
        for (const auto &t : s.targets)
            if (t.color_offset == s.shown->scanned.start && (!best || t.width * t.height > best->width * best->height))
                best = &t;
        if (!best)
            for (const auto &t : s.targets)
                if (!best || u64(t.width) * t.height > u64(best->width) * best->height) best = &t;
        if (best) s.viewed = *best;
        s.viewed_chosen = false;
    } else {
        s.viewed = *std::find_if(s.targets.begin(), s.targets.end(), same);
    }
    s.view_dirty = true;
}

// The latest bytes a stage's texture held at the draw: those its batch or an earlier one in the frame
// brought, else those the frame began with.
const std::vector<u8> *texture_bytes(const NVxx_inspect_frame &frame, u32 batch, const NVxx::texture_key &key) {
    for (i64 b = i64(std::min<size_t>(batch, frame.batches.size() - 1)); b >= 0; --b)
        for (const auto &[held, bytes] : frame.batches[size_t(b)].textures)
            if (held == key && bytes) return bytes.get();
    for (const auto &[held, bytes] : frame.textures)
        if (held == key && bytes) return bytes.get();
    return nullptr;
}

void show_stage_textures(xbox_inspector_state &s, vk_context *device) {
    const auto *draw = selected_draw(s);
    if (s.stage_draw == s.selected && s.stage_frame == (s.shown ? s.shown->number : 0)) return;
    s.stage_draw = s.selected;
    s.stage_frame = s.shown ? s.shown->number : 0;
    for (u32 stage = 0; stage < 4; ++stage) {
        s.stage_labels[stage].clear();
        s.stage_images[stage].width = s.stage_images[stage].height = 0;
        if (!draw || !(draw->stages[stage].control0 & (1u << 30))) continue;
        const auto &t = draw->stages[stage];
        const NVxx::texture_layout layout = NVxx::layout_of(t);
        char label[256];
        std::snprintf(label, sizeof label, "t%u  %08x  format %02x  %ux%u%s%s  %u level%s", stage, t.offset, layout.color,
                      layout.width, layout.height, layout.cube ? " cube" : "", layout.volume ? " volume" : "",
                      layout.levels, layout.levels == 1 ? "" : "s");
        s.stage_labels[stage] = label;
        std::vector<u32> rgba;
        u32 w = layout.width, h = layout.height;
        // A stage reading a render target shows the target as the replay drew it.
        const auto &entry = s.entries[size_t(s.selected)];
        bool from_target = false;
        if ((entry.sampled >> stage) & 1)
            for (const auto &target : s.targets)
                if (target.color_offset == t.offset && s.replay.renderer.read_target_rgba(target, rgba)) {
                    w = target.width;
                    h = target.height;
                    from_target = true;
                    s.stage_labels[stage] += "  (render target, as replayed)";
                    break;
                }
        if (!from_target) {
            const std::vector<u8> *bytes = s.shown ? texture_bytes(*s.shown, entry.batch, NVxx::texture_key_of(t)) : nullptr;
            if (!bytes || !w || !h || w > 4096 || h > 4096) {
                s.stage_labels[stage] += bytes ? "" : "  (no bytes kept)";
                continue;
            }
            const bool indexed = layout.color == 0x0b;
            const size_t texels = layout.face_bytes * layout.faces;
            const u8 *palette = indexed && bytes->size() > texels ? bytes->data() + texels : nullptr;
            const u32 entries = palette ? u32((bytes->size() - texels) / 4) : 0;
            rgba.assign(size_t(w) * h, 0);
            const bool decoded = layout.volume
                ? NVxx::decode_volume_texels(layout.color, bytes->data(), w, h, 1, palette, entries,
                                             reinterpret_cast<u8 *>(rgba.data()))
                : NVxx::decode_texels(layout.color, layout.linear, layout.pitch, bytes->data(), w, h, palette, entries,
                                      reinterpret_cast<u8 *>(rgba.data()));
            if (!decoded) {
                s.stage_labels[stage] += "  (format not decoded)";
                continue;
            }
        }
        s.stage_images[stage].show(device, "xbox-inspector-texture", rgba, w, h);
    }
}
}

namespace {
// The .nvxf of a frame save_frame saved, from its message; empty if it did not.
std::filesystem::path saved_capture(const std::string &message) {
    if (message.rfind("Saved ", 0) != 0) return {};
    return message.substr(6, message.rfind(".txt") - 6) + ".nvxf";
}

// The draws (drawn, on the viewed target) whose faces cover sample (x, y), topmost first; again only for
// another pixel than last time.
void pick_draws(xbox_inspector_state &s, u32 x, u32 y) {
    if (i64(x) == s.pick_x && i64(y) == s.pick_y) return;
    s.pick_x = x;
    s.pick_y = y;
    s.picked.clear();
    for (size_t i = s.entries.size(); i-- > 0;) {
        if (!included(s, i) || !on_viewed(s, *s.entries[i].command)) continue;
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(s.entries[i].command);
        if (!draw) continue;
        const auto &positions = positions_of(s, i);
        const float px = (float(x) + 0.5f) / float(NVxx::samples_across(draw->surface_state.format));
        const float py = (float(y) + 0.5f) / float(NVxx::samples_down(draw->surface_state.format));
        const std::vector<u32> faces = faces_of(*draw);
        for (size_t f = 0; f + 2 < faces.size(); f += 3) {
            const u32 r0 = draw->record(faces[f]), r1 = draw->record(faces[f + 1]), r2 = draw->record(faces[f + 2]);
            if (r0 >= positions.size() || r1 >= positions.size() || r2 >= positions.size()) continue;
            const auto &a = positions[r0], &b = positions[r1], &c = positions[r2];
            if (!usable(a) || !usable(b) || !usable(c)) continue;
            const auto side = [&](const std::array<float, 4> &p, const std::array<float, 4> &q) {
                return (px - q[0]) * (p[1] - q[1]) - (p[0] - q[0]) * (py - q[1]);
            };
            const float d0 = side(a, b), d1 = side(b, c), d2 = side(c, a);
            const bool negative = d0 < 0 || d1 < 0 || d2 < 0, positive = d0 > 0 || d1 > 0 || d2 > 0;
            if (!(negative && positive)) {
                s.picked.push_back(i64(i));
                break;
            }
        }
    }
}
}

void imgui_emusyne_app::forget_xbox_inspector_frames() {
    if (xbox_inspector) xbox_inspector->forget_frames();
}

void imgui_emusyne_app::destroy_xbox_inspector() {
    if (!xbox_inspector) return;
    wait_gpu_idle();
    xbox_inspector->replay.teardown();
    delete xbox_inspector;
    xbox_inspector = nullptr;
}

// The frames L4 asked for, once the renderer has drawn them. The first kept frame only goes before the first saved, so
// each saved frame is drawn again after its own. Ten seconds without them gives up, for a bug report three.
void imgui_emusyne_app::take_xbox_capture(bool window_open) {
    auto &c = xbox_capture;
    const u64 finished = xbox_host_renderer->finished_job();
    std::vector<frame_ptr> frames;
    for (auto &frame : xbox_host_renderer->inspect_frames())
        if (frame->last_job() <= finished) frames.push_back(std::move(frame));
    const bool report = bug_reports.capturing();
    const u64 flips = static_cast<XBOX::core *>(fsys->sys)->gpu.guest_frames();
    if (!c.flips_before) c.flips_before = flips;
    if (frames.size() < size_t(c.wanted) + 1 && ImGui::GetTime() - c.asked_at < (report ? bug_report::capture_seconds : 10)) return;
    u32 saved = 0;
    std::string last;
    // The newest: with the inspector's window open there are older ones, kept before they were asked for.
    for (size_t index = std::max<size_t>(1, frames.size() - std::min<size_t>(frames.size(), c.wanted)); index < frames.size(); ++index, ++saved) {
        last = save_frame(*fsys, settings.ini_folder_path(), frames, index);
        std::fprintf(stderr, "[xbox-capture] %s\n", last.c_str());
    }
    if (!saved && report) {
        // A movie is often the program's own pictures, which the renderer has no part in.
        const u64 shown = flips - *c.flips_before;
        c.message = "The game drew " + std::string(frames.empty() ? "nothing" : "no more than one frame") + " for " +
                    std::to_string(bug_report::capture_seconds) + " seconds" +
                    (shown ? ", but showed " + std::to_string(shown) + " pictures, as in a movie" : " and showed no new picture");
    } else if (!saved) c.message = "Capture: no frame drawn in 10 seconds";
    else if (last.rfind("Saved ", 0) != 0) c.message = last;
    else c.message = "Captured " + std::to_string(saved) + (saved == 1 ? " frame, " : " frames, through ") +
                     std::filesystem::path(last.substr(6, last.find(".txt") - 6)).filename().string();
    (report ? c.for_report : c.by_hand) = saved_capture(last);
    ++c.finished_count;
    c.wanted = 0;
    xbox_host_renderer->inspecting.store(window_open, std::memory_order_relaxed);
    if (!window_open) xbox_host_renderer->inspect_clear();
}

void imgui_emusyne_app::render_xbox_inspector() {
    if (!device || !fsys || !fsys->sys || which != jsm::systems::XBOX || !xbox_host_renderer) return;
    managed_window *window = register_managed_window(0x5a00, mwk_debug_image, "Render Inspector", 0);
    managed_window *textures_window = register_managed_window(0x5a01, mwk_debug_image, "Texture Inspector", 0);
    managed_window *vertex_window = register_managed_window(0x5a02, mwk_debug_image, "Vertex Program", 0);
    managed_window *pixel_window = register_managed_window(0x5a03, mwk_debug_image, "Pixel Program", 0);
    const bool open = window->enabled, capturing = xbox_capture.wanted != 0;
    // The memory it may keep frames in: quarters of this computer's (the inspector_memory setting, a quarter until chosen).
    const u32 quarters = static_cast<u32>(std::clamp(settings.get<setting::inspector_memory>(), 1, 3));
    if ((open || capturing) && !xbox_host_renderer->inspecting.load(std::memory_order_relaxed))
        xbox_host_renderer->inspect_memory(host_memory_quarters(quarters));
    xbox_host_renderer->inspecting.store(open || capturing, std::memory_order_relaxed);
    if (capturing) take_xbox_capture(open);
    if (!open) {
        if (xbox_inspector && !xbox_inspector->frames.empty()) {
            xbox_host_renderer->inspect_clear();
            xbox_inspector->frames.clear();
            xbox_inspector->entries.clear();
            xbox_inspector->positions.clear();
            xbox_inspector->shown.reset();
        }
        return;
    }
    if (!xbox_inspector) xbox_inspector = new xbox_inspector_state();
    auto &s = *xbox_inspector;
    const bool paused = fsys->run_state != FSS_play;
    if (!paused && s.was_paused) s.pinned = 0;
    s.was_paused = paused;

    // The kept frames the renderer has drawn: their batches are decoded and no longer change.
    const u64 finished = xbox_host_renderer->finished_job();
    s.frames.clear();
    for (auto &frame : xbox_host_renderer->inspect_frames())
        if (frame->last_job() <= finished) s.frames.push_back(std::move(frame));
    frame_ptr want;
    if (!s.frames.empty()) {
        want = s.frames.back();
        if (s.pinned) {
            auto at = std::find_if(s.frames.begin(), s.frames.end(), [&](const frame_ptr &f) { return f->number >= s.pinned; });
            if (at != s.frames.end() && ((*at)->number == s.pinned || paused)) {
                want = *at;
                s.pinned = want->number;
            } else {
                s.pinned = 0;
            }
        }
    }
    // Live and running, the newest frame is drawn again a few times a second; otherwise whenever it changes.
    const auto now = clock_type::now();
    const bool live_wait = !paused && !s.pinned && s.shown && now - s.drawn_at < std::chrono::milliseconds(400);
    if (want != s.shown && !live_wait) {
        s.shown = want;
        list_commands(s);
    }
    const xbox_inspector_state::drawn_with wanted{s.shown ? s.shown->number : 0, s.step, s.muted_generation, s.hidden,
                                                  s.wireframe, s.coloring, s.fog, s.warm};
    if (s.shown && !(wanted == s.drawn)) {
        // Its renderer samples edges as the machine's does, before it is set up.
        if (!s.replay.ready()) s.replay.renderer.set_exact_edges(xbox_host_renderer->exact_edges);
        replay_frame(s, device);
        s.drawn = wanted;
        s.drawn_at = now;
    }
    if (s.view_dirty && s.replay.ready() && s.shown) read_view(s, device);

    ImGui::SetNextWindowSize(ImVec2(1100, 760), ImGuiCond_FirstUseEver);
    if (begin_managed_window(window, "Render Inspector##xbox")) {
        if (s.replay_failed) ImGui::TextColored(ImVec4(1, .4f, .3f, 1), "The inspector's renderer could not start.");
        {
            static const char *const shares[3] = {"a quarter", "half", "three quarters"};
            char label[80];
            std::snprintf(label, sizeof label, "Keep frames in %s of memory (%.0f GB)", shares[quarters - 1],
                          double(host_memory_quarters(quarters)) / 1073741824.0);
            ImGui::SetNextItemWidth(320);
            if (ImGui::BeginCombo("##keep", label)) {
                for (u32 q = 1; q <= 3; ++q) {
                    std::snprintf(label, sizeof label, "%s of memory (%.0f GB)", shares[q - 1],
                                  double(host_memory_quarters(q)) / 1073741824.0);
                    if (ImGui::Selectable(label, q == quarters)) {
                        settings.set<setting::inspector_memory>(static_cast<int>(q));
                        xbox_host_renderer->inspect_memory(host_memory_quarters(q));
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("The share of this computer's memory the inspector may keep frames in, its capture\n"
                                  "hotkeys' too. More keeps more frames of a heavy game.");
        }
        if (!s.shown) {
            ImGui::TextDisabled("Keeping frames from now on: the first appears once the game draws one.");
        } else {
            size_t draws = 0;
            for (const auto &e : s.entries) draws += std::holds_alternative<NVxx::graphics::draw_capture_t>(*e.command);
            u64 kept_bytes = 0;
            for (const auto &f : s.frames) kept_bytes += f->bytes;
            ImGui::Text("Frame %llu  |  %zu batches  |  %zu commands, %zu draws  |  scanned %08x  |  %zu frames kept (%.0f MB)",
                        static_cast<unsigned long long>(s.shown->number), s.shown->batches.size(), s.entries.size(), draws,
                        s.shown->scanned.start, s.frames.size(), double(kept_bytes) / 1048576.0);
            {
                size_t index = 0;
                while (index < s.frames.size() && s.frames[index] != s.shown) ++index;
                const NVxx_inspector::plan plan = NVxx_inspector::plan_for(s.frames, index);
                if (plan.seeds && !plan.seeds->empty()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("|  %zu target%s from earlier frames", plan.seeds->size(),
                                        plan.seeds->size() == 1 ? "" : "s");
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Targets the replay samples before drawing them (a reflection drawn once, a water\n"
                                          "simulation's last step): they start as the renderer held them when the frame\n"
                                          "before the replay's first one ended.");
                }
            }
            // History: back through the kept frames; the newest follows the machine.
            const int newest = s.frames.empty() ? 0 : int(s.frames.size()) - 1;
            int at = newest;
            for (int i = 0; i <= newest; ++i)
                if (s.frames[size_t(i)] == s.shown) at = i;
            const auto go = [&](int index) {
                index = std::clamp(index, 0, newest);
                s.pinned = index == newest && !paused ? 0 : s.frames[size_t(index)]->number;
            };
            if (ImGui::Button("|<")) go(0);
            ImGui::SameLine();
            if (ImGui::Button("<<")) go(at - 10);
            ImGui::SameLine();
            if (ImGui::ArrowButton("##older", ImGuiDir_Left)) go(at - 1);
            ImGui::SameLine();
            // Oldest at the left, newest at the right, as the arrows go.
            ImGui::SetNextItemWidth(240);
            int index = at;
            char shown_as[64];
            if (newest - at) std::snprintf(shown_as, sizeof shown_as, "frame %llu, %d back",
                                           static_cast<unsigned long long>(s.shown->number), newest - at);
            else std::snprintf(shown_as, sizeof shown_as, "frame %llu, newest", static_cast<unsigned long long>(s.shown->number));
            if (ImGui::SliderInt("##history", &index, 0, newest, shown_as, ImGuiSliderFlags_NoInput)) go(index);
            ImGui::SameLine();
            if (ImGui::ArrowButton("##newer", ImGuiDir_Right)) go(at + 1);
            ImGui::SameLine();
            if (ImGui::Button(">>")) go(at + 10);
            ImGui::SameLine();
            if (ImGui::Button("Live")) s.pinned = 0;
            ImGui::SameLine();
            ImGui::TextDisabled(paused ? "(paused)" : s.pinned ? "(held until it leaves the kept frames)" : "(live)");

            // Stepping through the commands.
            const i64 last = i64(s.entries.size()) - 1;
            if (ImGui::Button("First")) s.step = 0;
            ImGui::SameLine();
            if (ImGui::Button("Prev")) s.step = s.step < 0 ? last : std::max<i64>(0, s.step - 1);
            ImGui::SameLine();
            if (ImGui::Button("Next")) s.step = s.step < 0 ? -1 : s.step >= last ? -1 : s.step + 1;
            ImGui::SameLine();
            if (ImGui::Button("All")) s.step = -1;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(260);
            int step = int(s.step);
            if (ImGui::SliderInt("##step", &step, -1, int(last), step < 0 ? "all commands" : "through #%d")) s.step = step;
            ImGui::SameLine();
            if (ImGui::Button("Step to selected") && s.selected >= 0) s.step = s.selected;
            ImGui::SetNextItemWidth(170);
            ImGui::Combo("##wireframe", &s.wireframe, "Faces\0Wireframe\0Wireframe over image\0");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(170);
            ImGui::Combo("##coloring", &s.coloring, "Own colors\0False color by draw\0False color by kind\0");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("By kind: opaque blue, blended yellow, depth only gray, stencil incrementing red,\n"
                                  "stencil decrementing magenta, stencil tested green. Each draw is one flat color,\n"
                                  "written whatever its color mask, so color-masked passes (shadow volumes) show.");
            ImGui::SameLine();
            ImGui::Checkbox("Fog", &s.fog);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Off: every draw as if its fog were disabled (fog factor 1), here and in the\n"
                                  "frame drawn before it. Fog the game drew itself (fog-colored geometry) stays.");
            ImGui::SameLine();
            ImGui::Checkbox("Outline selected", &s.overlay);
            ImGui::SameLine();
            ImGui::Checkbox("Draw the frame before first", &s.warm);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Targets a frame carries over from the last (render-to-texture, accumulation)\n"
                                  "start as the frame before left them, not empty.");
            ImGui::SameLine();
            if (ImGui::Button("Unmute all")) {
                std::fill(s.muted.begin(), s.muted.end(), 0);
                ++s.muted_generation;
            }
            ImGui::SameLine();
            if (ImGui::Button("Save frame")) {
                size_t index = 0;
                while (index < s.frames.size() && s.frames[index] != s.shown) ++index;
                if (index < s.frames.size()) {
                    s.dump_message = save_frame(*fsys, settings.ini_folder_path(), s.frames, index);
                    xbox_capture.by_hand = saved_capture(s.dump_message);
                }
                std::fprintf(stderr, "[xbox-inspector] %s\n", s.dump_message.c_str());
            }
            if (!s.dump_message.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", s.dump_message.c_str());
            }
            // The kinds shown.
            ImGui::TextUnformatted("Show:");
            for (u32 bit = 1; bit < (1u << NVxx::inspect::category_count); bit <<= 1) {
                if (bit == NVxx::inspect::reports) continue;
                ImGui::SameLine();
                bool shown_kind = !(s.hidden & bit);
                if (ImGui::Checkbox(NVxx::inspect::category_name(bit), &shown_kind)) s.hidden ^= bit;
            }

            // The buffer shown.
            ImGui::SetNextItemWidth(420);
            char preview[160];
            std::snprintf(preview, sizeof preview, "color %08x / zeta %08x  %ux%u  format %02x%s", s.viewed.color_offset,
                          s.viewed.zeta_offset, s.viewed.width, s.viewed.height, s.viewed.format,
                          s.viewed.color_offset == s.shown->scanned.start ? "  (scanned)" : "");
            if (ImGui::BeginCombo("##target", preview)) {
                for (const auto &t : s.targets) {
                    char label[160];
                    std::snprintf(label, sizeof label, "color %08x / zeta %08x  %ux%u  format %02x%s", t.color_offset,
                                  t.zeta_offset, t.width, t.height, t.format,
                                  t.color_offset == s.shown->scanned.start ? "  (scanned)" : "");
                    if (ImGui::Selectable(label, t == s.viewed)) {
                        s.viewed = t;
                        s.viewed_chosen = true;
                        s.view_dirty = true;
                        s.positions.clear();
                        s.picked.clear();
                        s.pick_x = s.pick_y = -1;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            int mode = s.mode;
            ImGui::RadioButton("Color", &mode, 0);
            ImGui::SameLine();
            ImGui::RadioButton("Alpha", &mode, 1);
            ImGui::SameLine();
            ImGui::RadioButton("Depth", &mode, 2);
            ImGui::SameLine();
            ImGui::RadioButton("Stencil", &mode, 3);
            if (mode != s.mode) {
                s.mode = mode;
                s.view_dirty = true;
            }
            if (s.mode == 2) {
                ImGui::SameLine();
                if (ImGui::Checkbox("Auto range", &s.depth_auto)) s.view_dirty = true;
                if (!s.depth_auto) {
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(220);
                    if (ImGui::DragFloatRange2("##depth", &s.depth_low, &s.depth_high, 0.0005f, 0.f, 1.f, "%.5f", "%.5f"))
                        s.view_dirty = true;
                } else {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%.5f .. %.5f", s.depth_low, s.depth_high);
                }
            }

            // The image, and beside it the commands.
            const float list_width = std::max(360.f, ImGui::GetContentRegionAvail().x * 0.42f);
            const float image_width = std::max(200.f, ImGui::GetContentRegionAvail().x - list_width - 8.f);
            const float details_height = 230.f;
            const float pane_height = std::max(200.f, ImGui::GetContentRegionAvail().y - details_height);
            ImGui::BeginChild("##image", ImVec2(image_width, pane_height), ImGuiChildFlags_None,
                              ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (s.image.texture && s.width && s.height) {
                const float scale = std::min(image_width / float(s.width), pane_height / float(s.height));
                const ImVec2 size(float(s.width) * scale, float(s.height) * scale);
                const ImVec2 origin = ImGui::GetCursorScreenPos();
                ImGui::Image(s.image.texture->for_image(), size);
                ImDrawList *draw_list = ImGui::GetWindowDrawList();
                // The selected draw's faces over it, where it draws on this target.
                if (s.overlay && s.selected >= 0 && size_t(s.selected) < s.entries.size() &&
                    on_viewed(s, *s.entries[size_t(s.selected)].command))
                    if (const auto *draw = selected_draw(s)) {
                        const auto &positions = positions_of(s, size_t(s.selected));
                        const float across = float(NVxx::samples_across(draw->surface_state.format));
                        const float down = float(NVxx::samples_down(draw->surface_state.format));
                        const auto screen = [&](u32 vertex) {
                            const auto &p = positions[draw->record(vertex)];
                            return ImVec2(origin.x + p[0] * across * scale, origin.y + p[1] * down * scale);
                        };
                        const auto valid = [&](u32 vertex) {
                            const u32 record = draw->record(vertex);
                            return record < positions.size() && usable(positions[record]);
                        };
                        const std::vector<u32> faces = faces_of(*draw);
                        draw_list->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
                        const ImU32 color = IM_COL32(255, 230, 0, 220);
                        for (size_t f = 0; f + 2 < faces.size() && f < 3 * 20000; f += 3) {
                            if (!valid(faces[f]) || !valid(faces[f + 1]) || !valid(faces[f + 2])) continue;
                            const ImVec2 a = screen(faces[f]), b = screen(faces[f + 1]), c = screen(faces[f + 2]);
                            draw_list->AddTriangle(a, b, c, color, 1.f);
                        }
                        if (faces.empty())  // lines and points
                            for (u32 v = 0; v + 1 < draw->count; ++v)
                                if (valid(v) && valid(v + 1)) draw_list->AddLine(screen(v), screen(v + 1), color);
                        draw_list->PopClipRect();
                    }
                // The pixel under the mouse, and a click picks the draws covering it.
                if (ImGui::IsItemHovered()) {
                    const ImVec2 mouse = ImGui::GetIO().MousePos;
                    const u32 x = u32(std::clamp((mouse.x - origin.x) / scale, 0.f, float(s.width - 1)));
                    const u32 y = u32(std::clamp((mouse.y - origin.y) / scale, 0.f, float(s.height - 1)));
                    const size_t at_pixel = size_t(y) * s.width + x;
                    // A click lists the draws covering the pixel; the wheel steps through them, up toward the
                    // topmost and down beneath it.
                    const bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
                    const float wheel = ImGui::GetIO().MouseWheel;
                    if (clicked || wheel != 0.f) pick_draws(s, x, y);
                    if (clicked && !s.picked.empty()) {
                        s.selected = s.picked.front();
                        if (s.picked.size() > 1) ImGui::OpenPopup("##picked");
                    } else if (wheel != 0.f && !s.picked.empty()) {
                        const auto at = std::find(s.picked.begin(), s.picked.end(), s.selected);
                        i64 position = at == s.picked.end() ? -1 : i64(at - s.picked.begin());
                        position = std::clamp<i64>(position + (wheel < 0.f ? 1 : -1), 0, i64(s.picked.size()) - 1);
                        s.selected = s.picked[size_t(position)];
                    }
                    // The pixel's value, and which of the draws there is selected.
                    char tip[160] = "";
                    if (s.mode <= 1 && at_pixel < s.color.size()) {
                        const u32 c = s.color[at_pixel];
                        std::snprintf(tip, sizeof tip, "%u, %u  RGBA %u %u %u %u", x, y, c & 0xff, (c >> 8) & 0xff,
                                      (c >> 16) & 0xff, c >> 24);
                    } else if (s.mode >= 2 && at_pixel < s.depth.size()) {
                        std::snprintf(tip, sizeof tip, "%u, %u  depth %.7f (%u)  stencil %u", x, y, s.depth[at_pixel],
                                      u32(double(s.depth[at_pixel]) * 16777215.0 + 0.5), s.stencil[at_pixel]);
                    }
                    std::string text = tip;
                    if (!s.picked.empty() && i64(x) == s.pick_x && i64(y) == s.pick_y)
                        if (const auto at = std::find(s.picked.begin(), s.picked.end(), s.selected); at != s.picked.end()) {
                            std::snprintf(tip, sizeof tip, "\ndraw %zu of %zu here: #%lld (the wheel steps through them)",
                                          size_t(at - s.picked.begin()) + 1, s.picked.size(),
                                          static_cast<long long>(s.selected));
                            text += tip;
                        }
                    if (!text.empty()) ImGui::SetTooltip("%s", text.c_str());
                }
                if (ImGui::BeginPopup("##picked")) {
                    ImGui::TextDisabled("Draws covering the pixel, topmost first");
                    for (i64 index : s.picked) {
                        char label[300];
                        std::snprintf(label, sizeof label, "#%lld  %s", static_cast<long long>(index),
                                      s.entries[size_t(index)].summary.c_str());
                        if (ImGui::Selectable(label, index == s.selected)) s.selected = index;
                    }
                    ImGui::EndPopup();
                }
            } else {
                ImGui::TextDisabled(s.replay.ready() ? "Nothing drawn on this target." : "Starting the inspector's renderer...");
            }
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("##commands", ImVec2(0, pane_height), ImGuiChildFlags_Borders);
            if (ImGui::BeginTable("##command_table", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                                            ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 26);
                ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 44);
                ImGui::TableSetupColumn("Command", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                static i64 scrolled_to = -1;
                ImGuiListClipper clipper;
                clipper.Begin(int(s.entries.size()));
                if (s.selected >= 0 && s.selected != scrolled_to) clipper.IncludeItemByIndex(int(s.selected));
                while (clipper.Step())
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const size_t i = size_t(row);
                        ImGui::TableNextRow();
                        ImGui::PushID(row);
                        ImGui::TableNextColumn();
                        bool on = !s.muted[i];
                        if (ImGui::Checkbox("##on", &on)) {
                            s.muted[i] = !on;
                            ++s.muted_generation;
                        }
                        ImGui::TableNextColumn();
                        ImGui::Text("%zu", i);
                        ImGui::TableNextColumn();
                        const bool dim = !included(s, i);
                        if (dim) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                        if (ImGui::Selectable(s.entries[i].summary.c_str(), s.selected == i64(i),
                                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                            s.selected = i64(i);
                        if (dim) ImGui::PopStyleColor();
                        if (s.selected == i64(i) && scrolled_to != s.selected) {
                            ImGui::SetScrollHereY(0.5f);
                            scrolled_to = s.selected;
                        }
                        ImGui::PopID();
                    }
                ImGui::EndTable();
            }
            ImGui::EndChild();
            // The selected command's state.
            ImGui::BeginChild("##details", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
            if (s.selected >= 0 && size_t(s.selected) < s.entries.size()) {
                const auto &entry = s.entries[size_t(s.selected)];
                ImGui::Text("#%lld  batch %u  %s", static_cast<long long>(s.selected), entry.batch,
                            NVxx::inspect::category_name(entry.category));
                const std::string text = NVxx::inspect::describe(*entry.command);
                ImGui::TextUnformatted(text.c_str());
                if (const auto *draw = selected_draw(s); draw && !draw->vertices.empty()) {
                    const auto &positions = positions_of(s, size_t(s.selected));
                    const u32 shown = std::min<u32>(draw->count, 64);
                    for (u32 v = 0; v < shown; ++v) {
                        const u32 record = draw->record(v);
                        const auto in = draw->attribute(0, record);
                        const auto p = record < positions.size() ? positions[record] : std::array<float, 4>{};
                        ImGui::Text("v%-3u r%-5u in (%g %g %g %g)  ->  (%g %g %g %g)", v, record, in[0], in[1], in[2], in[3],
                                    p[0], p[1], p[2], p[3]);
                    }
                    if (draw->count > shown) ImGui::TextDisabled("... %u more", draw->count - shown);
                }
            } else {
                ImGui::TextDisabled("Select a command in the list, or click the image to pick the draws there.");
            }
            ImGui::EndChild();
        }
    }
    ImGui::End();

    if (textures_window->enabled) {
        show_stage_textures(s, device);
        ImGui::SetNextWindowSize(ImVec2(560, 600), ImGuiCond_FirstUseEver);
        if (begin_managed_window(textures_window, "Texture Inspector##xbox")) {
            if (!selected_draw(s)) ImGui::TextDisabled("Select a draw in the Render Inspector.");
            bool any = false;
            for (u32 stage = 0; stage < 4; ++stage) {
                if (s.stage_labels[stage].empty()) continue;
                any = true;
                ImGui::TextUnformatted(s.stage_labels[stage].c_str());
                const auto &image = s.stage_images[stage];
                if (image.texture && image.width && image.height) {
                    const float scale = std::min(1.f, std::min(ImGui::GetContentRegionAvail().x, 512.f) / float(image.width));
                    ImGui::Image(image.texture->for_image(), ImVec2(float(image.width) * scale, float(image.height) * scale));
                }
            }
            if (selected_draw(s) && !any) ImGui::TextDisabled("The draw samples no texture.");
        }
        ImGui::End();
    }
    if (vertex_window->enabled) {
        ImGui::SetNextWindowSize(ImVec2(620, 640), ImGuiCond_FirstUseEver);
        if (begin_managed_window(vertex_window, "Vertex Program##xbox")) {
            if (const auto *draw = selected_draw(s)) {
                if (draw->execution_mode && draw->program) {
                    ImGui::Text("Program from instruction %u (draw #%lld)", draw->prog_start, static_cast<long long>(s.selected));
                    ImGui::TextUnformatted(NVxx::inspect::disassemble(*draw->program, draw->prog_start).c_str());
                } else {
                    ImGui::Text("Fixed function (draw #%lld)", static_cast<long long>(s.selected));
                    ImGui::TextUnformatted(NVxx::inspect::fixed_function(*draw).c_str());
                }
                if (draw->constants && ImGui::CollapsingHeader("Constants (c0 is Direct3D's c-96)"))
                    ImGui::TextUnformatted(NVxx::inspect::constants(*draw->constants).c_str());
            } else {
                ImGui::TextDisabled("Select a draw in the Render Inspector.");
            }
        }
        ImGui::End();
    }
    if (pixel_window->enabled) {
        ImGui::SetNextWindowSize(ImVec2(720, 480), ImGuiCond_FirstUseEver);
        if (begin_managed_window(pixel_window, "Pixel Program##xbox")) {
            if (const auto *draw = selected_draw(s)) {
                ImGui::Text("Draw #%lld", static_cast<long long>(s.selected));
                ImGui::TextUnformatted(NVxx::inspect::fragment_program(*draw).c_str());
            } else {
                ImGui::TextDisabled("Select a draw in the Render Inspector.");
            }
        }
        ImGui::End();
    }
}
#else
void imgui_emusyne_app::take_xbox_capture(bool) {}
void imgui_emusyne_app::render_xbox_inspector() {}
void imgui_emusyne_app::destroy_xbox_inspector() {}
void imgui_emusyne_app::forget_xbox_inspector_frames() {}
#endif
