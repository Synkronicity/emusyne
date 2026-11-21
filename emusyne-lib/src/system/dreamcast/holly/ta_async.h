#pragma once
#include <atomic>
#include <thread>
#include <vector>
#include <functional>
#include <cstring>

#include "helpers/int.h"

#if defined(_MSC_VER)
  #include <intrin.h>
  #define TA_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
  #include <immintrin.h>
  #define TA_PAUSE() _mm_pause()
#elif defined(__aarch64__) || defined(__arm__)
  // ARM `yield` hint: a spin-loop backoff, not a scheduler yield
  #define TA_PAUSE() __asm__ __volatile__("yield" ::: "memory")
#else
  #define TA_PAUSE() std::this_thread::yield()
#endif

namespace DREAMCAST::HOLLY {

struct ta_burst { u8 b[32]; };

struct ta_async {
    void start(std::function<void(const u8 *)> fn) {
        if (started) return;
        process = std::move(fn);
        ring.resize(CAP);
        prod_head = 0;
        cached_tail = 0;
        head.store(0, std::memory_order_relaxed);
        tail.store(0, std::memory_order_relaxed);
        parked.store(false, std::memory_order_relaxed);
        stop_flag.store(false, std::memory_order_relaxed);
        worker = std::thread(&ta_async::worker_main, this);
        started = true;
    }

    ~ta_async() { stop(); }
    void stop() {
        if (!started) return;
        stop_flag.store(true, std::memory_order_release);
        head.fetch_add(1, std::memory_order_seq_cst);
        head.notify_one();
        if (worker.joinable()) worker.join();
        started = false;
    }

    [[nodiscard]] bool running() const { return started; }

    void submit(const u8 *data) {
        if (prod_head - cached_tail >= CAP) {
            cached_tail = tail.load(std::memory_order_acquire);
            while (prod_head - cached_tail >= CAP) {
                head.store(prod_head, std::memory_order_release);
                TA_PAUSE();
                cached_tail = tail.load(std::memory_order_acquire);
            }
        }
        std::memcpy(ring[prod_head & MASK].b, data, 32);
        prod_head++;
    }

    void publish() {
        head.store(prod_head, std::memory_order_seq_cst);
        if (parked.load(std::memory_order_seq_cst)) head.notify_one();
    }

    void drain() {
        if (!started) return;
        head.store(prod_head, std::memory_order_seq_cst);
        if (parked.load(std::memory_order_seq_cst)) head.notify_one();
        while (tail.load(std::memory_order_acquire) != prod_head) TA_PAUSE();
    }

private:
    void worker_main() {
        u64 consumed = 0;
        for (;;) {
            u64 published = head.load(std::memory_order_acquire);
            if (consumed == published) {
                for (i32 s = 0; s < 1024 && consumed == head.load(std::memory_order_acquire); s++) TA_PAUSE();
                published = head.load(std::memory_order_acquire);
                if (consumed == published) {
                    if (stop_flag.load(std::memory_order_acquire)) return;
                    parked.store(true, std::memory_order_seq_cst);
                    if (head.load(std::memory_order_seq_cst) == consumed) head.wait(consumed, std::memory_order_acquire);
                    parked.store(false, std::memory_order_seq_cst);
                    continue;
                }
            }
            if (stop_flag.load(std::memory_order_acquire)) return;
            while (consumed < published) {
                process(ring[consumed & MASK].b);
                consumed++;
            }
            tail.store(consumed, std::memory_order_release);
        }
    }

    std::function<void(const u8 *)> process;
    std::thread worker;
    std::vector<ta_burst> ring;
    u64 prod_head{0};
    u64 cached_tail{0};
    alignas(64) std::atomic<u64> head{0};
    alignas(64) std::atomic<u64> tail{0};
    alignas(64) std::atomic<bool> parked{false};
    std::atomic<bool> stop_flag{false};
    static constexpr u64 CAP = 1u << 16;
    static constexpr u64 MASK = CAP - 1;
    bool started{};
};

} // namespace DREAMCAST::HOLLY
