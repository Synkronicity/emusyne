#pragma once

#ifdef JSM_VULKAN
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>
#include "component/gpu/coherence/host_copies.h"
#include "render/dc_gpu_renderer_vk.h"
#include "render/host_display.h"
#include "render/render_worker.h"

struct vk_context;

struct dc_render_worker : render_worker<dc_gpu_renderer> {
    dc_render_worker() : render_worker(4) {}
    bool start(vk_context *context);
    ~dc_render_worker() { stop(); }
};
extern template struct render_worker<dc_gpu_renderer>;

struct dc_host_renderer {
    ~dc_host_renderer();
    bool attach(DREAMCAST::HOLLY::core &holly);
    void detach();
    [[nodiscard]] bool attached() const { return holly != nullptr; }

    struct settings {
        u32 ssaa{1}, width{640}, height{480};
        bool force_32bit{true}, oit{false}, full_fb{false};
        bool operator==(const settings &) const = default;
    };
    void configure(const settings &wanted);
    [[nodiscard]] settings configured() const;

    void settle();
    std::atomic<bool> want_scanout{false};

    std::atomic<bool> share_display{false};
    bool acquire_display(host_shown_display &shown);
    void release_display(u32 slot);
    bool take_display(u32 *out, u64 *sequence = nullptr, bool finished = true);
    std::atomic<bool> copy_display{false};
    bool wait_display_since(u64 since, std::chrono::steady_clock::time_point until);
    [[nodiscard]] u64 newest_frame() const { return newest_sequence.load(std::memory_order_acquire); }

    struct totals {
        u64 renders{}, rtt_renders{}, blits{}, presents{}, holds{}, stores{};
        u64 touches{};
        u64 dropped{};
        u64 views{};
        u64 pages{};
        u64 hand_over_ns{};
        u64 wait_ns{};
    };
    [[nodiscard]] totals counts() const {
        totals t = stats;
        t.wait_ns = worker.waited_ns();
        return t;
    }

    [[nodiscard]] u64 render_busy_ns() const { return worker.busy_ns(); }
    [[nodiscard]] u64 machine_wait_ns() const { return worker.waited_ns(); }

private:
    using snapshot = DREAMCAST::HOLLY::core::render_snapshot_t;
    struct job {
        enum class kind : u8 { draw, blit, present } what{};
        snapshot pass;
        std::vector<u16> pages;
        std::vector<u8> bytes;
        std::vector<u64> versions;
        std::vector<u32> seed;
        std::vector<u32> pixels;
        std::vector<dc_gpu_renderer::rtt_view> views;
        u32 width{}, height{};
        u32 store_x{}, store_y{};
        bool store{};
        bool holds{};
        u32 id{};
        u64 drawing{};
        bool copy{};
        bool forget{};
        settings config;
        u32 slot{};
        u64 sequence{};
        u64 number{};
    };
    static void hand_over_hook(void *context, snapshot &pass);
    static void vblank_hook(void *context);
    static void frame_end_hook(void *context);
    static void touch_hook(void *context, u32 begin, u32 end);
    void hand_over(snapshot &pass);
    void vblank();
    void frame_end();
    job &new_job(job::kind what);
    u64 run(job &j);
    void recycle();
    void collect_pages(job &j);

    // A render's result in VRAM: bit 24 set: a texture, in 64-bit order; clear: the 32-bit area.
    struct target_key {
        u32 fb_addr{}, stride{};
        u16 width{}, height{};
        u8 packmode{};
        bool operator==(const target_key &) const = default;
    };
    struct target_key_hash {
        size_t operator()(const target_key &k) const {
            return std::hash<u64>{}((static_cast<u64>(k.fb_addr) << 32 | k.stride) ^ (static_cast<u64>(k.width) << 40 | static_cast<u64>(k.height) << 16 | k.packmode));
        }
    };
    struct target_record : coherence::host_copy {
        job *drawn{};
        u64 drawing{};
        u32 kval{}; // FB_W_CTRL.fb_kval
    };
    struct no_stores {};
    using target_copies = coherence::host_copies<target_key, target_record, target_key_hash, no_stores>;
    template<typename Add> static void spans_of(const target_key &key, Add add);
    static bool store_rect(const snapshot &s, u32 &x, u32 &y, u32 &w, u32 &h);
    void pend(const target_key &key, job &j, u32 kval);
    bool view_of(const job &j, const DREAMCAST::HOLLY::TCW &tcw, const DREAMCAST::HOLLY::TSP_WORD &tsp, u32 base,
                 u32 size, dc_gpu_renderer::rtt_view &view);
    void touch(u32 begin, u32 end);
    void release(target_record &record);
    void publish_pending();
    struct display_record {
        u64 sequence{};
        bool presenting{};
        u32 held{};
        dc_gpu_renderer::display_image image{};
    };
    i32 claim_display();
    void publish_display(u32 slot, u64 sequence, const dc_gpu_renderer::display_image &image);

    DREAMCAST::HOLLY::core *holly{};
    vk_context *vk{};
    dc_render_worker worker;
    bool started{};
    mutable std::mutex settings_lock;
    settings wanted_settings;
    std::vector<std::unique_ptr<job>> jobs;
    std::vector<job *> free_jobs;
    std::deque<job *> handed;
    std::vector<job *> held;
    target_copies targets;
    std::vector<u64> pending_pages;
    std::vector<std::pair<u32, u32>> pending_ranges;
    std::vector<u64> handed_versions;
    bool forget_due{};
    bool present_due{};
    u64 drawings{};
    u64 frames{};
    u64 last_present_job{};
    std::mutex display_lock;
    std::condition_variable display_published;
    std::array<display_record, dc_gpu_renderer::display_slots> displays{};
    i32 newest_display{-1};
    std::atomic<u64> newest_sequence{};
    totals stats;
};
#endif
