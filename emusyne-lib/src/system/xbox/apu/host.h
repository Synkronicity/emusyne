#pragma once
#include <array>
#include <atomic>
#include <thread>
#include <vector>
#include "component/gpu/coherence/page_set.h"
#include "helpers/int.h"
#include "../xbox_diagnostics.h"
#ifdef EMUSYNE_AUDIO_CAPTURE
#include <unordered_map>
#include "helpers/audio_ring.h"
#endif

namespace XBOX::APU {
struct host_thread {
    std::atomic<bool> async{};
    std::atomic<bool> walking{};
    u64 halt_waits{}, halt_wait_ticks{}, broken_lists{}, fe_syncs{}, fe_sync_ticks{}, fe_sync_gave_up{};
    u32 fe_deepest{};
    bool async_at_stop{};
    bool native_getter{true};
    struct queued_store { u32 offset{}, value{}; u8 width{}, kind{}; };
    std::array<queued_store, 256> stores{};
    u32 store_head{};
    std::atomic<u32> store_published{}, store_tail{};
    u32 store_effect_head{};
    u64 queued_stores{}, store_syncs{}, store_sync_ticks{}, reads_from_queue{};
    struct hold_t {
        u64 limit_ms{50}, began{};
        bool spent{};
        std::atomic<bool> holding{};
    } hold;
    bool enabled{};
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    std::atomic_flag state_lock = ATOMIC_FLAG_INIT;
    std::atomic<bool> cpu_wants_lock{};
    // 2: both locks, the CPU's claim on `lock` (cpu_wants_lock) and the poll window. TEMP XBOX_APU_LOCK's other
    // modes: 0 one unfair lock; 1 that lock made fair, with the poll window; 3, 4, 5 DSP memory under the whole lock
    // (apu_access_free): all of its accesses, its stores only, its reads only.
    u32 lock_mode{2};
    std::atomic<u64> horizon{};
    std::atomic<u64> done{};
    u64 service_at{};
    std::atomic<u64> urgent{}, signal{};
    std::atomic<u64> epoch{};
    // Forza's DirectSound tests EP P:0006 for its sentinel on each call.
    struct { u32 offset{~0u}, value{}; u64 at{}; } recent[4];
    u32 recent_next{};
    bool poll_detected{};
    u64 syncs{}, sync_ticks{}, lock_ticks{}, contended_dsps{};
    std::atomic<bool> quit{};
    std::atomic<bool> apu_line{}, aci_line{}, irq_dirty{};
    struct request_t { u32 physical{}, bytes{}; const void *data{}; bool write{}; };
    std::atomic<request_t *> request{};
    request_t request_slot{};
    std::vector<u8> request_bytes;
    struct code_store { u32 physical, bytes; };
    std::array<code_store, 256> code_stores{};
    std::atomic<u32> code_store_head{}, code_store_tail{};
    struct { access_kind kind{}; u32 address{}, value{}; u8 width{}; } failure;
    std::atomic<bool> failed{};
    void (*wait)(const volatile u64 *word, u64 seen, u32 us){};
    void (*setup)(){};
    std::atomic<bool> ready{};
    bool (*nap)(u64 ticks){};
    void (*sleep)(const volatile u64 *word, u64 seen, u32 us){};
    void (*wake)(const volatile u64 *word){};
    u32 nap_after_us{1000};
    std::thread worker;
    u64 steps{}, requests{}, contended{}, naps{};
    u64 request_kinds[4]{};
    u64 lost_stores{};
};

// The 5.1 DirectSound's GP mixes for the encoder DSP: each APU frame the GP sends 32 words of
// each channel to a ring of its own in scratch memory, one DMA node each, buffer 14, format 6,
// ring size 7FFh, bases 800h apart, in AC-3 order L C R Ls Rs LFE; the EP reads them back.
struct surround_tap {
    std::array<std::array<f32, 32>, 6> words{};
    std::array<u32, 6> base{};
    u32 nodes{}, age{~0u};
    std::array<std::array<std::array<f64, 4>, 4>, 6> filter{};
    std::array<std::array<f64, 4>, 4> lfe_without_dsps{}; // the LFE lowpass's state with the DSPs off
};

struct dsp_worker {
    struct job {
        u64 end{};
        bool frame{}, ep_frame{}, mixed{};
        u32 valid_mask{};
    };
    static constexpr u32 queue = 256, mixes_kept = 4, longest_table = 1024;
    std::array<job, queue> jobs{};
    std::array<std::array<u32, 0x400>, mixes_kept> mixes{};
    alignas(64) std::atomic<u64> posted{};
    alignas(64) std::atomic<u64> done{};
    std::atomic<u64> frames_done{};
    std::atomic<bool> quit{};
    std::atomic<bool> sleeping{};
    u64 sleeps{}, wakes{};
    u64 frames_posted{}, frames_run{}, posted_to{}, due{};
    bool enabled{}, stale{true}, in_step{};
    bool fed{};
    u64 fed_at{};
    std::thread thread;
    // By DSP, GP and EP, and by table, scratch and FIFO.
    std::array<std::array<std::vector<u32>, 2>, 2> pages;
    coherence::page_set reached, trapped;
    std::vector<u32> open;
    struct table_copy {
        u32 at{};
        std::vector<u8> bytes;
    };
    std::array<table_copy, 4> tables;
    std::array<std::pair<u64, u64>, 32> ring{};
    u32 ring_spans{};
    u64 waits{}, touches{}, refreshes{}, closes{};
};

#ifdef EMUSYNE_AUDIO_CAPTURE
// The audio watch's count of the APU's frames (helpers/audio_ring.h): what each GP frame sent the 5.1 ring, and
// what it was given to mix.
struct frame_watch {
    // The thread that runs the DSPs:
    u64 frame{};          // GP frames started
    u32 blocks{};         // 5.1 blocks sent since the last frame start
    u32 silent_frames{};  // frames since the last block, while live
    bool live{};          // the frames before each sent a block
    bool mixed_now{true}; // the frame the GP runs took a new voice mix
    bool have_tail{};
    std::array<f32, 12> tail{}; // the last block's last two frames
    u32 busy_run[2]{};
    audio_watch::limiter busy_lines[2], step_lines, chain_lines, stereo_lines;
    // The thread that posts the frames:
    u64 unmixed_first{};
    u32 unmixed_run{};
    bool unmixed_held{};
    audio_watch::limiter wait_lines, unmixed_lines, owed_lines, starve_lines;
    struct dry_run { u64 first{}, last{}, frames{}; u32 played{}; };
    std::unordered_map<u16, dry_run> dry; // persisting streams out of packets, by voice
    u64 voice_frames{};
    std::array<std::array<u32, 3>, 4> methods_before{}; // off, pause, release in each of the last four frames, newest first
    // The AC link's stereo frames that went into a 5.1 ring, from the thread that runs the link.
    std::atomic<u32> stereo_frames{};
};
#endif

struct host {
    host_thread thread;
    dsp_worker dsps;
    surround_tap surround;
#ifdef EMUSYNE_AUDIO_CAPTURE
    frame_watch watch;
#endif
    bool aci_apu_fed{};
    struct { i16 left{}; bool have_left{}; } aci_tap_pair;
};
}
