#include "raw_disc_source.h"
#include "disc_image.h"
#include "host_memory.h"
#include "qcow2_host.h"
#include "helpers/machine_nvram.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

u64 (*raw_disc_spare_memory)(){};
bool (*qcow2_disk_before)(qcow2_disk_steps step){};

namespace {
// The disc image's plain bytes (disc_image: an .iso, or a compressed one), read at offsets from any thread.
class positional_file {
public:
    bool open(const char *path) {
        std::string error;
        image = open_disc_image(path, error);
        if (!image) std::fprintf(stderr, "[disc] %s: %s\n", path, error.c_str());
        return image != nullptr;
    }
    bool read(u64 offset, void *out, u64 bytes) const { return image && image->read(offset, out, bytes); }
    void low_priority() const {
        if (image) image->low_priority();
    }
    bool read_ahead(u64 most_bytes) const { return image && image->read_ahead(most_bytes); }
    [[nodiscard]] bool chd() const { return image && !std::strcmp(image->kind(), "CHD"); }
    void close() { image.reset(); }
private:
    std::unique_ptr<disc_image> image;
};

u8 *reserve(u64 bytes) {
#if defined(_WIN32)
    return static_cast<u8 *>(VirtualAlloc(nullptr, SIZE_T(bytes), MEM_RESERVE, PAGE_NOACCESS));
#else
    // Anonymous pages take memory only once touched.
    void *p = mmap(nullptr, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<u8 *>(p);
#endif
}
bool commit(u8 *at, u64 bytes) {
#if defined(_WIN32)
    return VirtualAlloc(at, SIZE_T(bytes), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return true;
#endif
}
// Their pages go back to the system and read as zero until they are committed again.
void give_back(u8 *at, u64 bytes) {
#if defined(_WIN32)
    VirtualFree(at, SIZE_T(bytes), MEM_DECOMMIT);
#else
    mmap(at, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
#endif
}
void release(u8 *p, u64 bytes) {
    if (!p) return;
#if defined(_WIN32)
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, static_cast<size_t>(bytes));
#endif
}
bool all_zero(const u8 *p, u64 bytes) {
    u64 any = 0, i = 0;
    for (; i + 8 <= bytes; i += 8) { u64 v; std::memcpy(&v, p + i, 8); any |= v; }
    for (; i < bytes; ++i) any |= p[i];
    return !any;
}
std::atomic<u64> resident{};
u64 spare_memory() {
    return raw_disc_spare_memory ? raw_disc_spare_memory() : host_spare_memory(resident.load(std::memory_order_relaxed));
}
constexpr auto late_soon = std::chrono::microseconds(100);

// A request the machine does not wait for, one at a time on a thread of its own: what is over in a moment is
// answered at once. One asked while a dropped one runs waits behind it there; the dropped one's answer is not given,
// and work that waits can see it was dropped and stop.
class late_answers {
public:
    // A read into `data`, or with `writing` a write of it. `id` names the request, for dropped().
    using work = std::function<bool(u64 id, bool writing, u64 offset, u8 *data, u64 bytes)>;
    late_answers() = default;
    late_answers(const late_answers &) = delete;
    late_answers &operator=(const late_answers &) = delete;
    ~late_answers() { stop(); }
    // `changed` is called when a request is asked or dropped, to wake work that waits.
    void start(work run, std::function<void()> on_change = {}) {
        doing = std::move(run);
        changed = std::move(on_change);
        worker = std::thread([this] {
            std::unique_lock<std::mutex> hold(lock);
            std::vector<u8> into;
            while (true) {
                ask.wait(hold, [this] { return stopping || asked != done; });
                if (stopping) return;
                const u64 id = asked, at = offset;
                const bool write = writing;
                if (write) into.swap(given);
                else into.resize(static_cast<size_t>(count));
                hold.unlock();
                const bool good = doing(id, write, at, into.data(), into.size());
                hold.lock();
                if (id != asked) continue;
                if (write) into.clear(); // nothing to give back
                into.swap(bytes);
                ok = good;
                done = id;
                answered.notify_all();
            }
        });
    }
    // A write still waiting is dropped: the machine never heard it was taken.
    void stop() {
        if (!worker.joinable()) return;
        drop();
        {
            const std::lock_guard<std::mutex> hold(lock);
            stopping = true;
        }
        ask.notify_all();
        worker.join();
    }
    [[nodiscard]] bool running() const { return worker.joinable(); }
    [[nodiscard]] bool dropped(u64 id) const { return latest.load(std::memory_order_acquire) != id; }
    disc_answers begin(u64 at, u8 *out, u64 bytes_asked, const u8 *in = nullptr) {
        std::unique_lock<std::mutex> hold(lock);
        ++asked;
        latest.store(asked, std::memory_order_release);
        offset = at;
        count = bytes_asked;
        writing = in != nullptr;
        if (in) given.assign(in, in + bytes_asked);
        taken = false;
        ask.notify_all();
        hold.unlock();
        if (changed) changed();
        hold.lock();
        if (!answered.wait_for(hold, late_soon, [this] { return done == asked; })) return DA_started;
        // A write gives nothing back.
        return answer(out, in ? 0 : bytes_asked);
    }
    // What is under way is not wanted: a write it has not done is not done, and no answer is given.
    void drop() {
        {
            const std::lock_guard<std::mutex> hold(lock);
            if (done != asked) {
                done = ++asked;
                latest.store(asked, std::memory_order_release);
            }
            taken = true;
        }
        if (changed) changed();
    }
    disc_answers take(u8 *out, u64 bytes_asked) {
        const std::lock_guard<std::mutex> hold(lock);
        return done == asked && !taken ? answer(out, bytes_asked) : DA_started;
    }

private:
    // With `lock` held.
    disc_answers answer(u8 *out, u64 bytes_asked) {
        taken = true;
        if (!ok || bytes_asked != bytes.size()) return DA_failed;
        if (bytes_asked && out) std::memcpy(out, bytes.data(), static_cast<size_t>(bytes_asked));
        return DA_done;
    }
    work doing;
    std::function<void()> changed;
    std::atomic<u64> latest{};
    u64 asked{}, done{}, offset{}, count{};
    std::vector<u8> bytes, given;
    bool writing{}, ok{}, taken{}, stopping{};
    std::mutex lock;
    std::condition_variable ask, answered;
    std::thread worker;
};

constexpr u64 chunk = static_cast<u64>(8) << 20;
constexpr u64 block = static_cast<u64>(64) << 10;
constexpr u64 copy_check_every = static_cast<u64>(16) << 20;
constexpr u64 decompress_ahead = static_cast<u64>(256) << 20;
constexpr u64 none = ~static_cast<u64>(0);
constexpr auto watch_every = std::chrono::seconds(1);
enum : u8 { in_file = 0, in_memory = 1, empty = 2 };

struct raw_disc {
    // Reads on one synchronous handle take turns.
    positional_file file, loading;
    std::string what;
    u64 base{}, size{};
    u8 *memory{};
    bool ahead{};
    std::vector<std::atomic<u8>> state;
    std::vector<u8> done;
    const u64 margin{host_memory_margin()}; // left free
    std::atomic<u64> jump{none};
    std::atomic<u64> held{};
    std::atomic<bool> stop{};
    std::thread loader;
    // A read out of memory and giving that memory back take turns.
    std::mutex pages;
    std::mutex sleep;
    std::condition_variable wake;
    u64 last_read{};
    late_answers late;
    // The copy or the read-ahead begun at the first read (begin_copy), not at attach: a machine that
    // reads the image itself (the Xbox 360's drive maps the file) never asks, and none is made. One
    // made for it had held up to 8 GB of memory and read the whole disc at its power-on for nothing.
    enum class deferred : u8 { none, read_ahead, copy } waiting{deferred::none};
    std::once_flag begun;
    void begin_copy() {
        if (waiting == deferred::none) return;
        std::call_once(begun, [this] {
            if (waiting == deferred::read_ahead) {
                std::fprintf(stderr, "[disc] %s: %.1f GB, read ahead into the system's file cache\n", what.c_str(),
                             static_cast<f64>(size) / (1 << 30));
                loader = std::thread([this] { read_ahead(); });
            } else {
                std::fprintf(stderr, "[disc] %s: loading what %.1f GB hold into memory\n", what.c_str(), static_cast<f64>(size) / (1 << 30));
                loader = std::thread([this] {
                    load();
                    watch();
                });
            }
        });
    }
    ~raw_disc() {
        late.stop();
        {
            const std::lock_guard<std::mutex> hold(sleep);
            stop.store(true, std::memory_order_relaxed);
        }
        wake.notify_all();
        if (loader.joinable()) loader.join();
        resident.fetch_sub(held.load(std::memory_order_relaxed), std::memory_order_relaxed);
        release(memory, size);
    }
    [[nodiscard]] bool known(u64 offset, u64 bytes) const {
        if (!memory) return false;
        for (u64 b = offset / block; b <= (offset + bytes - 1) / block; ++b)
            if (state[b].load(std::memory_order_acquire) == in_file) return false;
        return true;
    }
    void copy_out(u64 offset, u8 *out, u64 bytes) const {
        while (bytes) {
            const u64 b = offset / block, n = std::min(bytes, (b + 1) * block - offset);
            if (state[b].load(std::memory_order_acquire) == in_memory) std::memcpy(out, memory + offset, n);
            else std::memset(out, 0, n);
            offset += n; out += n; bytes -= n;
        }
    }
    bool read(u64 offset, u8 *out, u64 bytes) {
        if (offset > size || bytes > size - offset) return false;
        if (!bytes) return true;
        begin_copy();
        if (memory) {
            const std::lock_guard<std::mutex> hold(pages);
            last_read = offset / chunk;
            if (known(offset, bytes)) {
                copy_out(offset, out, bytes);
                return true;
            }
        }
        if (memory || ahead) jump.store(offset / chunk, std::memory_order_relaxed);
        return file.read(base + offset, out, bytes);
    }
    disc_answers start(u64 offset, u8 *out, u64 bytes) {
        if (offset > size || bytes > size - offset) return DA_failed;
        if (!bytes) return DA_done;
        begin_copy();
        if (memory) {
            const std::lock_guard<std::mutex> hold(pages);
            if (known(offset, bytes)) {
                last_read = offset / chunk;
                copy_out(offset, out, bytes);
                return DA_done;
            }
        }
        if (!late.running()) return read(offset, out, bytes) ? DA_done : DA_failed;
        return late.begin(offset, out, bytes);
    }
    // The next chunk to load, from where the game last read the file.
    u64 next_chunk(u64 cursor) {
        if (const u64 asked = jump.exchange(none, std::memory_order_relaxed); asked != none) cursor = asked;
        const u64 chunks = done.size();
        for (u64 n = 0; n < chunks && done[cursor]; ++n) cursor = (cursor + 1) % chunks;
        return cursor;
    }
    bool load_chunk(u64 at, u8 *out, u64 bytes) const {
        if (loading.read(base + at, out, bytes)) return true;
        std::fprintf(stderr, "[disc] %s: a read of the load failed at %.1f GB: the rest is read as asked\n", what.c_str(),
                     static_cast<f64>(at) / (1 << 30));
        return false;
    }
    // `room`: what the loader may still take before it asks the system again.
    bool take(u64 b, u64 &room) {
        const u64 at = b * block, n = std::min(block, size - at);
        if (room < n || !commit(memory + at, n)) return false;
        room -= n;
        resident.fetch_add(n, std::memory_order_relaxed);
        held.fetch_add(n, std::memory_order_relaxed);
        return true;
    }
    // The chunk of the copy farthest from where the game reads goes back to the system: its blocks are the
    // file's again.
    bool give_back_one() {
        const std::lock_guard<std::mutex> hold(pages);
        const u64 chunks = done.size();
        for (u64 n = 0; n < chunks; ++n) {
            const u64 c = (last_read + chunks / 2 + n) % chunks, at = c * chunk, end = std::min(size, at + chunk);
            u64 freed = 0;
            for (u64 b = at / block; b * block < end; ++b)
                if (state[b].load(std::memory_order_relaxed) == in_memory) {
                    state[b].store(in_file, std::memory_order_release);
                    freed += std::min(block, size - b * block);
                }
            if (!freed) continue;
            give_back(memory + at, end - at);
            resident.fetch_sub(freed, std::memory_order_relaxed);
            held.fetch_sub(freed, std::memory_order_relaxed);
            return true;
        }
        return false;
    }
    // For as long as the disc is in: short of half the margin, memory goes back until three quarters of it
    // are free, a share each second, as macOS takes a while to see it. What went back is not loaded again.
    void watch() {
        constexpr u32 share = 64;
        bool said = false, giving = false;
        std::unique_lock<std::mutex> hold(sleep);
        while (held.load(std::memory_order_relaxed)) {
            wake.wait_for(hold, watch_every);
            if (stop.load(std::memory_order_relaxed)) return;
            giving = spare_memory() < (giving ? margin / 4 * 3 : margin / 2);
            if (!giving) continue;
            for (u32 n = 0; n < share && spare_memory() < margin / 4 * 3 && give_back_one(); ++n) {}
            if (!said) std::fprintf(stderr, "[disc] %s: this machine is short of memory: its copy goes back, and is read as asked\n", what.c_str());
            said = true;
        }
    }
    void load() {
        const auto started = std::chrono::steady_clock::now();
        const u64 chunks = done.size();
        std::vector<u8> staging(static_cast<size_t>(std::min(chunk, size)));
        u64 cursor = 0, left = chunks, room = 0;
        bool short_of_memory = false;
        while (left && !stop.load(std::memory_order_relaxed) && !short_of_memory) {
            const u64 c = next_chunk(cursor), at = c * chunk, n = std::min(chunk, size - at), spare = spare_memory();
            room = spare > margin ? spare - margin : 0;
            if (!load_chunk(at, staging.data(), n)) return;
            for (u64 off = 0; off < n && !short_of_memory; off += block) {
                const u64 b = (at + off) / block, m = std::min(block, n - off);
                if (state[b].load(std::memory_order_relaxed) != in_file) continue;
                if (all_zero(staging.data() + off, m)) {
                    state[b].store(empty, std::memory_order_release);
                    continue;
                }
                // Taken, filled and marked in one turn: give_back_one, between them, would hand back a block about
                // to be marked as in memory.
                const std::lock_guard<std::mutex> hold(pages);
                if (take(b, room)) {
                    std::memcpy(memory + at + off, staging.data() + off, m);
                    state[b].store(in_memory, std::memory_order_release);
                } else short_of_memory = true;
            }
            done[c] = 1;
            cursor = (c + 1) % chunks;
            --left;
        }
        const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - started).count();
        const f64 data = static_cast<f64>(held.load(std::memory_order_relaxed)) / (1 << 20);
        if (short_of_memory)
            std::fprintf(stderr, "[disc] %s: memory ran short after %.0f MB of its data (%.1f s): the rest is read as asked\n",
                         what.c_str(), data, seconds);
        else if (!left)
            std::fprintf(stderr, "[disc] %s: in memory, %.1f s (%.0f MB of data, the rest empty)\n", what.c_str(), seconds, data);
    }
    // The system's cache holds what this reads and counts it as free, so what is spare at the start bounds it
    // and not what is spare as it goes.
    void read_ahead() {
        const auto started = std::chrono::steady_clock::now();
        const u64 spare = spare_memory(), most = spare > margin ? spare - margin : 0;
        std::vector<u8> staging(static_cast<size_t>(std::min(chunk, size)));
        u64 cursor = 0, total = 0;
        while (total < size) {
            if (stop.load(std::memory_order_relaxed)) return;
            const u64 c = next_chunk(cursor), at = c * chunk, n = std::min(chunk, size - at);
            if (n > most - total || spare_memory() < margin) break;
            if (!load_chunk(at, staging.data(), n)) return;
            done[c] = 1;
            cursor = (c + 1) % done.size();
            total += n;
        }
        const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - started).count();
        std::fprintf(stderr, "[disc] %s: %.0f MB read ahead, %.1f s%s\n", what.c_str(), static_cast<f64>(total) / (1 << 20),
                     seconds, total < size ? ": the rest is read as asked" : "");
    }
};
disc_answers start_bytes(void *ctx, u64 offset, u8 *out, u64 bytes) {
    return static_cast<raw_disc *>(ctx)->start(offset, out, bytes);
}
disc_answers take_bytes(void *ctx, u8 *out, u64 bytes) { return static_cast<raw_disc *>(ctx)->late.take(out, bytes); }
void drop_bytes(void *ctx) { static_cast<raw_disc *>(ctx)->late.drop(); }
bool read_bytes(void *ctx, u64 offset, u8 *out, u64 bytes) {
    return static_cast<raw_disc *>(ctx)->read(offset, out, bytes);
}

bool attach_disc(multi_file_set *mfs, const char *path, u64 offset, u64 size, const char *what) {
    auto disc = std::make_shared<raw_disc>();
    disc->what = what;
    disc->base = offset;
    disc->size = size;
    if (!size || !disc->file.open(path)) {
        std::fprintf(stderr, "[disc] %s: cannot open %s\n", what, path);
        return false;
    }
    CHD_LOAD_MODE mode = mfs->chd_mode;
    if (mode == CHD_AUTO) mode = size < host_physical_memory() / 4 ? CHD_ASYNC : CHD_READ_AHEAD;
#if defined(__ANDROID__)
    // Android takes an app's anonymous memory back well before it runs out. The kernel's cache of
    // the file holds a disc as well and lets it go for free.
    if (mode != CHD_TO_RAM && mode != CHD_STREAM) {
        mode = CHD_STREAM;
        std::fprintf(stderr, "[disc] %s: read as asked (Android: the system's file cache holds it)\n", what);
    }
#endif
    if (mode != CHD_STREAM && mode != CHD_READ_AHEAD && too_large_to_load(size)) {
        mode = CHD_READ_AHEAD;
        std::fprintf(stderr, "[disc] %s: %.1f GB is more than half this computer's memory (%.1f GB): not held in it\n",
                     what, static_cast<f64>(size) / (1 << 30), static_cast<f64>(host_physical_memory()) / (1 << 30));
    }
    if (mode == CHD_READ_AHEAD) {
        const u64 spare = spare_memory(), room = std::min(spare > disc->margin ? spare - disc->margin : 0, decompress_ahead);
        if (room && disc->file.read_ahead(room))
            std::fprintf(stderr, "[disc] %s: %.1f GB, decompressed ahead of the reads (%.0f MB of it at most)\n", what,
                         static_cast<f64>(size) / (1 << 30), static_cast<f64>(room) / (1 << 20));
        else if (disc->file.chd())
            std::fprintf(stderr, "[disc] %s: no memory to spare to decompress ahead: read as asked\n", what);
        else if (!disc->loading.open(path)) std::fprintf(stderr, "[disc] %s: read as asked\n", what);
        else {
            disc->ahead = true;
            disc->done.assign((size + chunk - 1) / chunk, 0);
            disc->loading.low_priority();
            disc->waiting = raw_disc::deferred::read_ahead;
        }
    } else if (mode != CHD_STREAM) {
        const u64 spare = spare_memory();
        if (spare < disc->margin)
            std::fprintf(stderr, "[disc] %s: this machine has no memory to spare (%.1f GB free): read as asked\n",
                         what, static_cast<f64>(spare) / (1 << 30));
        else if (!disc->loading.open(path) || !(disc->memory = reserve(size)))
            std::fprintf(stderr, "[disc] %s: no room for %.1f GB: read as asked\n", what, static_cast<f64>(size) / (1 << 30));
        else {
            disc->state = std::vector<std::atomic<u8>>((size + block - 1) / block);
            disc->done.assign((size + chunk - 1) / chunk, 0);
            if (mode == CHD_TO_RAM) {
                std::fprintf(stderr, "[disc] %s: loading what %.1f GB hold into memory before it starts\n", what,
                             static_cast<f64>(size) / (1 << 30));
                disc->load();
                disc->loader = std::thread([raw = disc.get()] { raw->watch(); });
            } else {
                disc->loading.low_priority();
                disc->waiting = raw_disc::deferred::copy;
            }
        }
    }
    mfs->disc_rd = {};
    mfs->disc_rd.ctx = disc.get();
    mfs->disc_rd.read_bytes = &read_bytes;
    mfs->disc_rd.start = &start_bytes;
    mfs->disc_rd.take = &take_bytes;
    mfs->disc_rd.drop = &drop_bytes;
    mfs->disc_rd.bytes = size;
    disc->late.start([raw = disc.get()](u64, bool writing, u64 offset, u8 *out, u64 bytes) {
        return !writing && raw->read(offset, out, bytes);
    });
    mfs->disc_source = disc;
    return true;
}

constexpr auto write_back_idle = std::chrono::seconds(1);
// After a quiet as long as write_back_longest, the first writes go out sooner: a game's save, which a process killed outright
// loses while the tables do not have it. Each write-back flushes the host's drive, so one that writes all the time gets no
// more of them for it.
constexpr auto write_back_soon = std::chrono::milliseconds(200);
constexpr auto write_back_longest = std::chrono::seconds(5);
// What the machine wrote and the image does not have yet, at most: past it a write waits. A flush waits for all of
// it, and a game's driver gives up on a flush that takes long: the queue holds what the image takes in about a
// quarter of a second, by how long its writes have taken.
constexpr u64 queue_bytes_limit = static_cast<u64>(64) << 20;
constexpr u64 queue_writes_limit = 4096;
constexpr u64 queue_writes_least = 16;
constexpr f64 queue_seconds = 0.25;
// Until it has seen writes go in, it takes the image for a slow one.
constexpr f64 queue_first_write_seconds = queue_seconds / 256;
constexpr auto queue_retry = std::chrono::seconds(1);
constexpr u64 copy_step = 4;      // blocks
constexpr u64 copy_window = 128; // blocks
// The load waits this long after the machine last used the image: on a slow drive it would slow the game.
constexpr auto copy_yield = std::chrono::milliseconds(50);

struct QUEUED_WRITE {
    u64 offset{};
    std::vector<u8> bytes;
};
using queued_write = std::shared_ptr<const QUEUED_WRITE>;

struct qcow2_disk {
    std::unique_ptr<qcow2::image> image;
    std::unique_ptr<qcow2_host::mapped_nvram> nvram;
    std::string what;
    u64 size{};
    bool in_place{};
    // A raw disk (qcow2_host::is_raw_xbox_disk), seen through tables made in memory that map every cluster: it is not
    // copied into memory (all of it would count as data) and keeps what a discard would drop, which the next start's
    // tables would map again.
    bool raw{};
    u8 *changed{};
    std::vector<u8> dirty;
    bool failed{};
    // `users`, taken before it, keeps all but the write-back out while whoever holds both lets `lock` go to wait
    // for an epoch: it is in the middle of a change.
    std::mutex users;
    std::mutex lock;
    std::condition_variable wake;
    std::condition_variable epoch_done;
    u32 epoch_waiters{};
    std::thread writer;
    bool waiting{};
    bool stopping{};
    std::chrono::steady_clock::time_point first_write, last_write, written_back;
    // The machine's side of a disk written in place, under `front`, which is never held while `lock` is taken:
    // what it wrote and the image does not have yet, oldest first, and a copy of the disk. A block the copy
    // has is newest there; one in the image is newest there with what is queued over it.
    std::mutex front;
    std::condition_variable queue_ready, queue_moved;
    std::deque<queued_write> queue;
    u64 queued_bytes{}, queued_ever{}, pushed_ever{};
    // For the line it closes with: what the machine wrote in all, when last (under `front`); when the tables last went out,
    // and how often (under `lock`).
    u64 wrote_bytes{};
    std::chrono::system_clock::time_point wrote_at{}, tables_at{};
    // qcow2_disk_writes: the writes past a place, and the last one's time (with `front` held).
    u64 watched_from{~u64{0}}, watched_writes{};
    std::chrono::steady_clock::time_point watched_at{};
    u64 tables_out{};
    void note_tables() {
        tables_at = std::chrono::system_clock::now();
        ++tables_out;
    }
    static std::string clock_text(std::chrono::system_clock::time_point at) {
        if (at == std::chrono::system_clock::time_point{}) return "never";
        const std::time_t t = std::chrono::system_clock::to_time_t(at);
        std::tm local{};
#ifdef _WIN32
        localtime_s(&local, &t);
#else
        localtime_r(&t, &local);
#endif
        char text[16];
        std::strftime(text, sizeof text, "%H:%M:%S", &local);
        return text;
    }
    f64 write_seconds{queue_first_write_seconds}; // how long a write into the image takes, of late
    bool stuck{};   // the oldest failed: it is tried again
    bool trying{};  // the image is at the oldest now: whether it is still stuck is not known
    bool refused{}; // since the last flush said so
    bool closing{};
    std::thread pusher;
    u8 *copy{};
    std::vector<u8> state;
    u64 copy_held{}, copy_limit{}, copy_since_check{};
    u64 loading_first{}, loading_end{}; // blocks
    bool loading_crossed{};
    bool copy_stop{};
    std::condition_variable copy_wake;
    std::thread loader, watcher;
    std::atomic<u32> machine_uses{};
    std::atomic<i64> machine_used_at{};
    late_answers late;
    ~qcow2_disk() {
        late.stop();
        stop_copy();
        stop_pusher();
        if (writer.joinable()) {
            {
                const std::lock_guard<std::mutex> hold(lock);
                stopping = true;
            }
            wake.notify_one();
            writer.join();
        }
        if (in_place && image) {
            const bool whole = image->close();
            if (!whole)
                std::fprintf(stderr, "[disc] %s: the image could not be flushed as it closed: %s\n", what.c_str(),
                             image->error().c_str());
            std::fprintf(stderr, "[disc] %s: closed %s at %s; the machine wrote %llu times, %.1f MB, last at %s; the tables went out "
                                 "%llu times before, last at %s\n", what.c_str(), whole ? "whole" : "NOT whole",
                         clock_text(std::chrono::system_clock::now()).c_str(), static_cast<unsigned long long>(queued_ever),
                         static_cast<f64>(wrote_bytes) / (1 << 20), clock_text(wrote_at).c_str(),
                         static_cast<unsigned long long>(tables_out), clock_text(tables_at).c_str());
        }
        release(changed, size);
        resident.fetch_sub(copy_held, std::memory_order_relaxed);
        release(copy, size);
    }
    bool fail(const char *doing) {
        if (!failed)
            std::fprintf(stderr, "[disc] %s: a %s failed: %s\n", what.c_str(), doing, image->error().c_str());
        failed = true;
        return false;
    }
    void start_writer() {
        // Held by this thread, the lock is let go while the epoch in flight finishes.
        image->set_epoch_wait([this] {
            std::unique_lock<std::mutex> again(lock, std::adopt_lock);
            ++epoch_waiters;
            epoch_done.wait(again, [this] { return !image->epoch_in_flight(); });
            --epoch_waiters;
            again.release();
        });
        writer = std::thread([this] {
            std::unique_lock<std::mutex> hold(lock);
            while (!stopping) {
                if (!waiting) {
                    wake.wait(hold);
                    continue;
                }
                const bool after_quiet = first_write - written_back >= write_back_longest;
                const auto due = std::min(last_write + (after_quiet ? write_back_soon : write_back_idle), first_write + write_back_longest);
                if (std::chrono::steady_clock::now() < due) {
                    wake.wait_until(hold, due);
                    continue;
                }
                waiting = false;
                write_back(hold);
                written_back = std::chrono::steady_clock::now();
            }
        });
    }
    void write_back(std::unique_lock<std::mutex> &hold) {
        for (u32 round = 0; round < 4 && !stopping; ++round) {
            qcow2::image::EPOCH epoch;
            const qcow2::image::epoch_starts begun = image->begin_epoch(epoch);
            if (begun == qcow2::image::ES_nothing) return;
            if (begun == qcow2::image::ES_failed) {
                fail("write-back");
                return;
            }
            hold.unlock();
            if (qcow2_disk_before) qcow2_disk_before(DS_write_back);
            bool written = true;
            for (u32 step = 0; step < qcow2::image::epoch_steps && written; ++step) written = image->write_epoch(epoch, step);
            hold.lock();
            const bool finished = image->finish_epoch(epoch, written);
            if (finished) note_tables();
            epoch_done.notify_all();
            if (!finished || epoch_waiters) {
                if (!finished) fail("write-back");
                return;
            }
            if (!image->settle_frees()) {
                fail("write-back");
                return;
            }
        }
    }
    void start_pusher() {
        pusher = std::thread([this] { push_writes(); });
    }
    void stop_pusher() {
        if (!pusher.joinable()) return;
        {
            const std::lock_guard<std::mutex> hold(front);
            closing = true;
        }
        queue_ready.notify_all();
        pusher.join();
    }
    // `took`: the image's write alone, not the wait for it to be free.
    bool write_image(const QUEUED_WRITE &w, f64 &took) {
        const std::scoped_lock hold(users, lock);
        const auto began = std::chrono::steady_clock::now();
        if (qcow2_disk_before && !qcow2_disk_before(DS_write)) return false;
        const bool written = image->write(w.offset, std::span<const u8>(w.bytes));
        took = std::chrono::duration<f64>(std::chrono::steady_clock::now() - began).count();
        if (!written) return fail("write");
        last_write = std::chrono::steady_clock::now();
        if (waiting) return true;
        waiting = true;
        first_write = last_write;
        wake.notify_one();
        return true;
    }
    void push_writes() {
        std::unique_lock<std::mutex> hold(front);
        while (true) {
            queue_ready.wait(hold, [this] { return closing || !queue.empty(); });
            if (queue.empty()) return;
            const queued_write oldest = queue.front();
            const bool last_try = closing;
            trying = true;
            hold.unlock();
            f64 took = 0;
            const bool written = write_image(*oldest, took);
            hold.lock();
            trying = false;
            if (written) write_seconds += (took - write_seconds) / 8;
            stuck = !written;
            refused |= !written;
            if (written) {
                queue.pop_front();
                queued_bytes -= oldest->bytes.size();
                ++pushed_ever;
                end_use();
            }
            queue_moved.notify_all();
            if (written) continue;
            if (last_try) {
                std::fprintf(stderr, "[disc] %s: %.1f MB the machine wrote could not be put in the image\n", what.c_str(),
                             static_cast<f64>(queued_bytes) / (1 << 20));
                return;
            }
            queue_ready.wait_for(hold, queue_retry, [this] { return closing; });
        }
    }
    // Until the image has what is queued now, or refuses it. Only a flush says that it refused, once: when the
    // pusher ran does not decide which request fails. This is also what keeps the image's writers apart: a flush or
    // a discard waits here for the pusher.
    // `said`: this flush is the one that said so.
    bool drain(bool flushing, bool *said = nullptr) {
        std::unique_lock<std::mutex> hold(front);
        const u64 last = queued_ever;
        queue_moved.wait(hold, [&] { return pushed_ever >= last || (stuck && !trying); });
        const bool ok = pushed_ever >= last && !(flushing && refused);
        if (flushing && said) *said = refused;
        if (flushing) refused = false;
        return ok;
    }
    // A dropped flush told no one.
    void unsay_refusal() {
        const std::lock_guard<std::mutex> hold(front);
        refused = true;
    }
    // With `front` held.
    void queued_over(u64 offset, u64 bytes, std::vector<queued_write> &out) const {
        for (const queued_write &w : queue)
            if (w->offset < offset + bytes && offset < w->offset + w->bytes.size()) out.push_back(w);
    }
    static void lay_over(u64 offset, u8 *out, u64 bytes, const std::vector<queued_write> &writes) {
        for (const queued_write &w : writes) {
            const u64 from = std::max(offset, w->offset), to = std::min(offset + bytes, w->offset + w->bytes.size());
            if (from < to) std::memcpy(out + (from - offset), w->bytes.data() + (from - w->offset), to - from);
        }
    }
    [[nodiscard]] u64 block_bytes(u64 b) const { return std::min(block, size - b * block); }
    // The copy's part of a write, with `front` held.
    void write_copy(u64 offset, const u8 *in, u64 bytes) {
        while (bytes) {
            const u64 b = offset / block, n = std::min(bytes, (b + 1) * block - offset);
            const bool loading = b >= loading_first && b < loading_end;
            if (loading) loading_crossed = true;
            if (state[b] == empty || (state[b] == in_file && !loading && n == block_bytes(b))) {
                if (take_copy(b)) {
                    if (n != block_bytes(b)) std::memset(copy + b * block, 0, block_bytes(b));
                    state[b] = in_memory;
                } else state[b] = in_file;
            }
            if (state[b] == in_memory) std::memcpy(copy + offset, in, n);
            offset += n; in += n; bytes -= n;
        }
    }
    bool take_copy(u64 b) {
        const u64 n = block_bytes(b);
        if (copy_held + n > copy_limit) return false;
        copy_since_check += n;
        if (copy_since_check >= copy_check_every) {
            copy_since_check = 0;
            if (spare_memory() < host_memory_margin()) {
                copy_limit = copy_held;
                return false;
            }
        }
        if (!commit(copy + b * block, n)) return false;
        copy_held += n;
        resident.fetch_add(n, std::memory_order_relaxed);
        return true;
    }
    void drop_copy(u64 b) {
        if (state[b] == in_memory) {
            give_back(copy + b * block, block_bytes(b));
            copy_held -= block_bytes(b);
            resident.fetch_sub(block_bytes(b), std::memory_order_relaxed);
        }
        state[b] = in_file;
    }
    // False, and `writes` has what is queued over it: the image has the rest.
    bool read_copy(u64 offset, u8 *out, u64 bytes, std::vector<queued_write> &writes) {
        const std::lock_guard<std::mutex> hold(front);
        bool known = copy != nullptr;
        for (u64 b = offset / block; known && b * block < offset + bytes; ++b) known = state[b] != in_file;
        if (!known) {
            queued_over(offset, bytes, writes);
            return false;
        }
        while (bytes) {
            const u64 b = offset / block, n = std::min(bytes, (b + 1) * block - offset);
            if (state[b] == in_memory) std::memcpy(out, copy + offset, n);
            else std::memset(out, 0, n);
            offset += n; out += n; bytes -= n;
        }
        return true;
    }
    // The load and the watch each have a thread: a copy short of memory goes back while it still loads.
    void start_copy() {
#if !defined(__ANDROID__)
        const u64 spare = spare_memory(), margin = host_memory_margin();
        copy_limit = std::min(host_physical_memory() / 4, spare > margin ? spare - margin : 0);
        if (copy_limit < block || !(copy = reserve(size))) return;
        state.assign((size + block - 1) / block, in_file);
        loader = std::thread([this] { load_copy(); });
        watcher = std::thread([this] { watch_copy(); });
#endif
    }
    [[nodiscard]] bool machine_using() const {
        const i64 since = std::chrono::steady_clock::now().time_since_epoch().count() - machine_used_at.load(std::memory_order_relaxed);
        return machine_uses.load(std::memory_order_relaxed) || since < std::chrono::steady_clock::duration(copy_yield).count();
    }
    // Its reads, flushes and discards of the image, and its writes on their way there.
    void begin_use() { machine_uses.fetch_add(1, std::memory_order_relaxed); }
    void end_use() {
        machine_used_at.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        machine_uses.fetch_sub(1, std::memory_order_relaxed);
    }
    // The load stops waiting for quiet once it is to stop, or the image refuses writes (they may never go in).
    bool load_unblocked() {
        const std::lock_guard<std::mutex> hold(front);
        return copy_stop || stuck;
    }
    void stop_copy() {
        if (!loader.joinable()) return;
        {
            const std::lock_guard<std::mutex> hold(front);
            copy_stop = true;
        }
        copy_wake.notify_all();
        loader.join();
        watcher.join();
    }
    // Loads what the image holds from its start on, until the limit: an Xbox disk's first partitions are the
    // ones games keep their copies in. What a write crosses is loaded again.
    void load_copy() {
        const auto started = std::chrono::steady_clock::now();
        const u64 blocks = state.size();
        u64 loaded = 0, b = 0;
        bool full = false;
        while (b < blocks && !full) {
            std::vector<queued_write> writes;
            u64 window = b;
            {
                const std::lock_guard<std::mutex> hold(front);
                if (copy_stop) return;
                while (b < blocks && state[b] != in_file) ++b;
                for (window = b; window < std::min(blocks, b + copy_window) && state[window] == in_file;) ++window;
                if (window == b) break;
                loading_first = b;
                loading_end = window;
                loading_crossed = false;
                queued_over(b * block, window * block - b * block, writes);
            }
            const bool quiet = !qcow2_disk_before || qcow2_disk_before(DS_load);
            while (quiet && machine_using() && !load_unblocked()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            u64 data = 0, end = 0;
            bool ok = true, committed = true;
            {
                const std::scoped_lock hold(users, lock);
                ok = image->next_data(b * block, std::min(size, window * block), data);
                data = ok && data < std::min(size, window * block) ? data / block : window;
                if (data == b) {
                    end = std::min(window, b + copy_step);
                    for (u64 at = b; committed && at < end; ++at) committed = commit(copy + at * block, block_bytes(at));
                    ok = committed &&
                         image->read(b * block, std::span<u8>(copy + b * block, std::min(size, end * block) - b * block));
                }
            }
            if (qcow2_disk_before) qcow2_disk_before(DS_loaded);
            const std::lock_guard<std::mutex> hold(front);
            loading_first = loading_end = 0;
            const u64 first = b;
            // Blocks read that the copy did not take are the file's again.
            const auto leftovers = [&] {
                for (u64 at = first; at < end; ++at)
                    if (state[at] != in_memory) give_back(copy + at * block, block_bytes(at));
            };
            if (!ok) {
                leftovers();
                std::fprintf(stderr, "[disc] %s: %s: the rest is read as asked\n", what.c_str(),
                             committed ? "a read of the load failed" : "no memory was given for the load");
                return;
            }
            if (loading_crossed) {
                leftovers();
                continue;
            }
            const bool read = data == b;
            for (const u64 next = read ? end : data; b < next; ++b) {
                std::vector<queued_write> over;
                for (const queued_write &w : writes)
                    if (w->offset < b * block + block_bytes(b) && b * block < w->offset + w->bytes.size()) over.push_back(w);
                if (!read && over.empty()) {
                    state[b] = empty;
                    continue;
                }
                if (!take_copy(b)) {
                    full = true;
                    break;
                }
                if (!read) std::memset(copy + b * block, 0, block_bytes(b));
                lay_over(b * block, copy + b * block, block_bytes(b), over);
                state[b] = in_memory;
                loaded += block_bytes(b);
            }
            leftovers();
        }
        const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - started).count();
        std::fprintf(stderr, "[disc] %s: %s, %.1f s (%.0f MB of data%s)\n", what.c_str(), full ? "partly in memory" : "in memory",
                     seconds, static_cast<f64>(loaded) / (1 << 20), full ? ": the rest is read as asked" : ", the rest empty");
    }
    // As the game disc's copy: short of memory, this one goes back, from its end.
    void watch_copy() {
        const u64 margin = host_memory_margin();
        constexpr u64 share = 2048; // blocks
        u64 last = state.size();
        std::unique_lock<std::mutex> hold(front);
        while (!copy_wake.wait_for(hold, watch_every, [this] { return copy_stop; })) {
            hold.unlock();
            const u64 spare = spare_memory();
            hold.lock();
            if (spare >= margin / 2 || !copy_held) continue;
            for (u64 given = 0, n = 0; given < share && n < state.size() && copy_held; ++n) {
                last = last ? last - 1 : state.size() - 1;
                if (state[last] != in_memory) continue;
                drop_copy(last);
                ++given;
            }
            copy_limit = copy_held;
        }
    }
    bool read(u64 offset, u8 *out, u64 bytes) {
        if (offset > size || bytes > size - offset) return false;
        if (!bytes) return true;
        if (pusher.joinable()) {
            std::vector<queued_write> writes;
            if (read_copy(offset, out, bytes, writes)) return true;
            begin_use();
            bool ok;
            {
                const std::scoped_lock hold(users, lock);
                ok = image->read(offset, std::span<u8>(out, bytes)) || fail("read");
            }
            end_use();
            lay_over(offset, out, bytes, writes);
            return ok;
        }
        const std::lock_guard<std::mutex> hold(lock);
        if (!changed) return image->read(offset, std::span<u8>(out, bytes)) || fail("read");
        while (bytes) {
            const u64 b = offset / block;
            u64 n = std::min(bytes, (b + 1) * block - offset);
            if (dirty[b]) std::memcpy(out, changed + offset, n);
            else {
                for (u64 next = b + 1; n < bytes && !dirty[next]; ++next) n = std::min(bytes, n + block);
                if (!image->read(offset, std::span<u8>(out, n))) return fail("read");
            }
            offset += n; out += n; bytes -= n;
        }
        return true;
    }
    bool write(u64 offset, const u8 *in, u64 bytes) { return queue_write(offset, in, bytes, true) == DA_done; }
    // Without `wait`, a write that finds the queue full is not taken: DA_started. A late write (`late_id`) that is
    // dropped while it waits is not taken.
    disc_answers queue_write(u64 offset, const u8 *in, u64 bytes, bool wait, u64 late_id = 0) {
        if (offset > size || bytes > size - offset) return DA_failed;
        if (!bytes) return DA_done;
        if (pusher.joinable()) {
            std::unique_lock<std::mutex> hold(front);
            const auto room = [&] {
                const f64 fits = write_seconds > 0 ? queue_seconds / write_seconds : static_cast<f64>(queue_writes_limit);
                const u64 most = std::clamp<u64>(static_cast<u64>(fits), queue_writes_least, queue_writes_limit);
                return queue.empty() || (queued_bytes + bytes <= queue_bytes_limit && queue.size() < most);
            };
            const auto dropped = [&] { return late_id && late.dropped(late_id); };
            if (!wait && !stuck && !room()) return DA_started;
            queue_moved.wait(hold, [&] { return stuck || room() || dropped(); });
            // Full of writes the image refuses: no more is taken.
            if (dropped() || !room()) return DA_failed;
            auto made = std::make_shared<QUEUED_WRITE>();
            made->offset = offset;
            made->bytes.assign(in, in + bytes);
            if (copy) write_copy(offset, in, bytes);
            queue.push_back(std::move(made));
            queued_bytes += bytes;
            ++queued_ever;
            wrote_bytes += bytes;
            wrote_at = std::chrono::system_clock::now();
            if (offset + bytes > watched_from) ++watched_writes, watched_at = std::chrono::steady_clock::now();
            begin_use();
            hold.unlock();
            queue_ready.notify_one();
            return DA_done;
        }
        const std::lock_guard<std::mutex> hold(lock);
        while (bytes) {
            const u64 b = offset / block, n = std::min(bytes, (b + 1) * block - offset);
            if (!dirty[b]) {
                const u64 start = b * block, length = std::min(block, size - start);
                if (!commit(changed + start, length)) return DA_failed;
                if (!image->read(start, std::span<u8>(changed + start, length))) return fail("read") ? DA_done : DA_failed;
                dirty[b] = 1;
            }
            std::memcpy(changed + offset, in, n);
            offset += n; in += n; bytes -= n;
        }
        return DA_done;
    }
    // A read, or a flush of no bytes.
    disc_answers start(u64 offset, u8 *out, u64 bytes) {
        if (offset > size || bytes > size - offset) return DA_failed;
        if (!late.running()) return (bytes ? read(offset, out, bytes) : flush()) ? DA_done : DA_failed;
        std::vector<queued_write> writes;
        if (bytes && read_copy(offset, out, bytes, writes)) return DA_done;
        return late.begin(offset, out, bytes);
    }
    // A write the queue has no room for yet waits on the late thread.
    disc_answers start_write(u64 offset, const u8 *in, u64 bytes) {
        if (!late.running()) return queue_write(offset, in, bytes, true);
        const disc_answers now = queue_write(offset, in, bytes, false);
        return now == DA_started ? late.begin(offset, nullptr, bytes, in) : now;
    }
    bool flush(bool *said = nullptr) {
        if (!drain(true, said)) return false;
        begin_use();
        bool ok;
        {
            const std::scoped_lock hold(users, lock);
            waiting = false;
            ok = !in_place || image->flush() || fail("flush");
            if (ok) note_tables();
        }
        end_use();
        return ok;
    }
    // The app's own flush (save_open_disks): a refused write stays for the machine's next flush to say.
    bool save() {
        const bool drained = drain(false);
        const std::scoped_lock hold(users, lock);
        waiting = false;
        const bool ok = image->flush() || fail("flush");
        if (ok) note_tables();
        return ok && drained;
    }
    // A disk not written in place keeps the bytes: its writes last only until the machine closes.
    bool discard(u64 offset, u64 bytes) {
        if (offset > size || bytes > size - offset) return false;
        if (!in_place || !bytes || raw) return true;
        if (!drain(false)) return false;
        begin_use();
        bool ok;
        {
            const std::scoped_lock hold(users, lock);
            ok = image->discard(offset, bytes) || fail("discard");
        }
        end_use();
        const std::lock_guard<std::mutex> hold(front);
        for (u64 b = offset / block; copy && b * block < offset + bytes; ++b) {
            if (b >= loading_first && b < loading_end) loading_crossed = true;
            drop_copy(b);
        }
        return ok;
    }
};
// The disks written in place that are open (save_open_disks).
std::mutex open_disks_lock;
std::vector<std::weak_ptr<qcow2_disk>> open_disks;
bool qcow2_read_bytes(void *ctx, u64 offset, u8 *out, u64 bytes) {
    return static_cast<qcow2_disk *>(ctx)->read(offset, out, bytes);
}
bool qcow2_write_bytes(void *ctx, u64 offset, const u8 *in, u64 bytes) {
    return static_cast<qcow2_disk *>(ctx)->write(offset, in, bytes);
}
disc_answers qcow2_start(void *ctx, u64 offset, u8 *out, u64 bytes) {
    return static_cast<qcow2_disk *>(ctx)->start(offset, out, bytes);
}
disc_answers qcow2_start_write(void *ctx, u64 offset, const u8 *in, u64 bytes) {
    return static_cast<qcow2_disk *>(ctx)->start_write(offset, in, bytes);
}
disc_answers qcow2_take(void *ctx, u8 *out, u64 bytes) { return static_cast<qcow2_disk *>(ctx)->late.take(out, bytes); }
void qcow2_drop(void *ctx) { static_cast<qcow2_disk *>(ctx)->late.drop(); }
bool qcow2_flush(void *ctx) { return static_cast<qcow2_disk *>(ctx)->flush(); }
bool qcow2_discard(void *ctx, u64 offset, u64 bytes) { return static_cast<qcow2_disk *>(ctx)->discard(offset, bytes); }
std::string size_text(u64 bytes) {
    char text[32];
    if (bytes >= (static_cast<u64>(1) << 30)) std::snprintf(text, sizeof text, "%.1f GB", static_cast<f64>(bytes) / (1 << 30));
    else std::snprintf(text, sizeof text, "%.0f MB", static_cast<f64>(bytes) / (1 << 20));
    return text;
}
// xemu's save states, each with the machine's memory and devices, and snapshots of the disk alone.
std::string snapshot_text(const qcow2::image &image) {
    u64 states = 0, state_bytes = 0, disk_only = 0;
    for (const qcow2::snapshot &snapshot : image.snapshots()) {
        if (snapshot.vm_state_size) {
            ++states;
            state_bytes += snapshot.vm_state_size;
        } else ++disk_only;
    }
    std::string text;
    if (states)
        text = std::to_string(states) + (states == 1 ? " xemu save state" : " xemu save states") + " (" +
               size_text(state_bytes) + " of saved machine state)";
    if (disk_only) {
        if (!text.empty()) text += " and ";
        text += std::to_string(disk_only) + (disk_only == 1 ? " snapshot" : " snapshots") + " of the disk alone";
    }
    return text;
}
}

bool raw_disc_attach(multi_file_set *mfs, const char *path, u64 offset, u64 size, const char *what) {
    return attach_disc(mfs, path, offset, size, what);
}
disks_saved save_open_disks() {
    std::vector<std::shared_ptr<qcow2_disk>> disks;
    {
        const std::lock_guard<std::mutex> hold(open_disks_lock);
        for (const auto &open : open_disks)
            if (auto disk = open.lock()) disks.push_back(std::move(disk));
    }
    disks_saved saved;
    for (const auto &disk : disks) {
        ++saved.disks;
        if (!disk->save()) ++saved.failed;
    }
    return saved;
}
disk_writes qcow2_disk_writes(const disc_reader &reader, u64 from) {
    if (reader.read_bytes != &qcow2_read_bytes || !reader.ctx) return {};
    qcow2_disk &disk = *static_cast<qcow2_disk *>(reader.ctx);
    const std::lock_guard<std::mutex> hold(disk.front);
    if (disk.watched_from != from) disk.watched_from = from, disk.watched_writes = 0, disk.watched_at = {};
    return {disk.watched_writes, std::chrono::duration<f64>(std::chrono::steady_clock::now() - disk.watched_at).count()};
}
bool qcow2_disk_in_place(const disc_reader &reader) {
    return reader.read_bytes == &qcow2_read_bytes && reader.ctx && static_cast<const qcow2_disk *>(reader.ctx)->in_place;
}

bool qcow2_disk_attach(multi_file_set *mfs, const char *path, const char *what, bool session_only,
                       std::string &note, std::string &error) {
    bool in_use = false;
    auto disk = std::make_shared<qcow2_disk>();
    disk->what = what;
    disk->image = qcow2_host::open_disk(path, !session_only, note, error, in_use);
    if (!disk->image) {
        std::fprintf(stderr, "[disc] %s: %s%s\n", what, in_use ? "" : "cannot open the image: ", error.c_str());
        return false;
    }
    disk->size = disk->image->size();
    disk->in_place = disk->image->writable();
    disk->raw = (disk->image->info().autoclear_features & qcow2::AUTOCLEAR_data_file_raw) != 0;
    const char *kind = disk->raw ? "a raw image" : "QCOW2";
    if (session_only) note = "it was opened to be read only";
    if (!disk->in_place) {
        if (!(disk->changed = reserve(disk->size))) {
            error = "no room for " + size_text(disk->size) + " of writes";
            std::fprintf(stderr, "[disc] %s: %s\n", what, error.c_str());
            return false;
        }
        disk->dirty.assign((disk->size + block - 1) / block, 0);
        std::fprintf(stderr, "[disc] %s: %s, %s; not written (%s): what the machine writes lasts until it closes\n",
                     what, kind, size_text(disk->size).c_str(), note.c_str());
    } else {
        std::fprintf(stderr, "[disc] %s: %s, %s, written in place\n", what, kind, size_text(disk->size).c_str());
        disk->start_writer();
        bool created = false;
        std::string why;
        disk->nvram = qcow2_host::map_nvram(path, created, why);
        if (!disk->nvram)
            std::fprintf(stderr, "[disc] %s: its NVRAM file (%s.nvram) is not used (%s): the EEPROM and clock last "
                                 "until the machine closes\n", what, path, why.c_str());
        else if (created)
            std::fprintf(stderr, "[disc] %s: a new NVRAM file, %s.nvram, keeps the EEPROM and clock from this first "
                                 "start on. Saves that cannot be copied to another console are signed with the "
                                 "EEPROM's key: xemu's need xemu's eeprom.bin in the BIOS folder before a disk's "
                                 "first start\n", what, path);
    }
    if (const std::string snapshots = snapshot_text(*disk->image); !snapshots.empty()) {
        const bool one = disk->image->snapshots().size() == 1;
        const char *kept = disk->in_place ? (one ? "writing the disk leaves it as it is"
                                                 : "writing the disk leaves them as they are")
                                          : (one ? "it stays as it is" : "they stay as they are");
        std::fprintf(stderr, "[disc] %s: the image holds %s; %s\n", what, snapshots.c_str(), kept);
    }
    if (disk->in_place) {
        disk->start_pusher();
        if (!disk->raw) disk->start_copy();
        qcow2_disk *raw = disk.get();
        raw->late.start(
            [raw](u64 id, bool writing, u64 offset, u8 *data, u64 bytes) {
                if (writing) return raw->queue_write(offset, data, bytes, true, id) == DA_done;
                if (bytes) return raw->read(offset, data, bytes);
                bool said = false;
                const bool ok = raw->flush(&said);
                if (said && raw->late.dropped(id)) raw->unsay_refusal();
                return ok;
            },
            [raw] {
                const std::lock_guard<std::mutex> hold(raw->front);
                raw->queue_moved.notify_all();
            });
        const std::lock_guard<std::mutex> hold(open_disks_lock);
        std::erase_if(open_disks, [](const auto &open) { return open.expired(); });
        open_disks.push_back(disk);
    }
    mfs->disc_rd = {};
    mfs->disc_rd.ctx = disk.get();
    mfs->disc_rd.read_bytes = &qcow2_read_bytes;
    mfs->disc_rd.write_bytes = &qcow2_write_bytes;
    mfs->disc_rd.flush = &qcow2_flush;
    mfs->disc_rd.start = &qcow2_start;
    mfs->disc_rd.start_write = &qcow2_start_write;
    mfs->disc_rd.take = &qcow2_take;
    mfs->disc_rd.drop = &qcow2_drop;
    mfs->disc_rd.discard = &qcow2_discard;
    mfs->disc_rd.bytes = disk->size;
    mfs->disc_source = disk;
    mfs->nvram = disk->nvram ? disk->nvram->bytes : nullptr;
    mfs->nvram_bytes = disk->nvram ? machine_nvram::file_bytes : 0;
    return true;
}
