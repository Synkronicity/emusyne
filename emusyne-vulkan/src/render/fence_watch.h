#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <pthread.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "render/vk_dispatch.h"

// Waits for one fence at a time on a thread of its own, so that a render worker with nothing to record sleeps until either a job
// comes or the GPU is done with its oldest batch. (It had waited for the fence 200 us at a time to see a job that came
// meanwhile. AMD's Windows driver takes any timeout below a millisecond as none: the worker asked 190,000 times a second.)
class fence_watch {
public:
    // Called on that thread each time a watched fence has passed; set before the first watch().
    std::function<void()> passed;
    // Where set (before the first watch()): asked each quarter of a second a watched fence has not passed, whether to give it
    // up as passed (the device lost: a fence given to a submission that failed never signals).
    std::function<bool(VkFence)> given_up;

    ~fence_watch() { end(); }
    // The thread ended, its last call of `passed` over; the next watch() starts another.
    void end() {
        if (!thread.joinable()) return;
        {
            const std::lock_guard held(lock);
            stopping = true;
        }
        wake.notify_one();
        thread.join();
        stopping = false;
    }
    // `fence`, submitted, to be waited for; nothing where one is already.
    void watch(VkDevice of, VkFence fence) {
        {
            const std::lock_guard held(lock);
            if (watched) return;
            device = of, watched = fence;
            if (!thread.joinable()) thread = std::thread([this] { loop(); });
        }
        wake.notify_one();
    }
    // Before a passed fence is reset or destroyed: once the thread is out of its wait for it.
    void let_go(VkFence fence) {
        std::unique_lock held(lock);
        ended.wait(held, [&] { return watched != fence; });
    }

private:
    void loop() {
#if defined(__APPLE__)
        pthread_setname_np("fence watch");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif !defined(_WIN32)
        pthread_setname_np(pthread_self(), "fence watch");
#endif
        std::unique_lock held(lock);
        for (;;) {
            wake.wait(held, [this] { return stopping || watched; });
            if (!watched) return;
            const VkFence fence = watched;
            held.unlock();
            if (!given_up) vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            else
                while (vkWaitForFences(device, 1, &fence, VK_TRUE, 250'000'000) == VK_TIMEOUT && !given_up(fence)) {}
            held.lock();
            watched = VK_NULL_HANDLE;
            ended.notify_all();
            held.unlock();
            if (passed) passed();
            held.lock();
        }
    }
    std::thread thread;
    std::mutex lock;
    std::condition_variable wake, ended;
    VkDevice device{};
    VkFence watched{};
    bool stopping{};
};
