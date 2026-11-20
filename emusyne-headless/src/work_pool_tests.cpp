#include "helpers/work_pool.h"
#include <chrono>
#include <cstdio>
#include <future>
#include <set>

int main() {
    int failures = 0;
    WorkPool pool;
    if (!pool.prepare_workers([] { return false; })) ++failures; // no workers
    pool.start(3);
    std::set<std::thread::id> visited;
    if (!pool.prepare_workers([&] { return visited.insert(std::this_thread::get_id()).second; }) ||
        visited.size() != 3) ++failures;
    int calls = 0;
    if (pool.prepare_workers([&] { ++calls; return false; }) || calls != 3) ++failures;
    visited.clear();
    if (!pool.prepare_workers([&] { return visited.insert(std::this_thread::get_id()).second; }) ||
        visited.size() != 3) ++failures;
    pool.seal_size();
    pool.stop();
    pool.start(3);
    if (pool.size() != 0) ++failures;
    std::printf("[work-pool] per-worker preparation, failure propagation, repeat barrier, sealed start: %d failures\n", failures);

    // parallel_for waits for its indices, not for the workers: with every worker held in a LOW job (a
    // compile), the caller runs every index itself and returns while they are still held.
    int loop_failures = 0;
    WorkPool busy;
    busy.start(2);
    std::atomic<bool> release{false};
    std::atomic<int> held{0};
    for (int w = 0; w < 2; ++w) busy.submit_low([&](int) { ++held; while (!release) std::this_thread::yield(); });
    while (held < 2) std::this_thread::yield();
    std::vector<std::atomic<int>> ran(1000);
    auto returned = std::async(std::launch::async, [&] { busy.parallel_for(1000, [&](int i) { ++ran[i]; }); });
    if (returned.wait_for(std::chrono::seconds(5)) != std::future_status::ready) ++loop_failures;
    release = true;
    returned.wait();
    for (auto &n : ran) loop_failures += n != 1;
    // Idle workers: each index still runs exactly once; the late copies left in the queue find nothing.
    std::vector<std::atomic<int>> again(1000);
    busy.parallel_for(1000, [&](int i) { ++again[i]; });
    for (auto &n : again) loop_failures += n != 1;
    busy.stop();
    std::printf("[work-pool] parallel_for beside busy workers, each index once: %d failures\n", loop_failures);
    failures += loop_failures;
    return failures ? 1 : 0;
}
