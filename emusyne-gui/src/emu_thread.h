#pragma once

#include <atomic>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <SDL3/SDL.h>
#include "app_trace.h"

class EmuThread {
public:
    using produce_fn = std::function<void()>;

    void start(produce_fn fn, produce_fn finish = {}, produce_fn pump = {}, produce_fn idle = {}) {
        if (th.joinable()) return;
        produce = std::move(fn);
        service = std::move(pump);
        owner_idle = std::move(idle);
        quit.store(false, std::memory_order_relaxed);
        th = std::thread([this, finish = std::move(finish)] {
            app_trace::emu_thread_begin();
            run_loop();
            if (finish) finish();
            app_trace::emu_thread_end();
        });
    }

    void stop() {
        if (!th.joinable()) return;
        quit.store(true, std::memory_order_relaxed);
        { std::lock_guard<std::mutex> lk(mtx); park_req = false; }
        cv.notify_all();
        th.join();
        produce = nullptr;
        service = nullptr;
        owner_idle = nullptr;
    }

    bool running() const { return th.joinable(); }

    void set_paused(bool p) { paused.store(p); }
    // Read after set_paused(true): true once the thread has seen the pause; it runs no frame until it is lifted.
    bool resting() const { return rests.load(); }

    void park() {
        if (!th.joinable()) { gui_owns = true; return; }
        std::unique_lock<std::mutex> lk(mtx);
        park_req = true;
        cv.notify_all();
        while (!parked && !quit.load(std::memory_order_relaxed)) {
            lk.unlock();
            if (service) service();
            lk.lock();
            cv.wait_for(lk, std::chrono::milliseconds(1),
                        [this] { return parked || quit.load(std::memory_order_relaxed); });
        }
        gui_owns = true;
    }

    void unpark() {
        gui_owns = false;
        if (!th.joinable()) return;
        { std::lock_guard<std::mutex> lk(mtx); park_req = false; }
        cv.notify_all();
    }

    bool gui_has_core() const { return gui_owns || !th.joinable(); }

    struct Guard {
        EmuThread &t; explicit Guard(EmuThread &e) : t(e) { t.park(); } ~Guard() { t.unpark(); }
    };

private:
    void run_loop() {
        // The main/UI thread inherits interactive QoS, while a raw std::thread may be placed on an
        // efficiency core, notably on Apple Silicon, or below the foreground scheduler class.
        SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
        while (!quit.load(std::memory_order_relaxed)) {
            {
                std::unique_lock<std::mutex> lk(mtx);
                if (park_req) {
                    parked = true;
                    cv.notify_all();
                    cv.wait(lk, [this] { return !park_req || quit.load(std::memory_order_relaxed); });
                    parked = false;
                }
            }
            if (quit.load(std::memory_order_relaxed)) break;
            if (owner_idle) owner_idle();
            rests.store(false);
            if (paused.load()) {
                rests.store(true);
                SDL_DelayNS(2'000'000ull);
                continue;
            }
            if (produce) {
                app_trace::emu_work(true);
                produce();
                app_trace::emu_work(false);
            } else {
                SDL_DelayNS(2'000'000ull);
            }
        }
    }

    std::thread th;
    produce_fn produce;
    produce_fn service;
    produce_fn owner_idle;
    std::atomic<bool> quit{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> rests{false};

    std::mutex mtx;
    std::condition_variable cv;
    bool park_req = false;
    bool parked = false;
    bool gui_owns = true;
};
