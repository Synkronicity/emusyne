#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "helpers/disc_reader.h"
#include "helpers/host_call.h"
#include "helpers/int.h"

namespace XBOX360 {

// A disc image's reads. The image is a mapped file: a page of it that is not in memory waits for the host's disk, and the
// drive is read with the machine's lock held. So a read is copied at once only where its bytes were read within the last
// minute; the rest are a thread's of its own, the drive busy meanwhile, and that thread then reads on past the end of each,
// as games read files in order.
//
// open and close are the host's (they start and end the thread); start and take, the machine's.
class disc_reader_thread {
public:
    static constexpr u64 CHUNK = 0x10000, AHEAD = 0x100000;
    static constexpr u32 KEPT_SECONDS = 60;

    ~disc_reader_thread() { close(); }

    // `came`: called on the reader's thread as a read is over. `needs`: asked before bytes of the image are read, false where they
    // cannot be (a folder's files, mapped as they are first needed); none: all of it is there.
    void open(const u8 *mapped, u64 size, void (*when_came)(void *), void *context, bool (*needs)(void *, u64, u64) = nullptr) {
        close();
        image = mapped;
        bytes = size;
        came = when_came;
        came_context = context;
        needed = needs;
        read_when = std::vector<std::atomic<u32>>(static_cast<size_t>((size + CHUNK - 1) / CHUNK));
        opened = std::chrono::steady_clock::now();
        stopping = false;
        asked = done = 0;
        failed = false;
        thread = std::thread([this] { run(); });
    }

    void close() {
        if (!thread.joinable()) return;
        {
            const std::lock_guard held(lock);
            stopping = true;
            latest.fetch_add(1, std::memory_order_release);
        }
        wake.notify_all();
        thread.join();
        image = nullptr;
        bytes = 0;
    }

    // `now`: the bytes copied before this returns, whatever it waits for (the fixed clock, whose runs are to repeat).
    disc_answers start(u64 offset, u8 *out, u64 count, bool now) {
        if (offset > bytes || count > bytes - offset) return DA_failed;
        if (now || in_memory(offset, count)) {
            // On the host: a machine in a VM leaves it for each page of the file it touches first (40 us or so: 10 to 30% of
            // a thread's time where Red Dead Redemption copies its disc to the hard disk), and for this once.
            struct copy { disc_reader_thread *self; u8 *to; u64 from; size_t count; bool there; } all{this, out, offset, static_cast<size_t>(count), false};
            host_call([](void *context) {
                copy &c = *static_cast<copy *>(context);
                c.there = c.self->has(c.from, c.count);
                if (c.there) std::memcpy(c.to, c.self->image + c.from, c.count);
                return 0;
            }, &all);
            if (!all.there) return DA_failed;
            at_once.fetch_add(1, std::memory_order_relaxed);
            return DA_done;
        }
        std::vector<u8> room(static_cast<size_t>(count)); // made here: the thread allocates nothing the machine reads
        {
            const std::lock_guard held(lock);
            asked_at = offset;
            into.swap(room);
            ++asked;
            latest.store(asked, std::memory_order_release);
        }
        wake.notify_one();
        late.fetch_add(1, std::memory_order_relaxed);
        return DA_started;
    }

    disc_answers take(u8 *out, u64 count) {
        const std::lock_guard held(lock);
        if (done != asked || given.size() != count) return DA_started;
        if (failed) return DA_failed;
        std::memcpy(out, given.data(), static_cast<size_t>(count));
        return DA_done;
    }

    std::atomic<u64> at_once{}, late{};
    // (A stall report's: the reads asked for and over, by number.)
    void counts(u32 &asked_now, u32 &done_now) {
        const std::lock_guard held(lock);
        asked_now = asked, done_now = done;
    }

private:
    [[nodiscard]] u32 seconds() const {
        return static_cast<u32>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - opened).count()) + 1;
    }
    [[nodiscard]] bool in_memory(u64 offset, u64 count) const {
        if (!count) return true;
        const u32 now = seconds();
        for (u64 c = offset / CHUNK; c <= (offset + count - 1) / CHUNK; ++c) {
            const u32 when = read_when[static_cast<size_t>(c)].load(std::memory_order_relaxed);
            if (!when || now - when > KEPT_SECONDS) return false;
        }
        return true;
    }
    [[nodiscard]] bool has(u64 offset, u64 count) const { return !needed || needed(came_context, offset, count); }
    // A chunk's pages brought into memory: a byte of each.
    void touch(u64 chunk) {
        const u64 from = chunk * CHUNK, to = std::min(from + CHUNK, bytes);
        if (!has(from, to - from)) return;
        for (u64 at = from; at < to; at += 0x1000) static_cast<void>(*const_cast<const volatile u8 *>(image + at));
        read_when[static_cast<size_t>(chunk)].store(seconds(), std::memory_order_relaxed);
    }
    void run() {
        std::vector<u8> mine;
        std::unique_lock held(lock);
        for (;;) {
            wake.wait(held, [this] { return stopping || asked != done; });
            if (stopping) return;
            const u32 id = asked;
            const u64 offset = asked_at;
            mine.swap(into);
            held.unlock();
            const u64 count = mine.size(), last = (offset + count - 1) / CHUNK;
            const bool there = has(offset, count);
            if (there) std::memcpy(mine.data(), image + offset, static_cast<size_t>(count));
            held.lock();
            if (id != asked) continue; // dropped: another was asked for meanwhile
            given.swap(mine);
            done = id;
            failed = !there;
            held.unlock();
            came(came_context);
            // The rest of its chunks, then those after it, until another read is asked for.
            const u64 end = std::min((offset + count + AHEAD) / CHUNK, (bytes - 1) / CHUNK);
            for (u64 c = offset / CHUNK; c <= std::max(last, end) && latest.load(std::memory_order_acquire) == id; ++c)
                if (!in_memory(c * CHUNK, 1)) touch(c);
            held.lock();
        }
    }

    const u8 *image{};
    u64 bytes{};
    void (*came)(void *){};
    void *came_context{};
    bool (*needed)(void *, u64, u64){};
    std::vector<std::atomic<u32>> read_when; // by chunk: the second it was last read in, from 1; 0 never
    std::chrono::steady_clock::time_point opened{};
    std::thread thread;
    std::mutex lock;
    std::condition_variable wake;
    std::vector<u8> into, given;
    u64 asked_at{};
    u32 asked{}, done{};
    std::atomic<u32> latest{};
    bool stopping{};
    bool failed{}; // the read that is over: its bytes could not be read
};

} // namespace XBOX360
