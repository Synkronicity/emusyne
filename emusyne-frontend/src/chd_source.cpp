#include "chd_source.h"
#include "helpers/simplebuf.h"
#include <libchdr/chd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

static constexpr u32 SECTOR_BYTES = 2352;
static constexpr u32 PIN_COUNT = 2;
static constexpr u32 MIN_SLOTS = 4;
static constexpr u32 RING_SLOTS = 4096;
static constexpr u32 PREFETCH_SCAN_MAX = 8192;
static constexpr u32 MAX_WORKERS = 6;

enum hunk_state : u8 {
    HS_IDLE = 0,
    HS_PREFETCH = 1,
    HS_INFLIGHT = 2,
    HS_CACHED = 3,
};

static const u8 zero_sector[SECTOR_BYTES]{};

struct hunk_ring {
    std::vector<u32> v;
    u32 head{}, tail{};
    void init(size_t cap) { v.assign(cap, 0); head = tail = 0; }
    bool empty() const { return head == tail; }
    u32 size() const { return static_cast<u32>((tail + v.size() - head) % v.size()); }
    bool push(u32 h) {
        u32 n = (tail + 1) % v.size();
        if (n == head) return false;
        v[tail] = h;
        tail = n;
        return true;
    }
    u32 pop() {
        u32 h = v[head];
        head = (head + 1) % v.size();
        return h;
    }
};

struct chd_async {
    std::vector<chd_file *> handles; // chd_read is not reentrant on a single handle
    chd_async_layout lay{};

    simplebuf8 slab{};
    u32 nslots{};
    std::vector<u32> slot_hunk;
    std::vector<u64> slot_use;
    std::vector<u8> slot_valid;

    std::vector<i32> hunk_slot;
    std::vector<u8> hunk_st;
    u64 use_tick{};

    u32 pin_ring[PIN_COUNT]{};
    u32 pin_pos{};
    bool pin_set{};

    hunk_ring demand_q, prefetch_q;

    bool background{};
    u32 bg_cursor{};

    u32 win_lo{}, win_hi{};
    bool win_set{};

    std::vector<std::thread> workers;
    std::mutex m;
    std::condition_variable cv_work, cv_done;
    bool stop_flag{};

    u32 last_stall_hunk{~0u};
    std::vector<u64> hunk_req_ns;

    std::atomic<u64> hits{0}, stalls{0}, polls{0}, decoded{0}, errors{0}, published{0};
    std::atomic<u64> wait_count{0}, wait_ns{0}, wait_max_ns{0};
    u64 fill_start_ns{}, fill_done_ns{};
    bool fill_logged{};
};

static u64 now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count());
}

static bool map_fad(const chd_async_layout &lay, u32 fad, u32 &hunk, u32 &unit) {
    if ((static_cast<u64>(fad) + 1) * SECTOR_BYTES > lay.fad_total) return false;

    auto it = std::upper_bound(lay.segs.begin(), lay.segs.end(), fad,
                               [](u32 f, const chd_load_seg &s) { return f < s.disc_fad; });
    if (it == lay.segs.begin()) return false;
    --it;
    if (fad >= it->disc_fad + it->data_frames) return false;

    u32 sect = it->file_lba + (fad - it->disc_fad);
    hunk = sect / lay.units_per_hunk;
    unit = sect % lay.units_per_hunk;
    return hunk < lay.hunkcount;
}

static bool read_window(const chd_async_layout &lay, u32 fad, u32 count, u32 &lo, u32 &hi) {
    u32 junk;
    if (!map_fad(lay, fad, lo, junk)) return false;
    auto it = std::upper_bound(lay.segs.begin(), lay.segs.end(), fad,
                               [](u32 f, const chd_load_seg &s) { return f < s.disc_fad; });
    --it;
    u32 track_last = it->disc_fad + it->data_frames - 1;
    u32 last = fad + count - 1;
    if (last > track_last) last = track_last;
    return map_fad(lay, last, hi, junk) && hi >= lo;
}

static void pin_locked(chd_async *a, u32 hunk) {
    for (u32 i = 0; i < PIN_COUNT; i++)
        if (a->pin_set && a->pin_ring[i] == hunk) return;
    a->pin_ring[a->pin_pos] = hunk;
    a->pin_pos = (a->pin_pos + 1) % PIN_COUNT;
    a->pin_set = true;
}

static bool pinned_locked(const chd_async *a, u32 hunk) {
    if (!a->pin_set) return false;
    for (u32 i = 0; i < PIN_COUNT; i++)
        if (a->pin_ring[i] == hunk) return true;
    return false;
}

static const u8 *lookup_locked(chd_async *a, u32 hunk, u32 unit) {
    i32 s = a->hunk_slot[hunk];
    if (s < 0) return nullptr;
    a->slot_use[s] = ++a->use_tick;
    if (!a->background) pin_locked(a, hunk);
    return a->slab.ptr + static_cast<size_t>(s) * a->lay.hunkbytes
                       + static_cast<size_t>(unit) * a->lay.unitbytes;
}

static u32 pick_victim_locked(chd_async *a) {
    u32 best = 0;
    u64 best_use = UINT64_MAX;
    bool found = false;
    for (u32 s = 0; s < a->nslots; s++) {
        if (!a->slot_valid[s]) return s;
        if (pinned_locked(a, a->slot_hunk[s])) continue;
        if (a->slot_use[s] < best_use) { best_use = a->slot_use[s]; best = s; found = true; }
    }
    return found ? best : 0;
}

static void publish_locked(chd_async *a, u32 hunk, const u8 *src) {
    if (a->hunk_slot[hunk] >= 0) return;
    u32 s = pick_victim_locked(a);
    if (a->slot_valid[s]) {
        a->hunk_slot[a->slot_hunk[s]] = -1;
        a->hunk_st[a->slot_hunk[s]] = HS_IDLE;
    }
    memcpy(a->slab.ptr + static_cast<size_t>(s) * a->lay.hunkbytes, src, a->lay.hunkbytes);
    a->slot_hunk[s] = hunk;
    a->slot_use[s] = ++a->use_tick;
    a->slot_valid[s] = 1;
    a->hunk_slot[hunk] = static_cast<i32>(s);
    a->hunk_st[hunk] = HS_CACHED;
    a->published++;

    if (a->hunk_req_ns[hunk]) {
        u64 dt = now_ns() - a->hunk_req_ns[hunk];
        a->hunk_req_ns[hunk] = 0;
        a->wait_count++;
        a->wait_ns += dt;
        u64 prev = a->wait_max_ns.load();
        while (dt > prev && !a->wait_max_ns.compare_exchange_weak(prev, dt)) {}
    }
}

static void note_demand_locked(chd_async *a, u32 hunk) {
    if (!a->hunk_req_ns[hunk]) a->hunk_req_ns[hunk] = now_ns();
}

static void enqueue_locked(chd_async *a, u32 hunk, bool demand) {
    switch (a->hunk_st[hunk]) {
        case HS_CACHED:
            return;
        case HS_INFLIGHT:
            if (demand) note_demand_locked(a, hunk);
            return;
        case HS_PREFETCH:
            if (!demand) return;
            note_demand_locked(a, hunk);
            if (a->demand_q.push(hunk)) a->hunk_st[hunk] = HS_INFLIGHT;
            return;
        default:
            if (demand) {
                note_demand_locked(a, hunk);
                if (a->demand_q.push(hunk)) a->hunk_st[hunk] = HS_INFLIGHT;
            } else {
                if (a->prefetch_q.push(hunk)) a->hunk_st[hunk] = HS_PREFETCH;
            }
            return;
    }
}

static void predecode_next_locked(chd_async *a, u32 hunk) {
    if (a->background) return;
    if (a->win_set && hunk + 1 > a->win_hi) return;
    if (hunk + 1 < a->lay.hunkcount) enqueue_locked(a, hunk + 1, false);
}

static void worker_main(chd_async *a, chd_file *handle) {
    std::vector<u8> buf(a->lay.hunkbytes);
    for (;;) {
        u32 hunk;
        {
            std::unique_lock<std::mutex> lk(a->m);
            a->cv_work.wait(lk, [a] {
                return a->stop_flag || !a->demand_q.empty() || !a->prefetch_q.empty()
                       || (a->background && a->bg_cursor < a->lay.hunkcount);
            });
            if (a->stop_flag) return;
            if (!a->demand_q.empty()) {
                hunk = a->demand_q.pop();
                if (a->hunk_st[hunk] != HS_INFLIGHT) continue;
            } else if (!a->prefetch_q.empty()) {
                hunk = a->prefetch_q.pop();
                if (a->hunk_st[hunk] != HS_PREFETCH) continue;
                a->hunk_st[hunk] = HS_INFLIGHT;
            } else {
                hunk = a->bg_cursor++;
                if (a->hunk_st[hunk] != HS_IDLE) continue;
                a->hunk_st[hunk] = HS_INFLIGHT;
            }
        }

        if (chd_read(handle, hunk, buf.data()) != CHDERR_NONE) {
            if (a->errors++ == 0) printf("[CHD] hunk %u failed to decompress; serving zeros\n", hunk);
            memset(buf.data(), 0, a->lay.hunkbytes);
        } else {
            a->decoded++;
        }

        {
            std::lock_guard<std::mutex> lk(a->m);
            publish_locked(a, hunk, buf.data());
            if (a->background && !a->fill_logged && a->published.load() >= a->lay.hunkcount) {
                a->fill_done_ns = now_ns();
                a->fill_logged = true;
                printf("[CHD] background decode complete: %u hunks in %.0f ms (%zu workers)\n",
                       a->lay.hunkcount, static_cast<f64>(a->fill_done_ns - a->fill_start_ns) / 1e6,
                       a->workers.size());
            }
        }
        a->cv_done.notify_all();
    }
}

static const u8 *cb_poll_read_done(void *ctx, u32 fad) {
    auto *a = static_cast<chd_async *>(ctx);
    u32 hunk, unit;
    if (!map_fad(a->lay, fad, hunk, unit)) return zero_sector;

    std::lock_guard<std::mutex> lk(a->m);
    if (const u8 *p = lookup_locked(a, hunk, unit)) {
        a->hits++;
        predecode_next_locked(a, hunk);
        return p;
    }
    if (a->last_stall_hunk != hunk) { a->stalls++; a->last_stall_hunk = hunk; }
    else a->polls++;
    enqueue_locked(a, hunk, true);
    predecode_next_locked(a, hunk);
    a->cv_work.notify_one();
    return nullptr;
}

static const u8 *cb_read_blocking(void *ctx, u32 fad) {
    auto *a = static_cast<chd_async *>(ctx);
    u32 hunk, unit;
    if (!map_fad(a->lay, fad, hunk, unit)) return zero_sector;

    std::unique_lock<std::mutex> lk(a->m);
    for (;;) {
        if (const u8 *p = lookup_locked(a, hunk, unit)) {
            a->hits++;
            predecode_next_locked(a, hunk);
            a->cv_work.notify_one();
            return p;
        }
        if (a->stop_flag) return zero_sector;
        if (a->hunk_st[hunk] != HS_INFLIGHT) a->stalls++;
        enqueue_locked(a, hunk, true);
        a->cv_work.notify_one();
        a->cv_done.wait(lk);
    }
}

static void cb_request_read(void *ctx, u32 fad, u32 count) {
    auto *a = static_cast<chd_async *>(ctx);
    if (!count || a->background) return;

    const u32 depth = a->nslots - PIN_COUNT;

    std::lock_guard<std::mutex> lk(a->m);
    u32 lo, hi;
    if (read_window(a->lay, fad, count, lo, hi)) {
        a->win_lo = lo;
        a->win_hi = hi;
        a->win_set = true;
        for (u32 n = a->prefetch_q.size(); n; n--) {
            u32 h = a->prefetch_q.pop();
            if (a->hunk_st[h] != HS_PREFETCH) continue;
            if (h >= a->win_lo && h <= a->win_hi) a->prefetch_q.push(h);
            else a->hunk_st[h] = HS_IDLE;
        }
    }
    u32 queued = 0, scanned = 0;
    for (u32 i = 0; i < count && queued < depth; scanned++) {
        if (scanned > PREFETCH_SCAN_MAX) break;
        u32 hunk, unit;
        if (!map_fad(a->lay, fad + i, hunk, unit)) { i++; continue; }
        if (a->hunk_st[hunk] == HS_IDLE) { enqueue_locked(a, hunk, false); queued++; }
        i += a->lay.units_per_hunk - unit;
    }
    if (queued) a->cv_work.notify_all();
}

static u32 auto_workers() {
    u32 hc = std::thread::hardware_concurrency();
    u32 w = (hc > 3) ? hc - 2 : 1;
    return w > MAX_WORKERS ? MAX_WORKERS : w;
}

chd_async *chd_async_create(void *chd0, const char *path, const chd_async_layout &lay,
                            u32 cache_hunks, u32 workers, bool file_backed) {
    if (lay.unitbytes < SECTOR_BYTES) return nullptr;
    if (!lay.hunkbytes || !lay.hunkcount || !lay.units_per_hunk || lay.segs.empty()) return nullptr;

    const bool background = (cache_hunks == CHD_ASYNC_FULL);
    u32 want = background ? lay.hunkcount : (cache_hunks < MIN_SLOTS ? MIN_SLOTS : cache_hunks);
    if (workers == CHD_ASYNC_AUTO_WORKERS) workers = auto_workers();
    if (workers < 1) workers = 1;

    auto *a = new chd_async();
    a->lay = lay;
    std::sort(a->lay.segs.begin(), a->lay.segs.end(),
              [](const chd_load_seg &x, const chd_load_seg &y) { return x.disc_fad < y.disc_fad; });

    a->slab.prefer_file_backed = file_backed;
    a->slab.allocate(static_cast<size_t>(want) * lay.hunkbytes);
    if (!a->slab.ptr) { delete a; return nullptr; }

    a->nslots = want;
    a->background = background;
    a->slot_hunk.assign(a->nslots, 0);
    a->slot_use.assign(a->nslots, 0);
    a->slot_valid.assign(a->nslots, 0);
    a->hunk_slot.assign(lay.hunkcount, -1);
    a->hunk_st.assign(lay.hunkcount, HS_IDLE);
    a->hunk_req_ns.assign(lay.hunkcount, 0);
    a->demand_q.init(RING_SLOTS);
    a->prefetch_q.init(RING_SLOTS);
    a->fill_start_ns = now_ns();

    // chd_read is not reentrant per handle.
    a->handles.push_back(static_cast<chd_file *>(chd0));
    for (u32 i = 1; i < workers; i++) {
        chd_file *h = nullptr;
        if (chd_open(path, CHD_OPEN_READ, nullptr, &h) == CHDERR_NONE) a->handles.push_back(h);
    }
    for (chd_file *h : a->handles) a->workers.emplace_back(worker_main, a, h);
    return a;
}

void chd_async_destroy(chd_async *a) {
    if (!a) return;
    { std::lock_guard<std::mutex> lk(a->m); a->stop_flag = true; }
    a->cv_work.notify_all();
    a->cv_done.notify_all();
    for (auto &t : a->workers) if (t.joinable()) t.join();
    u64 waits = a->wait_count.load();
    printf("[CHD] reader: %llu hits, %llu stalls (%llu polls), %llu decoded, %llu errors; "
           "demand wait mean %.0f us / max %.0f us over %llu\n",
           static_cast<unsigned long long>(a->hits.load()), static_cast<unsigned long long>(a->stalls.load()),
           static_cast<unsigned long long>(a->polls.load()), static_cast<unsigned long long>(a->decoded.load()),
           static_cast<unsigned long long>(a->errors.load()),
           waits ? static_cast<f64>(a->wait_ns.load()) / waits / 1000.0 : 0.0,
           static_cast<f64>(a->wait_max_ns.load()) / 1000.0, static_cast<unsigned long long>(waits));
    for (chd_file *h : a->handles) if (h) chd_close(h);
    delete a;
}

disc_reader chd_async_reader(chd_async *a) {
    disc_reader r{};
    if (!a) return r;
    r.ctx = a;
    r.request_read = &cb_request_read;
    r.poll_read_done = &cb_poll_read_done;
    r.read_blocking = &cb_read_blocking;
    return r;
}

f32 chd_async_fraction(const chd_async *a) {
    if (!a || !a->lay.hunkcount) return 1.0f;
    f32 f = static_cast<f32>(a->published.load()) / static_cast<f32>(a->lay.hunkcount);
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}
