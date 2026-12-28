#pragma once
// A test's, XBOX360_ZPD_REUSE=n[,us]: every nth occlusion query's block put to another use between its event and its result, as a
// game does that frees it early (Far Cry 3, a vertex shader there: once in some fifteen runs). A pattern is stored over the block,
// and as the batch retires it has to stand, whole. With us, by a thread of its own at a chance moment within so many
// microseconds of the batch's recording, as another of the machine's threads would. Without, by settle_samples itself at the four
// places in turn that matter: before it looks at the block, between the look and the first store, and before each of the last two.
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "helpers/int.h"

struct zpd_reused {
    enum state : u32 { WAITING, BEING_WRITTEN, WRITTEN, LET_GO };
    u8 *block{};
    std::array<u32, 8> was{}; // as at the event
    std::chrono::steady_clock::time_point when{};
    u32 place{};
    std::atomic<u32> state{WAITING};
};

class zpd_reuse_test {
public:
    enum place : u32 { BEFORE_LOOK, BEFORE_STORES, BEFORE_COUNTS, BEFORE_LAST, PLACES };

    zpd_reuse_test(u32 every, u32 within_us, u32 mark) : every(every ? every : 1), within_us(within_us), mark(mark) {
        if (within_us) thread = std::thread([this] { run(); });
    }
    ~zpd_reuse_test() {
        {
            const std::lock_guard held(lock);
            stopping = true;
        }
        changed.notify_all();
        if (thread.joinable()) thread.join();
        say();
    }

    // A block to be written as its batch retires: null, or what is to happen to it.
    std::shared_ptr<zpd_reused> queue(u8 *block, const std::array<u32, 8> &was) {
        if (blocks++ % every) return nullptr;
        auto r = std::make_shared<zpd_reused>();
        r->block = block, r->was = was;
        r->place = within_us ? static_cast<u32>(PLACES) : static_cast<u32>(taken % PLACES);
        ++taken;
        if (within_us) {
            chance ^= chance << 13, chance ^= chance >> 7, chance ^= chance << 17;
            r->when = std::chrono::steady_clock::now() + std::chrono::microseconds(chance % within_us);
            {
                const std::lock_guard held(lock);
                waiting.push_back(r);
            }
            changed.notify_all();
        }
        return r;
    }
    void at(zpd_reused &r, place here) {
        if (r.place != here) return;
        write(r);
        r.state = zpd_reused::WRITTEN;
    }
    // The block's result written, or not: what became of the pattern. The result is then put there, for the game.
    void check(zpd_reused &r, const u32 (&result)[8]) {
        u32 s = zpd_reused::WAITING;
        if (r.state.compare_exchange_strong(s, zpd_reused::LET_GO)) {
            ++unused;
            return;
        }
        while ((s = r.state.load(std::memory_order_acquire)) == zpd_reused::BEING_WRITTEN) std::this_thread::yield();
        if (s != zpd_reused::WRITTEN) {
            ++late;
            return;
        }
        u32 stand = 0, results = 0;
        for (u32 n = 0; n < 8; ++n) {
            const u32 w = word(r, n).load(std::memory_order_acquire);
            if (w == (PATTERN | n)) ++stand;
            else if (w == result[n]) ++results;
        }
        auto &c = counts[r.place];
        ++(stand == 8 ? c.stood : stand + results < 8 ? c.again : stand ? c.part : c.lost);
        for (const u32 n : {0u, 1u, 2u, 3u, 6u, 4u, 5u, 7u}) {
            u32 old = PATTERN | n;
            word(r, n).compare_exchange_strong(old, result[n], std::memory_order_acq_rel);
        }
    }

private:
    static constexpr u32 PATTERN = 0x5eed0000u;
    const u32 every, within_us, mark;
    u64 blocks{}, taken{}, unused{}, late{}, chance = 0x9E3779B97F4A7C15ull;
    struct count {
        u64 stood{}, lost{}, part{}, again{};
    };
    std::array<count, PLACES + 1> counts{};
    std::vector<std::shared_ptr<zpd_reused>> waiting;
    std::mutex lock;
    std::condition_variable changed;
    bool stopping{};
    std::thread thread;

    static std::atomic_ref<u32> word(const zpd_reused &r, u32 n) { return std::atomic_ref<u32>(*reinterpret_cast<u32 *>(r.block + 4 * n)); }
    static void write(const zpd_reused &r) {
        for (u32 n = 0; n < 8; ++n) word(r, n).store(PATTERN | n, std::memory_order_relaxed);
    }
    void run() {
        std::unique_lock held(lock);
        while (!stopping) {
            if (waiting.empty()) {
                changed.wait(held);
                continue;
            }
            size_t first = 0;
            for (size_t i = 1; i < waiting.size(); ++i)
                if (waiting[i]->when < waiting[first]->when) first = i;
            if (const auto when = waiting[first]->when; std::chrono::steady_clock::now() < when) {
                changed.wait_until(held, when);
                continue;
            }
            const std::shared_ptr<zpd_reused> r = std::move(waiting[first]);
            waiting[first] = std::move(waiting.back());
            waiting.pop_back();
            held.unlock();
            if (u32 s = zpd_reused::WAITING; r->state.compare_exchange_strong(s, zpd_reused::BEING_WRITTEN)) {
                // (Its result there already: the game may have the block again, for something of its own.)
                bool still = true;
                for (u32 n = 0; n < 8; ++n) {
                    const u32 w = word(*r, n).load(std::memory_order_relaxed);
                    still = still && (w == r->was[n] || w == mark);
                }
                if (still) write(*r);
                r->state.store(still ? zpd_reused::WRITTEN : zpd_reused::LET_GO, std::memory_order_release);
            }
            held.lock();
        }
    }
    void say() const {
        static constexpr const char *WHERE[PLACES + 1] = {"before the look", "between the look and the stores", "before the pass counts", "before the last word", "by a thread"};
        std::fprintf(stderr, "[xenos zpd] test: %llu of %llu query blocks put to another use before their result; %llu more retired first, %llu had their result\n",
                     static_cast<unsigned long long>(taken - unused - late), static_cast<unsigned long long>(blocks), static_cast<unsigned long long>(unused),
                     static_cast<unsigned long long>(late));
        for (u32 p = 0; p <= PLACES; ++p)
            if (const count &c = counts[p]; c.stood + c.lost + c.part + c.again)
                std::fprintf(stderr, "[xenos zpd] test: %s: %llu stand whole, %llu written over, %llu in part, %llu used again by the game since\n", WHERE[p],
                             static_cast<unsigned long long>(c.stood), static_cast<unsigned long long>(c.lost), static_cast<unsigned long long>(c.part),
                             static_cast<unsigned long long>(c.again));
    }
};
