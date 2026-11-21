#pragma once

#include <atomic>
#include <cstdlib>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <vector>
#include "helpers/int.h"
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

// hardware_concurrency() overcounts 2x on SMT. Workers run below-normal priority so the OS parks them
// on E-cores.
class WorkPool {
public:
    static constexpr i32 CAP = 6;

    static i32 physical_cores();
    static i32 performance_cores();
    static void set_below_normal(std::thread::native_handle_type h);

    static i32 recommended_workers(i32 reserved = 2) {
        i32 n = physical_cores() - reserved;
        if (n < 1 && static_cast<i32>(std::thread::hardware_concurrency()) > reserved) n = 1;
        if (n < 0) n = 0; if (n > CAP) n = CAP;
        return n;
    }

    void start(i32 n) {
        if (size_sealed || !workers.empty() || n <= 0) return;
        stop_ = false;
        for (i32 i = 0; i < n; i++) workers.emplace_back([this, i] { worker_loop(i); });
        for (auto &t : workers) set_below_normal(t.native_handle());
    }

    void configure(i32 n) { configured = (n < -1) ? -1 : (n > CAP ? CAP : n); }
    // A worker on a hyperthread of one of the threads slows it.
    void reserve_threads(i32 n) { reserved_threads = n; }
    void start_default() {
        const i32 reserved = 2;
        start(configured == 0 ? 0 : (configured > 0 ? configured
                                     : recommended_workers(reserved_threads > reserved ? reserved_threads : reserved)));
    }

    void seal_size() { size_sealed = true; }

    bool prepare_workers(const std::function<bool()> &fn) {
        if (workers.empty()) return true;
        std::mutex gate;
        std::condition_variable ready;
        i32 remaining = size(), leaving = size();
        bool ok = true;
        for (i32 i = 0; i < size(); ++i) submit_low([&](i32) {
            std::unique_lock lock(gate);
            ok = fn() && ok;
            --remaining; ready.notify_all();
            ready.wait(lock, [&] { return remaining == 0; });
            --leaving; ready.notify_all();
        });
        std::unique_lock lock(gate);
        ready.wait(lock, [&] { return leaving == 0; });
        return ok;
    }

    void stop() {
        if (workers.empty()) return;
        { std::lock_guard<std::mutex> lk(m); stop_ = true; } cv.notify_all();
        for (auto &t : workers) if (t.joinable()) t.join();
        workers.clear();
        std::lock_guard<std::mutex> lk(m); hi.clear(); lo.clear();
    }

    ~WorkPool() { stop(); }

    i32 size() const { return static_cast<i32>(workers.size()); }
    bool active() const { return !workers.empty(); }

    void parallel_for(i32 count, const std::function<void(i32)> &fn) {
        if (count <= 0) return;
        if (workers.empty()) { for (i32 i = 0; i < count; i++) fn(i); return; }
        struct loop {
            std::atomic<i32> next{0}, pending;
            i32 count;
            const std::function<void(i32)> *fn;
            std::mutex dm; std::condition_variable dcv; bool done = false;
            loop(i32 n, const std::function<void(i32)> *f) : pending(n), count(n), fn(f) {}
            void run() {
                i32 i, ran = 0;
                while ((i = next.fetch_add(1, std::memory_order_relaxed)) < count) { (*fn)(i); ++ran; }
                if (ran && pending.fetch_sub(ran, std::memory_order_acq_rel) == ran) {
                    std::lock_guard<std::mutex> lk(dm); done = true; dcv.notify_one();
                }
            }
        };
        auto shared = std::make_shared<loop>(count, &fn);
        { std::lock_guard<std::mutex> lk(m); for (size_t w = 0; w < workers.size(); w++) hi.push_back([shared] { shared->run(); }); }
        cv.notify_all();
        shared->run();
        std::unique_lock<std::mutex> lk(shared->dm); shared->dcv.wait(lk, [&] { return shared->done; });
    }

    void submit_low(std::function<void(i32)> job) {
        if (workers.empty()) { job(0); return; }
        { std::lock_guard<std::mutex> lk(m); lo.push_back(std::move(job)); } cv.notify_one();
    }

private:
    void worker_loop(i32 idx) {
#if defined(__APPLE__)
        // Darwin exposes QoS assignment for the current pthread, not for an arbitrary
        // std::thread handle.
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
        for (;;) {
            std::function<void()> hijob; std::function<void(i32)> lojob; bool is_lo = false;
            { std::unique_lock<std::mutex> lk(m);
              cv.wait(lk, [this] { return stop_ || !hi.empty() || !lo.empty(); });
              if (!hi.empty()) { hijob = std::move(hi.front()); hi.pop_front(); }
              else if (!lo.empty()) { lojob = std::move(lo.front()); lo.pop_front(); is_lo = true; }
              else if (stop_) return;
              else continue; }
            if (is_lo) lojob(idx); else hijob();
        }
    }

    i32 configured = -1;
    bool size_sealed = false;
    i32 reserved_threads = 0;
    std::vector<std::thread> workers;
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> hi;
    std::deque<std::function<void(i32)>> lo;
    bool stop_ = false;
};

extern WorkPool g_work_pool;
