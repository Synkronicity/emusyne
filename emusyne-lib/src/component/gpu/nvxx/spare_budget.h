#pragma once
#include "helpers/int.h"
#include <atomic>
#include <cstddef>
#include <vector>

namespace NVxx {
// Vertex and index buffers kept for reuse: the recording's own pools and the batches' share one budget of capacity
// bytes, so a scene that grows them (draws joined into one) can't make them hold the heap. A buffer grown past a joined
// draw's first reserve is freed instead of kept. The recording thread alone touches its pools and the batches' are under
// their lock; the byte count is one atomic both update, so the total stays exact and under most_bytes.
struct spare_budget {
    static constexpr size_t most_bytes = static_cast<size_t>(256) << 20;
    static constexpr size_t one_most = static_cast<size_t>(64) << 10;
    static constexpr size_t most_count = 8192;
    std::atomic<size_t> bytes{};
    // Keeps v (true) if its pool and the budget have room; otherwise v stays with the caller, to be freed there.
    template<class T> bool keep(std::vector<std::vector<T>> &pool, std::vector<T> &v) {
        const size_t size = v.capacity() * sizeof(T);
        if (!size || size > one_most || pool.size() >= most_count) return false;
        size_t now = bytes.load(std::memory_order_relaxed);
        do {
            if (now + size > most_bytes) return false;
        } while (!bytes.compare_exchange_weak(now, now + size, std::memory_order_relaxed));
        pool.push_back(std::move(v));
        return true;
    }
    template<class T> void take(std::vector<std::vector<T>> &pool, std::vector<T> &v) {
        if (pool.empty()) return;
        bytes.fetch_sub(pool.back().capacity() * sizeof(T), std::memory_order_relaxed);
        v.swap(pool.back());
        pool.pop_back();
    }
    // From one pool to another: the total is unchanged, and those over the count are freed.
    template<class T> void move(std::vector<std::vector<T>> &to, std::vector<std::vector<T>> &from) {
        for (auto &v : from)
            if (to.size() < most_count) to.push_back(std::move(v));
            else bytes.fetch_sub(v.capacity() * sizeof(T), std::memory_order_relaxed);
        from.clear();
    }
};

}
