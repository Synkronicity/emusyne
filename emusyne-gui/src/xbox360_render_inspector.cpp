#include "build.h"
#include "emusyne_build_config.h"
#include "application.h"

#if EMUSYNE_HAS_CORE(xbox360) && defined(JSM_VULKAN)
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "my_texture.h"
#include "render/host_display.h"
#include "render/vk_context.h"
#include "render/xenos_host_renderer_vk.h"
#include "render/xenos_replay_vk.h"
#include "../vendor/stb_image_write.h"
#include "system/xbox360/xbox360_bus.h"

// The Xbox 360's Render Inspector. Capture asks the machine for a dump of the next frames
// (XENOS::core::request_capture: each draw packet's inputs, with EDRAM's seeds as the first frame
// began) into the game's inspector folder; a capture chosen here is drawn again on a command
// processor and renderer of their own, on a thread of their own (xenos_replay_vk.h), and each frame's
// picture shown: as drawn, or with draws of many triangles as their edges. headless's xenos-replay
// draws the same files.
namespace {
namespace fs = std::filesystem;

// A shown image: an RGBA texture remade when its size changes.
struct x360_shown_image {
    std::unique_ptr<my_texture> texture;
    u32 width{}, height{};
    void show(vk_context *device, const std::vector<u32> &rgba, u32 w, u32 h) {
        if (!w || !h || rgba.size() < size_t(w) * h) return;
        if (!texture || width != w || height != h) {
            if (texture) vkDeviceWaitIdle(device->device);  // a frame in flight may sample the old one
            texture = std::make_unique<my_texture>();
            texture->setup(device, "x360-inspector", w, h);
            width = w;
            height = h;
        }
        texture->upload_data(const_cast<u32 *>(rgba.data()), rgba.size() * 4, w, h);
    }
};

// A picture the replay made: a resolve's destination (8:8:8:8), or a frame's picture as shown.
struct x360_picture {
    std::string label;
    bool front{};
    u32 width{}, height{};
    std::vector<u32> rgba;
};

// A capture's pictures as the window showed them, written beside it (<capture>_shown1.png, ...): what the live run made of them,
// to compare a replay's with. Each by the flip that showed it.
struct x360_live_pictures {
    static constexpr size_t MOST = 8;
    std::vector<x360_picture> pictures;
    u64 sequence{}, flips{};
    std::thread writer;
    ~x360_live_pictures() { if (writer.joinable()) writer.join(); }
    void start() { pictures.clear(), sequence = flips = 0; }
    // From the flip `first` (0: not known yet) on, `count` of them.
    void look(xenos_host_renderer &renderer, u64 first, u32 count) {
        if (!first || all(first, count)) return;
        host_shown_display shown;
        if (!renderer.acquire_display(shown)) return;
        if (shown.sequence != sequence) {
            sequence = shown.sequence;
            x360_picture p;
            // (One is composed at each scan-out in some modes, the game's picture new or not.)
            if (shown.flips >= first && shown.flips < first + count && shown.flips != flips && renderer.read_display(shown.slot, p.rgba, p.width, p.height)) {
                flips = shown.flips;
                p.label = std::to_string(flips - first + 1);
                if (pictures.size() >= MOST) pictures.erase(pictures.begin());
                pictures.push_back(std::move(p));
            } else if (shown.flips >= first + count) {
                flips = shown.flips; // (the last ones skipped by the window)
            }
        }
        renderer.release_display(shown.slot);
    }
    [[nodiscard]] bool all(u64 first, u32 count) const { return flips + 1 >= first + count; }
    void write(const fs::path &capture) {
        if (writer.joinable()) writer.join();
        writer = std::thread([base = fs::path(capture).replace_extension().string(), all = std::move(pictures)] {
            for (size_t i = 0; i < all.size(); ++i) {
                const std::string path = base + "_shown" + all[i].label + ".png";
                if (!stbi_write_png(path.c_str(), static_cast<int>(all[i].width), static_cast<int>(all[i].height), 4, all[i].rgba.data(),
                                    static_cast<int>(all[i].width * 4)))
                    std::fprintf(stderr, "[x360-capture] %s could not be written\n", path.c_str());
            }
        });
        start();
    }
};

// A capture drawn again on its own thread: its pictures as they come, and how it went.
struct x360_replay_job {
    std::thread thread;
    std::atomic<bool> cancel{false}, done{false};
    std::mutex lock;
    std::vector<x360_picture> pictures;
    std::string status;
    ~x360_replay_job() {
        cancel = true;
        if (thread.joinable()) thread.join();
    }
};
}  // namespace

struct x360_inspector_state {
    int frames{1};
    // The machine's captures counted when this one was asked (XENOS::core::capture_finished).
    bool capturing{};
    u64 capture_seen{};
    u32 capture_frames{};
    double capture_ended{}; // the machine has counted it: its last pictures are on their way to the window
    bool by_hotkey{};      // the capture running is a hotkey's: how it went is the console menu's note too
    x360_live_pictures live;
    const void *machine{}; // the one all this is of: another game's starts afresh
    std::string message;
    // The captures in the game's inspector folder, newest first; the one chosen.
    fs::path folder;
    std::vector<fs::path> captures;
    double listed_at{-100.0};
    fs::path chosen;
    bool wireframe{}, seeds{true};
    // The replay running or done, and what it was asked for (a change draws it again).
    std::unique_ptr<x360_replay_job> job;
    std::string replayed;
    // The picture shown; chosen by hand (else the last front buffer, or the last frame's picture,
    // once the replay is done).
    size_t shown{};
    bool shown_chosen{};
    size_t uploaded{~size_t{0}};
    x360_shown_image image;
};

namespace {
void list_captures(x360_inspector_state &s) {
    s.captures.clear();
    std::error_code ec;
    if (s.folder.empty() || !fs::is_directory(s.folder, ec)) return;
    for (const auto &entry : fs::directory_iterator(s.folder, ec))
        if (entry.path().extension() == ".x3d") s.captures.push_back(entry.path());
    std::sort(s.captures.begin(), s.captures.end(), [](const fs::path &a, const fs::path &b) {
        std::error_code e1, e2;
        return fs::last_write_time(a, e1) > fs::last_write_time(b, e2);
    });
}

void start_replay(x360_inspector_state &s) {
    s.job.reset();  // a replay running stops first
    s.shown = 0;
    s.shown_chosen = false;
    s.uploaded = ~size_t{0};
    s.replayed = s.chosen.string() + (s.wireframe ? "|wire" : "") + (s.seeds ? "|seeds" : "");
    if (s.chosen.empty()) return;
    auto job = std::make_unique<x360_replay_job>();
    x360_replay_job *j = job.get();
    xenos_replay_options o;
    o.dump = s.chosen.string();
    o.seeds = s.seeds;
    o.wireframe = s.wireframe;
    o.cancel = &j->cancel;
    o.frame_done = [j](u64 frame, u32 width, u32 height, const std::vector<u32> &rgba) {
        char label[96];
        std::snprintf(label, sizeof label, "frame %llu: its picture (%ux%u)", static_cast<unsigned long long>(frame), width, height);
        std::lock_guard guard(j->lock);
        j->pictures.push_back({label, false, width, height, rgba});
    };
    o.resolve_done = [j](size_t event, u64 frame, u32 address, u32 width, u32 height, bool front, const std::vector<u32> &rgba) {
        char label[128];
        std::snprintf(label, sizeof label, "frame %llu, event %zu: resolve into %08x, %ux%u%s", static_cast<unsigned long long>(frame),
                      event, address, width, height, front ? " (the front buffer)" : "");
        std::lock_guard guard(j->lock);
        j->pictures.push_back({label, front, width, height, rgba});
    };
    {
        std::lock_guard guard(j->lock);
        j->status = "Drawing it again...";
    }
    j->thread = std::thread([j, o] {
        xenos_replay_summary summary;
        std::string error;
        const int status = xenos_replay_run(o, summary, error);
        char line[512];
        if (status == 1)
            std::snprintf(line, sizeof line, "Could not draw it: %s", error.c_str());
        else
            std::snprintf(line, sizeof line, "%llu draws, %llu resolves over %llu frames%s%s%s",
                          static_cast<unsigned long long>(summary.draws), static_cast<unsigned long long>(summary.resolves),
                          static_cast<unsigned long long>(summary.frames),
                          summary.seeded ? "; EDRAM as the capture began" : "; EDRAM from zeros (no seeds)",
                          summary.stopped.empty() ? "" : "; stopped at ", summary.stopped.c_str());
        std::lock_guard guard(j->lock);
        j->status = line;
        j->done = true;
    });
    s.job = std::move(job);
}
}  // namespace

void imgui_emusyne_app::destroy_x360_inspector() {
    if (!x360_inspector) return;
    x360_inspector->job.reset();
    wait_gpu_idle();
    delete x360_inspector;
    x360_inspector = nullptr;
}

void imgui_emusyne_app::render_x360_inspector() {
    if (!device || !fsys || !fsys->sys || which != jsm::systems::XBOX360) return;
    managed_window *window = register_managed_window(0x5a10, mwk_debug_image, "Render Inspector", 0);
    if (!window->enabled && !xbox_capture.wanted && !(x360_inspector && x360_inspector->capturing)) return;
    if (x360_inspector && x360_inspector->machine != fsys->sys) destroy_x360_inspector();
    if (!x360_inspector) x360_inspector = new x360_inspector_state();
    auto &s = *x360_inspector;
    s.machine = fsys->sys;
    auto &cp = static_cast<XBOX360::core *>(fsys->sys)->xenos_gpu.cp;
    const fs::path root = fs::path(settings.ini_folder_path()) / "inspector";
    if (s.folder.empty()) s.folder = fsys->game_folder(root.string());

    const auto capture = [&](u32 frames) {
        const std::string base = fsys->numbered_dump_base(root.string(), {".x3d"});
        s.capture_seen = cp.capture_finished.load(std::memory_order_acquire);
        s.capture_frames = frames, s.capture_ended = 0;
        s.live.start();
        return s.capturing = cp.request_capture((base + ".x3d").c_str(), frames, true);
    };
    // The capture hotkeys (xbox_capture): the note goes up as they are pressed, and says how it went.
    const auto note = [&](std::string message) {
        std::fprintf(stderr, "[x360-capture] %s\n", message.c_str());
        xbox_capture.message = std::move(message);
        ++xbox_capture.finished_count;
        xbox_capture.wanted = 0;
    };
    if (xbox_capture.wanted && !s.by_hotkey) {
        if (s.capturing) note("A capture is running already");
        else if (capture(xbox_capture.wanted)) s.by_hotkey = true;
        else note("A capture is running already");
    }

    const u64 flip = cp.capture_flip.load(std::memory_order_acquire);
    if (s.capturing && x360_host_renderer) s.live.look(*x360_host_renderer, flip, s.capture_frames);
    // A capture asked for: done once the machine counts it, and its pictures have been shown (or a second later).
    const bool counted = s.capturing && cp.capture_finished.load(std::memory_order_acquire) != s.capture_seen;
    if (counted && !s.capture_ended) s.capture_ended = ImGui::GetTime();
    if (counted && (!x360_host_renderer || !flip || cp.capture_failed.load(std::memory_order_relaxed) || s.live.all(flip, s.capture_frames) ||
                    ImGui::GetTime() > s.capture_ended + 1)) {
        s.capturing = false;
        const std::string result = cp.capture_result;
        if (cp.capture_failed.load(std::memory_order_relaxed)) {
            s.message = "Capture failed: " + result;
        } else {
            s.message = "Captured " + fs::path(result).filename().string();
            s.chosen = result;
            s.live.write(result);
        }
        s.listed_at = -100.0;
        if (s.by_hotkey) note(s.message);
        s.by_hotkey = false;
    } else if (s.by_hotkey && xbox_capture.wanted && ImGui::GetTime() - xbox_capture.asked_at > 10) {
        // It stays asked for: the first frame drawn is captured, and the note comes then.
        note("Capture: no frame drawn in 10 seconds; the next one will be captured");
    }
    if (ImGui::GetTime() - s.listed_at > 2.0) {
        list_captures(s);
        s.listed_at = ImGui::GetTime();
    }
    if (!window->enabled) return;
    const std::string wanted = s.chosen.string() + (s.wireframe ? "|wire" : "") + (s.seeds ? "|seeds" : "");
    if (!s.chosen.empty() && wanted != s.replayed) start_replay(s);

    // The pictures so far; the one shown uploaded when it changes.
    std::string status;
    std::vector<std::string> labels;
    bool done = true;
    if (s.job) {
        std::lock_guard guard(s.job->lock);
        status = s.job->status;
        done = s.job->done.load();
        for (const auto &p : s.job->pictures) labels.push_back(p.label);
        if (!s.job->pictures.empty()) {
            if (!s.shown_chosen) {
                // The last front buffer, else the last frame's picture, else the newest.
                const auto &ps = s.job->pictures;
                size_t pick = ps.size() - 1;
                for (size_t i = ps.size(); i-- > 0;)
                    if (ps[i].front) { pick = i; break; }
                if (!ps[pick].front)
                    for (size_t i = ps.size(); i-- > 0;)
                        if (ps[i].label.find(": its picture") != std::string::npos) { pick = i; break; }
                s.shown = pick;
            }
            s.shown = std::min(s.shown, s.job->pictures.size() - 1);
            if (s.uploaded != s.shown) {
                const auto &p = s.job->pictures[s.shown];
                s.image.show(device, p.rgba, p.width, p.height);
                s.uploaded = s.shown;
            }
        }
    }

    ImGui::SetNextWindowSize(ImVec2(1000, 720), ImGuiCond_FirstUseEver);
    if (begin_managed_window(window, "Render Inspector##x360")) {
        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("frames", &s.frames);
        s.frames = std::clamp(s.frames, 1, 60);
        ImGui::SameLine();
        ImGui::BeginDisabled(s.capturing);
        if (ImGui::Button(s.capturing ? "Capturing..." : "Capture")) {
            if (capture(static_cast<u32>(s.frames))) {
                s.message = "Capturing the next " + std::to_string(s.frames) + (s.frames == 1 ? " frame" : " frames") +
                            " (the machine must be running)";
            } else {
                s.message = "A capture is running already";
            }
        }
        ImGui::EndDisabled();
        if (!s.message.empty()) {
            ImGui::SameLine();
            ImGui::TextUnformatted(s.message.c_str());
        }

        // The captures, newest first.
        ImGui::SetNextItemWidth(420);
        const std::string label = s.chosen.empty() ? std::string("Choose a capture") : s.chosen.filename().string();
        if (ImGui::BeginCombo("##captures", label.c_str())) {
            for (const auto &c : s.captures) {
                const bool seeded = fs::exists(fs::path(c).concat(".seeds"));
                const std::string name = c.filename().string() + (seeded ? "" : "  (no seeds)");
                if (ImGui::Selectable(name.c_str(), c == s.chosen)) s.chosen = c;
            }
            if (s.captures.empty()) ImGui::TextDisabled("None yet in %s", s.folder.string().c_str());
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::Checkbox("Wireframe", &s.wireframe);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Draws of more than six vertices as their triangles' edges; screen quads (post-processing) whole");
        ImGui::SameLine();
        ImGui::Checkbox("EDRAM as captured", &s.seeds);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Start from the render targets' pixels as the capture began (its .seeds), else from zeros");
        ImGui::SameLine();
        if (ImGui::Button("Draw again")) s.replayed.clear();

        if (!status.empty()) ImGui::TextUnformatted(status.c_str());
        if (!labels.empty()) {
            // Every resolve's picture in order, and each frame's as shown.
            const size_t last = labels.size() - 1;
            if (ImGui::Button("<")) s.shown = s.shown ? s.shown - 1 : 0, s.shown_chosen = true;
            ImGui::SameLine();
            if (ImGui::Button(">")) s.shown = std::min(last, s.shown + 1), s.shown_chosen = true;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(520);
            if (ImGui::BeginCombo("##pictures", labels[std::min(s.shown, last)].c_str(), ImGuiComboFlags_HeightLarge)) {
                for (size_t i = 0; i < labels.size(); ++i)
                    if (ImGui::Selectable((labels[i] + "##" + std::to_string(i)).c_str(), i == s.shown)) s.shown = i, s.shown_chosen = true;
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%zu of %zu", std::min(s.shown, last) + 1, labels.size());
        } else if (!done) {
            ImGui::TextDisabled("No picture drawn yet.");
        }
        if (s.image.texture && s.image.width && s.image.height && !labels.empty()) {
            const ImVec2 room = ImGui::GetContentRegionAvail();
            const float scale = std::max(0.05f, std::min(room.x / float(s.image.width), room.y / float(s.image.height)));
            ImGui::Image(s.image.texture->for_image(false), ImVec2(float(s.image.width) * scale, float(s.image.height) * scale));
        }
    }
    ImGui::End();
}
#else
void imgui_emusyne_app::render_x360_inspector() {}
void imgui_emusyne_app::destroy_x360_inspector() {}
#endif
