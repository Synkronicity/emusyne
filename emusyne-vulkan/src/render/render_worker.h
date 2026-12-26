#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <pthread.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "helpers/int.h"
#include "helpers/render_census.h"

template<typename Renderer>
struct render_worker {
    explicit render_worker(size_t depth) : depth(depth) {}
    void stop();
    ~render_worker() { stop(); }
    [[nodiscard]] bool running() const { return thread.joinable(); }

    u64 run(std::function<void(Renderer &)> job);
    [[nodiscard]] size_t room();
    void wait_for(u64 job);
    [[nodiscard]] const std::atomic<u64> &finished_jobs() const { return finished; }
    // The jobs recorded and submitted (the worker's own part done; the GPU's may not be).
    [[nodiscard]] const std::atomic<u64> &recorded_jobs() const { return recorded; }
    bool notify_finished(u64 job, void (*wake)());
    void settle();
    void release_queue();
    Renderer &settled_renderer() { return renderer; }
    const size_t depth;
    [[nodiscard]] u64 busy_ns() const { return busy_time.load(std::memory_order_relaxed); }
    [[nodiscard]] u64 waited_ns() const { return waited_time.load(std::memory_order_relaxed); }

protected:
    void launch(const char *name);
    Renderer renderer;

private:
    static u64 now_ns() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()) .count());
    }
    void loop();
    void finish_jobs();
    std::thread thread;
    std::mutex lock;
    std::condition_variable wake, done;
    std::deque<std::function<void(Renderer &)>> jobs;
    bool busy{}, stopping{};
    bool poked{}; // the renderer's oldest submission may have finished (watch_oldest)
    u64 queued{}, started{};
    std::deque<std::pair<u64, u64>> completing;
    std::atomic<u64> finished{}, recorded{};
    std::atomic<u64> notify_job{};
    std::atomic<void (*)()> notify_wake{};
    std::atomic<u64> busy_time{}, waited_time{};
    static constexpr u64 idle_wait_ns = 200'000;
};

template<typename Renderer>
void render_worker<Renderer>::launch(const char *name) {
    stopping = false;
    if constexpr (requires { renderer.watch_oldest(); })
        renderer.fences->passed = [this] {
            {
                const std::lock_guard held(lock);
                poked = true;
            }
            wake.notify_one();
        };
    thread = std::thread([this, name] {
#if defined(__APPLE__)
        pthread_setname_np(name);
        // The machine's threads wait on its jobs (a Xenos CP's settles): the performance cores'
        // class, as theirs (a default-class thread may be put on an efficiency core).
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif !defined(_WIN32) // no pthreads on Windows
        pthread_setname_np(pthread_self(), name);
#endif
        loop();
    });
}

template<typename Renderer>
void render_worker<Renderer>::stop() {
    if (!running()) return;
    {
        std::lock_guard guard(lock);
        stopping = true;
    }
    wake.notify_all();
    thread.join();
    renderer.teardown();
    if constexpr (requires { renderer.watch_oldest(); }) renderer.fences->end(); // it calls back into this worker
}

template<typename Renderer>
u64 render_worker<Renderer>::run(std::function<void(Renderer &)> job) {
    std::unique_lock guard(lock);
    if (jobs.size() >= depth) {
        const u64 start = now_ns();
        done.wait(guard, [this] { return jobs.size() < depth; });
        const u64 waited = now_ns() - start;
        waited_time.fetch_add(waited, std::memory_order_relaxed);
        jsm::render_census.queue_wait_ns.fetch_add(waited, std::memory_order_relaxed);
    }
    jobs.push_back(std::move(job));
    const u64 number = ++queued;
    guard.unlock();
    wake.notify_one();
    return number;
}

template<typename Renderer>
size_t render_worker<Renderer>::room() {
    std::lock_guard guard(lock);
    return jobs.size() < depth ? depth - jobs.size() : 0;
}

template<typename Renderer>
void render_worker<Renderer>::wait_for(u64 job) {
    std::unique_lock guard(lock);
    if (finished >= job) return;
    const u64 start = now_ns();
    done.wait(guard, [this, job] { return finished >= job; });
    waited_time.fetch_add(now_ns() - start, std::memory_order_relaxed);
}

template<typename Renderer>
void render_worker<Renderer>::settle() {
    std::unique_lock guard(lock);
    const auto idle = [this] { return jobs.empty() && !busy && completing.empty(); };
    if (idle()) return;
    const u64 start = now_ns();
    done.wait(guard, idle);
    waited_time.fetch_add(now_ns() - start, std::memory_order_relaxed);
}

template<typename Renderer>
void render_worker<Renderer>::release_queue() {
    std::lock_guard guard(lock);
    if (jobs.empty()) std::deque<std::function<void(Renderer &)>>().swap(jobs);
}

template<typename Renderer>
bool render_worker<Renderer>::notify_finished(u64 job, void (*wake)()) {
    notify_wake.store(wake, std::memory_order_relaxed);
    notify_job.store(job);
    u64 asked = job;
    return !(finished.load() >= job && notify_job.compare_exchange_strong(asked, 0));
}

template<typename Renderer>
void render_worker<Renderer>::finish_jobs() {
    const u64 completed = renderer.submissions_completed();
    bool any = false;
    while (!completing.empty() && completing.front().second <= completed) {
        finished.store(completing.front().first);
        completing.pop_front();
        any = true;
    }
    if (!any) return;
    done.notify_all();
    if (u64 asked = notify_job.load(); asked && finished.load(std::memory_order_relaxed) >= asked &&
        notify_job.compare_exchange_strong(asked, 0))
        if (const auto wake = notify_wake.load(std::memory_order_relaxed)) wake();
}

template<typename Renderer>
void render_worker<Renderer>::loop() {
    std::unique_lock guard(lock);
    for (;;) {
        if (jobs.empty() && renderer.busy()) {
            if constexpr (requires { renderer.watch_oldest(); }) {
                poked = false;
                if (renderer.watch_oldest()) {
                    const u64 from = now_ns();
                    wake.wait(guard, [this] { return stopping || poked || !jobs.empty(); });
                    // (The GPU waited for with nothing to record: what the render scale goes by.)
                    if constexpr (requires { renderer.gpu_wait_ns.add(u64{}); }) renderer.gpu_wait_ns.add(now_ns() - from);
                }
                if (!jobs.empty()) continue;
            }
            const bool ending = stopping;
            busy = true;
            guard.unlock();
            if constexpr (requires { renderer.watch_oldest(); }) {
                if (!ending) renderer.complete(false);
                else renderer.complete_within(idle_wait_ns);
            } else renderer.complete_within(idle_wait_ns);
            guard.lock();
            busy = false;
            finish_jobs();
            continue;
        }
        wake.wait(guard, [this] { return stopping || !jobs.empty(); });
        if (jobs.empty()) return;
        auto job = std::move(jobs.front());
        jobs.pop_front();
        renderer.queued_behind = jobs.size();
        const u64 number = ++started;
        busy = true;
        guard.unlock();
        done.notify_all();
        const u64 start = now_ns();
        if constexpr (requires { renderer.job_begins(); }) renderer.job_begins();
        job(renderer);
        renderer.complete(false);
        const u64 ran = now_ns() - start;
        if constexpr (requires { renderer.job_ended(u64{}); }) renderer.job_ended(ran);
        busy_time.fetch_add(ran, std::memory_order_relaxed);
        jsm::render_census.render_busy_ns.fetch_add(ran, std::memory_order_relaxed);
        guard.lock();
        busy = false;
        completing.emplace_back(number, renderer.submissions_made());
        recorded.store(number, std::memory_order_release);
        finish_jobs();
    }
}
