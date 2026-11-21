#pragma once

#include <atomic>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <cstddef>
#include <utility>

#include "helpers/int.h"
#include "helpers/work_pool.h"

namespace SH4 {

struct sh4_block_t;

#define SH4_RGN_MAX 8
struct sh4_region_plan {
    u8 n{1};
    u32 pc[SH4_RGN_MAX]{};
    u32 off[SH4_RGN_MAX]{};
    u16 span[SH4_RGN_MAX]{};
    sh4_block_t *blk[SH4_RGN_MAX]{};
    u32 hash{};
};

struct sh4_compile_job {
    sh4_block_t *bl;
    u32 pc;
    u32 start_off;
    u32 byte_span;
    u8 slice;
    bool mmu_on;
    bool no_fastmem;
    bool blk_no_fastmem;
    u32 lit_pg_mask;
    sh4_block_t *bake_block[2]{};
    void *bake_fi[2]{};
    u32 bake_va[2]{};
    u32 bake_gen[2]{};
    u8 bake_want{};
    u8 bake_unguarded{};
    u8 fd_omit{};
    sh4_region_plan rgn{};
};

struct sh4_async_jit {
    void start(std::function<void(const sh4_compile_job &, i32)> fn, i32 n) {
        if (started) return;
        compile_fn = std::move(fn);
        n_workers = (n < 1) ? 1 : n;
        stop_flag.store(false, std::memory_order_release);
        submitted.store(0, std::memory_order_relaxed);
        completed.store(0, std::memory_order_relaxed);
        peak_depth.store(0, std::memory_order_relaxed);
        started = true;
    }

    ~sh4_async_jit() { stop(); }

    void stop() {
        if (!started) return;
        stop_flag.store(true, std::memory_order_release);
        drain();
        started = false;
    }

    [[nodiscard]] i32 workers() const { return started ? n_workers : 0; }

    bool try_enqueue(const sh4_compile_job &j) {
        if (!started || stop_flag.load(std::memory_order_acquire)) return false;
        if (outstanding() >= CAP) return false;
        u64 out = (submitted.fetch_add(1, std::memory_order_acq_rel) + 1) - completed.load(std::memory_order_acquire);
        { u64 pk = peak_depth.load(std::memory_order_relaxed); while (out > pk && !peak_depth.compare_exchange_weak(pk, out, std::memory_order_relaxed)) {} }
        g_work_pool.submit_low([this, j](i32 wid) {
            if (!stop_flag.load(std::memory_order_acquire)) compile_fn(j, wid);
            on_complete();
        });
        return true;
    }

    [[nodiscard]] size_t depth() { return outstanding(); }
    size_t take_peak() { return static_cast<size_t>(peak_depth.exchange(outstanding(), std::memory_order_relaxed)); }

    void note_compile_ns(u64 ns) {
        comp_ns_total.fetch_add(ns, std::memory_order_relaxed);
        u64 cur = comp_ns_max.load(std::memory_order_relaxed);
        while (ns > cur && !comp_ns_max.compare_exchange_weak(cur, ns, std::memory_order_relaxed)) {}
    }

    [[nodiscard]] u64 compile_ns_total() const { return comp_ns_total.load(std::memory_order_relaxed); }
    u64 take_compile_ns_max() { return comp_ns_max.exchange(0, std::memory_order_relaxed); }

    void drain() {
        if (!started) return;
        draining.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lk(idle_m);
        cv_idle.wait(lk, [this] { return completed.load(std::memory_order_acquire) >= submitted.load(std::memory_order_acquire); });
        draining.store(false, std::memory_order_release);
    }

    [[nodiscard]] bool running() const { return started; }
    [[nodiscard]] u64 compiled() const { return completed.load(std::memory_order_relaxed); }

private:
    u64 outstanding() const {
        u64 s = submitted.load(std::memory_order_acquire), c = completed.load(std::memory_order_acquire);
        return s > c ? s - c : 0;
    }

    void on_complete() {
        completed.fetch_add(1, std::memory_order_acq_rel);
        if (draining.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(idle_m);
            cv_idle.notify_all();
        }
    }

    std::function<void(const sh4_compile_job &, i32)> compile_fn;
    std::mutex idle_m;
    std::condition_variable cv_idle;
    std::atomic<u64> submitted{0};
    std::atomic<u64> completed{0};
    std::atomic<u64> peak_depth{0};
    std::atomic<u64> comp_ns_total{0};
    std::atomic<u64> comp_ns_max{0};
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> draining{false};
    static constexpr u64 CAP = 1024;
    i32 n_workers{1};
    bool started{};
};

}
