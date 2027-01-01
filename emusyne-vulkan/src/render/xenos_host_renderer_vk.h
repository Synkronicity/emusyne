#pragma once

#ifdef JSM_VULKAN
#include <utility>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "helpers/own_core.h"
#include "render/host_display.h"

#include "render/xenos_renderer_vk.h"
#include "system/xbox360/gpu/xenos_cp.h"

struct vk_context;

// The Xbox 360's host renderer, as NV2X's (nvxx_host_renderer_vk.*): it owns its own Vulkan context
// and the render worker, and fills the command processor's renderer slots (XENOS::renderer_port).
// A hand-over queues the recorded commands as one job on the worker; a settle waits for the job and
// returns its resolves' bytes. Where the machine runs at EL1, each slot reaches the host through
// call_host (the host-call service), as NV2X's go through its flush service.
struct xenos_host_renderer {
    ~xenos_host_renderer();
    // Whether it looks for the game's shader programs in RAM (program_watch); set before attach.
    bool looks_for_programs = true;
    bool machine_gone{}; // its core was destroyed before detach
    // False where there is no Vulkan device: the slots stay empty and draws are reported, not drawn.
    // `background`: it returns while the game's saved shaders are still being read; the machine must not run until
    // shader_progress says they are in.
    bool attach(XBOX360::XENOS::core &cp, void (*call_host)(int (*fn)(void *), void *context) = nullptr, bool background = false);
    [[nodiscard]] xenos_shader_progress shader_progress() const { return worker ? worker->settled_renderer().shader_progress() : xenos_shader_progress{}; }
    void hurry_shaders(bool on) { if (worker) worker->settled_renderer().hurry_pack(on); }
    // The game's disc is read for the programs it holds as the renderer attaches (program_watch::read_disc). A frontend that
    // asks its player first sets holds_disc_scan before attach: disc_scan_waits then says whether there is a disc not read
    // yet, and scan_disc begins the read (shader_progress shows it) or leave_disc leaves it unread at this start.
    bool holds_disc_scan{};
    [[nodiscard]] bool disc_scan_waits() const { return disc_waits; }
    void scan_disc();
    void leave_disc() { disc_waits = false; }
    bool disc_waits{};
    void detach();
    [[nodiscard]] bool attached() const { return cp != nullptr; }
    bool vk_validation{};
    // For a frontend's metrics: the render worker's time drawing jobs, and the machine's time
    // waiting on them to settle (host nanoseconds), and the jobs drawn.
    std::atomic<u64> busy_ns{0}, wait_ns{0}, jobs_done{0};
    // The last resolve (render_command::serial) whose bytes are in RAM (xenos_renderer::retire). In a line of its own: the
    // command processor reads it at every draw, and the counts above change with every job.
    alignas(64) std::atomic<u64> retired_serial{0};
    // A replay's (the 360 Render Inspector's, xenos-replay's), before its first draw: EDRAM from a
    // dump's seeds, and draws as their edges (xenos_renderer::wireframe). Waited for.
    bool seed(std::shared_ptr<const XBOX360::XENOS::edram_seeds> seeds, std::string &error);
    void set_wireframe(bool on);

    // The scan-out's picture, composed on the GPU (renderer_port::present): a frontend that imports
    // the display slot's image (the GUI, as the OG Xbox's) sets share_display; acquire_display gives
    // the newest published slot (`due_by`, steady-clock ns: the newest to be seen by then, where the
    // newest of all is due later), held until release_display. Headless takes its pixels
    // (take_picture). Pictures composed and those drawn from the GPU's copy, for metrics.
    std::atomic<bool> share_display{false};
    bool acquire_display(host_shown_display &shown, u64 due_by = 0);
    // The window's pacing, as NVxx_host_renderer's: a wait for a picture published since `since`, or for every one due by
    // `due_by` to be there; a picture drawn by the window (the others were never shown); how late after their due times
    // pictures are published (percentiles of the last 256); the field's grid (renderer_port::field_due).
    bool wait_display_since(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until);
    bool wait_display_due(u64 due_by, std::chrono::steady_clock::time_point until);
    void mark_shown(u32 slot, u64 sequence);
    [[nodiscard]] u64 never_shown() const { return unshown.load(std::memory_order_relaxed); }
    u64 newest_due() { std::lock_guard guard(display_lock); return newest_display >= 0 ? displays[newest_display].due : 0; }
    [[nodiscard]] u64 display_due_lag() const { return due_lag.load(std::memory_order_relaxed); }
    [[nodiscard]] u64 display_due_lag_p50() const { return due_lag_p50.load(std::memory_order_relaxed); }
    [[nodiscard]] u64 display_due_lag_p90() const { return due_lag_p90.load(std::memory_order_relaxed); }
    std::atomic<u64> field_due{0};
    std::atomic<u64> frame_due{0}; // the fixed clock's stamps, which this machine's pictures do not carry: 0
    [[nodiscard]] u64 due_now() const { return field_due.load(std::memory_order_relaxed); }
    void release_display(u32 slot);
    // The pixels of a display slot acquired and not yet released, as RGBA; false where it holds none.
    bool read_display(u32 slot, std::vector<u32> &rgba, u32 &width, u32 &height);
    std::atomic<u64> presented{0}, presented_from_gpu{0};

private:
    struct job_result {
        bool ok{};
        std::string error;
        std::vector<XBOX360::XENOS::ram_store> stores;
    };
    // The game's shader programs looked for in its memory while it loads (xenos_shader_scan.h), on a thread of its own, and handed
    // to the renderer (xenos_renderer::programs_found) as they are found, before the game draws with them. A pass over RAM follows
    // what the drives read, never the clock alone: the next one 2 s later at the earliest, twice as long after each that found
    // nothing, 8 s at most; and 2 s again once the drives have rested. And one follows a draw with a program that had not been
    // found (program_missed): a game that makes its programs as it needs them (Dishonored) is making the next ones now. Only where
    // the renderer builds what is found (wants_programs). XBOX360_SHADER_SCAN=0: off; 1: wherever, to count them.
    struct program_watch {
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake;
        bool quit{};
        void start(XBOX360::XENOS::core &cp, xenos_renderer &renderer);
        // The game's disc read through for its programs, on a thread of its own (look_at_disc).
        std::thread disc_thread;
        void read_disc(XBOX360::XENOS::core &cp, xenos_host_renderer &host);
        void look_at_disc(XBOX360::XENOS::core &cp, xenos_host_renderer &host);
        void stop();
        ~program_watch() { stop(); }
    } program_watcher;
    own_core cp_core; // the command processor's, while it is the busiest
    static u64 flush_hook(void *context, XBOX360::XENOS::command_list &commands);
    static bool settle_hook(void *context, u64 job, u8 *ram, u64 ram_size, char *why, size_t why_size);
    static u64 write_later_hook(void *context, u32 at, u32 stored);
    static void times_hook(void *context, u64 &busy, u64 &jobs, u64 &queue_wait);
    static u64 retired_serial_hook(void *context);
    static bool finished_hook(void *context, u64 job);
    static bool recorded_hook(void *context, u64 job);
    static bool lost_hook(void *context, char *why, size_t why_size);
    static bool snapshot_hook(void *context, const char *path, char *why, size_t why_size);
    static XBOX360::XENOS::present_result present_hook(void *context, const XBOX360::XENOS::present_request &r);
    static bool show_hook(void *context, u64 ticket, u64 flips, u64 flip_at, u64 due, u64 frame);
    static bool take_picture_hook(void *context, u32 *out, u32 stride, u32 width, u32 height, bool wait);
    static void take_back_hook(void *context, u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 *wait_for);
    static bool wait_finished_hook(void *context, u64 submission, u32 most_us);
    static bool release_kept_hook(void *context, u32 begin, u32 end, u32 *out_begin, u32 *out_end, char *why, size_t why_size);
    // The display slots: composing (on the worker), held (by the frontend), their pictures.
    struct display_record {
        bool composing{};
        u32 held{};
        u64 sequence{};
        u64 flips{};
        u64 ticket{}, due{}; // a picture composed before its flip (present_request::hold), and when the one shown is to be seen
        u32 address{};
        bool waiting{};      // composed and held: no flip to it yet
        bool shown{};        // drawn by the window
        std::chrono::steady_clock::time_point published{};
        xenos_renderer::display_image image;
    };
    std::mutex display_lock;
    std::condition_variable display_published;
    std::array<display_record, xenos_renderer::display_slots> displays{};
    i32 newest_display{-1};
    u64 present_sequence{}, published_sequence{};
    // Pictures on their way (sequence, due), and the latest due time asked for: what a wait by due time knows of.
    std::array<std::pair<u64, u64>, 8> dues{};
    u32 dues_next{};
    u64 seen_due{};
    void expect(u64 sequence, u64 due); // under display_lock
    std::atomic<u64> unshown{0}, due_lag{0}, due_lag_p50{0}, due_lag_p90{0};
    std::array<u64, 256> due_lags{};
    u32 due_lags_next{};
    // From a game's flip to its picture's publishing here (ready for the window), in microseconds, and the flips whose
    // picture never came (a newer one's did): printed at the end, and every 600 pictures where XBOX360_FLIP_STATS is set.
    struct flip_stats {
        u64 last{}, pictures{}, skipped{};
        std::vector<u32> us;
        void print(const char *when);
    } flip_times;
    // Flips to pictures the GPU is still making (show): published as they are done.
    struct flip {
        u64 ticket{}, sequence{}, flips{}, flip_at{}, due{}, frame{};
    };
    std::vector<flip> flips_wanted;
    void publish(i32 slot, const flip &f); // under display_lock
    void note_published(u64 flips, u64 flip_at, u64 frame); // under display_lock
    i32 claim_display(const XBOX360::XENOS::present_request &r);
    // XBOX360_FILM=path,from,to,every (a debugging aid): each composed picture of scan-outs `from` to `to`, every `every`th,
    // appended to `path` as it is (a header of four words: the scan-out, width, height, 0; then the pixels), by a thread of
    // its own: neither the machine's threads nor the render worker wait, as they do for a still.
    struct film_state {
        std::string path;
        u64 from{}, to{}, every{}, slots_done{};
        std::deque<std::pair<i32, u64>> queue; // a slot held, its scan-out
        std::condition_variable ready;
        std::thread writer;
        bool quit{};
        u64 written{}, missed{};
    } film;
    void film_picture(i32 slot, u64 frame); // under display_lock
    void film_loop();
    void film_end();
    // A job of the renderer's own on the worker, numbered with the hand-overs, waited for: false with
    // `error` where it failed.
    bool run_waited(std::function<bool(xenos_renderer &, std::string &)> job, std::string &error);
    // A job of no hand-over, not waited for (the disc's programs): numbered and given a result as every job of the worker's is.
    void run_aside(std::function<void(xenos_renderer &)> job);
    void host(int (*fn)(void *), void *context);

    XBOX360::XENOS::core *cp{};
    void (*call_host)(int (*fn)(void *), void *context){};
    std::unique_ptr<vk_context> vk;
    // XBOX360_LOSE_DEVICE=n (a test's): the device taken as lost at the nth vertical blank the machine asks at (lost_hook),
    // as a reset by the driver or the system would have it; 0: none.
    u64 lose_at{}, blanks_asked{};
    // The lists of commands the renderer is done with, cleared for their next use by a thread of its own: that was ~8% of the
    // render worker's, the one Red Dead Redemption's town waits for.
    class recycler {
    public:
        ~recycler();
        void give(std::shared_ptr<void> &&list);

    private:
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake;
        std::deque<std::shared_ptr<void>> lists;
        bool stopping{};
    } done_with;
    std::unique_ptr<xenos_render_worker> worker;
    std::mutex results_lock;
    std::map<u64, job_result> results;
    // The last job a settle took the result of (its "missing" report says it).
    u64 last_settled{};
    u64 queued{};
    // Held while a job is numbered and queued: the CP's hand-overs and the scan-out's pictures come
    // from different threads, and the worker numbers jobs in the order they are queued.
    std::mutex submit_lock;
    // Words written once the batches before them are done, a job's worth: those that come one after
    // another with no batch between share the one job still waiting (a menu's ~10,000 a second had
    // each been a job, filling the queue behind a long batch and holding the command processor).
    struct later_writes {
        std::mutex lock;
        bool started{};
        std::vector<std::pair<u32, u32>> writes;
    };
    std::shared_ptr<later_writes> open_writes;
    u64 open_writes_job{};
};
#endif
