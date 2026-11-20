#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include "helpers/report_unmodelled.h"
#include "nvxx.h"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <array>
#include <map>
#include <vector>

namespace NVxx {
u32 core::instance_dword(u32 offset) { return instance_dword(port.memory(port.context), offset); }
void core::instance_write_dword(u32 offset, u32 value) {
    if (port.coherent_write) { port.coherent_write(port.context, instance_address(offset), &value, 4); return; }
    u8 *const memory = port.memory(port.context);
    for (u32 i = 0; i < 4; ++i) memory[instance_address(offset + i)] = static_cast<u8>(value >> (i * 8));
}
// RAMHT entries are (handle, instance>>4 | engine<<16 | chid<<24 | valid).
// The handle folds in chunks of the chip's width, the channel mixes into the
// top four bits, and collisions continue for up to the programmed search count.
bool core::ramht_lookup(u32 handle, u32 chid, u32 &instance, u32 &engine) {
    const u32 ramht = pfifo.ramht;
    const u32 base = (ramht & 0x1f0u) << 8;
    const u32 bits = model.ramht_fold_base + ((ramht >> 16) & 3);
    const u32 mask = (1u << bits) - 1;
    u32 hash = 0;
    for (u32 h = handle; h; h >>= bits) hash ^= h & mask;
    hash = (hash ^ (chid << (bits - 4))) & mask;
    for (u32 probe = 0; probe < pfifo.hash_search(); ++probe) {
        const u32 entry = base + ((hash + probe) & mask) * 8;
        if (entry + 8 > regs::instance_bytes) return false;
        const u32 word0 = instance_dword(entry), word1 = instance_dword(entry + 4);
        if (word0 == handle && (word1 & 0x80000000u) && ((word1 >> 24) & 0x1f) == chid) {
            instance = (word1 & 0xffffu) << 4;
            engine = (word1 >> 16) & 3;
            return true;
        }
    }
    return false;
}
void core::save_graphics_context() {
    if (graphics_channel >= channel_contexts.size()) return;
    auto &saved = channel_contexts[graphics_channel];
    saved.bindings = pgraph.context_cache;
    saved.software_bound = software_bound;
#define NVXX_KELVIN_SAVE(name) saved.kelvin.name=pgraph.name;
    NVXX_KELVIN_CONTEXT(NVXX_KELVIN_SAVE)
#undef NVXX_KELVIN_SAVE
}
void core::switch_graphics_channel(u32 channel) {
    save_graphics_context();
    const auto &saved = channel_contexts[channel];
    pgraph.context_cache = saved.bindings;
    software_bound = saved.software_bound;
#define NVXX_KELVIN_LOAD(name) pgraph.name=saved.kelvin.name;
    NVXX_KELVIN_CONTEXT(NVXX_KELVIN_LOAD)
#undef NVXX_KELVIN_LOAD
    pgraph.program_blocks.written = pgraph.constant_blocks.written = pgraph.fixed_blocks.written = true;
    ++draw_state_serial;
    graphics_channel = channel;
}
// Methods below 100h belong to the FIFO object. SET_OBJECT resolves its handle through RAMHT
// before PGRAPH binds the instance. REF_CNT updates the channel reference read back through USER.
// RAMHT also names each object's engine, which the puller records per subchannel in
// CACHE1_ENGINE. Methods on an object RAMHT marks SOFTWARE, engine 0, do not reach PGRAPH:
// the puller stops on them with CACHE_ERROR and leaves the method at CACHE1 GET for the
// driver's interrupt handler, the resolved instance of any object it names in HASH. The
// handler advances GET and turns PULL0 back on.
template<bool observed>
void core::puller_method(u32 subchannel, u32 method, u32 parameter) {
    auto &f = pfifo.cache;
    const u32 chid = f.push1 & 0x1f, shift = (subchannel & 7) * 4;
    if (chid != graphics_channel) switch_graphics_channel(chid);
    if (method == 0) {
        u32 instance, engine;
        if (ramht_lookup(parameter, chid, instance, engine)) {
            f.engine = (f.engine & ~(0xfu << shift)) | (engine << shift);
            software_bound = engine ? software_bound & ~(1u << subchannel) : software_bound | (1u << subchannel);
            f.hash1 = instance >> 4;
            if (!engine) { software_method(subchannel, method, parameter); return; }
            parameter = instance;
        }
        pgraph_method<observed>(subchannel, 0, parameter);
        return;
    }
    if (method == 0x50) { f.ref = parameter; return; }
    if (method >= 0x100 && (software_bound & (1u << subchannel)) && !((f.engine >> shift) & 0xf)) {
        u32 instance, engine;
        if (method >= 0x180 && method < 0x200 && ramht_lookup(parameter, chid, instance, engine)) f.hash1 = instance >> 4;
        software_method(subchannel, method, parameter);
        return;
    }
    pgraph_method<observed>(subchannel, method, parameter);
}
// Methods that only accumulate: ARRAY_ELEMENT16/32, an indexed draw's index list, Xbox Direct3D
// pushes every index; INLINE_ARRAY, inline vertices; zero NOPs; transform constant uploads.
template<bool observed>
u32 core::puller_burst(u32 subchannel, u32 method, bool increments, const u8 *bytes, u32 n) {
    if constexpr (observed) return 0;
    if (pgraph.notify_pending || g2d.pending) return 0;
    const auto &f = pfifo.cache;
    const u32 shift = (subchannel & 7) * 4;
    if ((f.push1 & 0x1f) != graphics_channel || ((software_bound & (1u << subchannel)) && !((f.engine >> shift) & 0xf))) return 0;
    const u32 cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    if (!cls || is_2d_class(cls)) return 0;
    const auto word = [bytes](u32 i) {u32 w;std::memcpy(&w,bytes+static_cast<size_t>(i)*4,4);return w; };
    constexpr size_t inline_cap = 1u << 20;
    u32 taken = 0;
    if (!increments && (method == 0x1800 || method == 0x1808)) {
        auto &elements = pgraph.inline_elements;
        const bool pairs = method == 0x1800;
        const size_t size = elements.size();
        const size_t room = size < inline_cap ? (pairs ? (inline_cap - size + 1) / 2 : inline_cap - size) : 0;
        const u32 fit = static_cast<u32>(std::min<size_t>(n, room));
        elements.resize(size + static_cast<size_t>(fit) * (pairs ? 2 : 1));
        u32 *out = elements.data() + size;
        if (pairs) for (u32 i = 0; i < fit; ++i) { const u32 w = word(i); out[2 * i] = w & 0xffff; out[2 * i + 1] = w >> 16; }
        else std::memcpy(out, bytes, static_cast<size_t>(fit) * 4);
        taken = n;
    } else if (!increments && method == 0x1818) {
        auto &array = pgraph.inline_array;
        const size_t size = array.size();
        const u32 fit = static_cast<u32>(std::min<size_t>(n, size < inline_cap ? inline_cap - size : 0));
        array.resize(size + fit);
        std::memcpy(array.data() + size, bytes, static_cast<size_t>(fit) * 4);
        taken = n;
    } else if (!increments && method == 0x100) {
        while (taken < n && !word(taken)) ++taken;
    } else if (increments && method >= 0x0b80 && method <= 0x0bfc) {
        // SET_TRANSFORM_CONSTANT: four words a row, the load row advancing after each fourth.
        const u32 first = (method - 0x0b80) / 4;
        taken = std::min(n, 32 - first);
        auto &constants = pgraph.transform_constants;
        for (u32 i = 0; i < taken; ++i) {
            const u32 slot = first + i, at = pgraph.transform_constant_load * 4 + (slot % 4);
            if (at < constants.size()) constants[at] = word(i);
            if (slot % 4 == 3) ++pgraph.transform_constant_load;
        }
        pgraph.constant_blocks.written = true;
    }
    if (taken) {
        pgraph.evidence.methods += taken;
        pgraph.load_object(subchannel);
    }
    return taken;
}
thread_local bool core::on_pull_job{};
void core::pull_job_fence_tripwire() const {
    if (!on_pull_job) return;
    std::fprintf(stderr, "[pull-job] TRIPWIRE: fence work on the job\n");
    std::fflush(stderr);
    std::abort();
}
void core::pull_job_tripwire(const char *what) const {
    if (on_pull_job || !pull_job_running.load(std::memory_order_acquire)) return;
    std::fprintf(stderr, "[pull-job] TRIPWIRE: %s on another thread while the job runs\n", what);
    std::fflush(stderr);
    std::abort();
}
// TEMP: a report the job records as it does a draw: under honest fences (uncapped) it joins the completions, and
// the look that writes it is the CPU's. Halo and Fable put a visibility test around nearly every draw. Without
// honest fences a report's path may wait: it goes through the CPU's thread.
bool core::pull_job_report_fits(u32 method, u32 word) const {
    if (!host.renderer.finished) return false;
    return method == 0x17c8 ? word == 1 : (word >> 24) == 1;
}
// TEMP: the 2D stops by class and method (why 4), for which 2D work a game hands back.
namespace {
struct stop2d_census_t {
    std::array<u64, 1u << 16> n{};
    ~stop2d_census_t() {
        std::vector<std::pair<u64, u32>> rows;
        for (u32 i = 0; i < n.size(); ++i) if (n[i]) rows.push_back({n[i], i});
        if (rows.empty()) return;
        std::sort(rows.rbegin(), rows.rend());
        std::fprintf(stderr, "[pull-job] 2D stops by class:method:");
        for (size_t i = 0; i < rows.size() && i < 16; ++i) std::fprintf(stderr, " %03x:%04x %llu", rows[i].second >> 11 << 0, (rows[i].second & 0x7ff) << 2, static_cast<unsigned long long>(rows[i].first));
        std::fprintf(stderr, "\n");
    }
} stop2d_census;
}
// TEMP: what a job off the CPU's thread may do. Stops are counted by reason.
bool core::pull_job_takes(u32 subchannel, u32 method, u32 word, bool counted) {
    const auto &f = pfifo.cache;
    const u32 shift = (subchannel & 7) * 4, cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    u32 why = 0;
    if ((f.push1 & 0x1f) != graphics_channel) why = 1;
    else if ((software_bound & (1u << subchannel)) && !((f.engine >> shift) & 0xf)) why = 2;
    else if (pgraph.notify_pending || g2d.pending) why = 3;
    else if (!cls || is_2d_class(cls)) why = 4;
    else switch (method) {
        case 0: why = 5; break; // SET_OBJECT
        case 0x50: why = 6; break; // REF
        case 0x100: if (word) why = 7; break; // a NOP with a parameter traps
        case 0x104: why = 3; break; // NOTIFY
        case 0x110: if (port.wait_for_idle_holds) why = 8; break; // WAIT_FOR_IDLE
        case 0x180: why = 10; break; // binds a notifier in instance memory
        case 0x17c8: case 0x17d0: if (!pull_job_report_fits(method, word)) why = 11; break; // reports
        case 0x1d70: if (!host.renderer.finished) why = 12; break; // a semaphore's release
        default: break;
    }
    if (!why) return true;
    if (counted && why == 4) ++stop2d_census.n[((cls & 0x1f) << 11) | ((method >> 2) & 0x7ff)]; // TEMP (class's low 5 bits)
    if (counted) ++pull_job_stops[why];
    return false;
}
bool core::present_holds(u32 subchannel, u32 method, u32 word) {
    // 1: Direct3D's Present. 2: Direct3D's InsertCallback: NOP 6 read, 7 write.
    const u8 kind = method == 0x12c ? 1 : method == 0x100 && (word == 6 || word == 7) ? 2 : 0;
    if (!kind) return false;
    const u32 cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    if (!cls || is_2d_class(cls)) return false;
    if (present_passed) return false;
    const bool limited = present_interval && present_vblank && (kind == 1 || (!title_paces_flips && self_flipped && callback_streak >= 4));
    const u64 due = present_waiting ? present_due : present_vblank + present_interval;
    if (limited && !(present_waiting && present_go) && (present_waiting || vblanks < due)) {
        if (!present_waiting) {
            present_waiting = true;
            present_due = due;
            flush_render_commands();
        }
        return true;
    }
    present_waiting = present_go = false;
    present_vblank = vblanks;
    if (kind == 2) ++callbacks_since_change;
    present_passed = true;
    return false;
}
bool core::flip_stall_holds(u32 subchannel) {
    if (!pgraph.flip_modulo || !pgraph.flip_stalled()) return false;
    const u32 chid = pfifo.cache.push1 & 0x1f;
    if (chid != graphics_channel) switch_graphics_channel(chid);
    const u32 cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    return cls && !is_2d_class(cls);
}
// A NOTIFY that interrupts: PGRAPH stops for the driver's handler. A double-buffering driver
// draws its next frame only once its flip has happened.
bool core::renderer_holds(u32 subchannel, u32 method) {
    auto &f = pfifo.cache;
    if (method != 0x50) {
        if (method < 0x100) return false;
        const u32 chid = f.push1 & 0x1f, shift = (subchannel & 7) * 4;
        if (chid != graphics_channel) switch_graphics_channel(chid);
        if ((software_bound & (1u << subchannel)) && !((f.engine >> shift) & 0xf)) return false;
        const u32 cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
        if (is_2d_class(cls) ? !waits_for_renderer_2d(subchannel, cls, method)
                            : !(method == 0x110 && port.wait_for_idle_holds) &&
                              !(pgraph.notify_pending && pgraph.notify_type == 1 && method != 0x104))
            return false;
    }
    fence_work work(*this);
    flush_render_commands();
    advance_renderer();
    if (completions.empty() && host.renderer.finished->load(std::memory_order_acquire) >= host.renderer.handed) {
        store_drawn_through(host.renderer.handed);
        holding_for_renderer = false;
        return false;
    }
    holding_for_renderer = true;
    if (port.renderer_wait) { const u64 t0 = on_pull_job ? job_wait_now() : 0; port.renderer_wait(port.context); if (t0) { job_waits[2].ns += job_wait_now() - t0; job_waits[2].n++; } } // TEMP timing
    return true;
}
bool core::defer_completion(const deferred_completion &completion) {
    if (completion.what == deferred_completion::kind::report && !host.renderer.finished && host.renderer.drawn &&
       port.fenced_reports) {
        deferred_completion kept = completion;
        if (fence_report(kept)) {
            if (!host.render_commands.empty() && hand_over_by_progress &&
               host.renderer.drawn->load(std::memory_order_acquire) >= host.renderer.handed)
                flush_render_commands();
            kept.job = host.render_commands.empty() ? host.renderer.handed : 0;
            if (push_completion(kept) && host.report_pages.add(kept.memory, static_cast<u64>(kept.memory) + 16, memory_size)) {
                ++host.pending_generation;
                publish_pending();
            }
            if (completions.size() >= report_ring::size / 2) complete_through(completions.size() - report_ring::size / 4);
            return true;
        }
    }
    const std::atomic<u64> *finished = host.renderer.finished ? host.renderer.finished :
        completion.what == deferred_completion::kind::report ? host.renderer.drawn : nullptr;
    if (!finished) return false;
    if (on_pull_job && (completion.what == deferred_completion::kind::report ||
                       completion.what == deferred_completion::kind::semaphore)) { // TEMP: pull_job_takes
        if (!host.render_commands.empty() && finished->load(std::memory_order_acquire) >= host.renderer.handed)
            flush_render_commands();
        deferred_completion kept = completion;
        kept.job = host.render_commands.empty() ? host.renderer.handed : 0;
        completions_due = completions_retired + completions.size();
        push_completion(kept);
        pull_job_asks_look = true;
        return true;
    }
    fence_work work(*this);
    const bool recorded = !host.render_commands.empty();
    if (!recorded && completions.empty() &&
       finished->load(std::memory_order_acquire) >= host.renderer.handed) {
        store_drawn_through(host.renderer.handed);
        return false;
    }
    if (recorded && finished->load(std::memory_order_acquire) >= host.renderer.handed)
        flush_render_commands();
    deferred_completion kept = completion;
    kept.job = host.render_commands.empty() ? host.renderer.handed : 0;
    completions_due = completions_retired + completions.size();
    push_completion(kept);
    if (port.renderer_wait) { const u64 t0 = on_pull_job ? job_wait_now() : 0; port.renderer_wait(port.context); if (t0) { job_waits[2].ns += job_wait_now() - t0; job_waits[2].n++; } } // TEMP timing
    return true;
}
// Direct3D judges its pushbuffer's free space by GET, and its fences by the semaphores the back
// end releases. On hardware the two move together, the back end a FIFO's depth behind the
// pusher. Direct3D's wait for a fence, finding the fence far enough ahead of GET, patches its two
// placeholder methods into a WAIT_FOR_IDLE and an interrupting NOP. Direct3D takes a reservation
// at a time, 32 KB by default or a long push's own length, and kicks off at each. The writer
// wraps first, moving PUT back to the ring's start or just past it.
void core::new_push_ring(u32 get) {
    ++push_ring.epoch;
    push_ring.start = push_ring.end = get;
    push_ring.step = 0;
    push_ring.wrapped = push_ring.put_wrapped = false;
    __atomic_store_n(&push_ring.outside, false, __ATOMIC_RELEASE);
    push_ring.call_left = false;
}
// Direct3D takes GET for the pusher's place only inside its ring. Out in a recorded pushbuffer it
// goes by the fence last released.
u32 core::told_get() const {
    const auto &f = pfifo.cache;
    if (!host.renderer.finished) return f.dma_get;
    const auto &r = push_ring;
    for (;;) {
        const bool left = __atomic_load_n(&r.outside, __ATOMIC_ACQUIRE);
        const u32 get = __atomic_load_n(&f.dma_get, __ATOMIC_ACQUIRE);
        if (left == __atomic_load_n(&r.outside, __ATOMIC_ACQUIRE))
            return left ? __atomic_load_n(&r.outside_at, __ATOMIC_ACQUIRE) : get;
    }
}
void core::push_ring_left(u32 at) {
    __atomic_store_n(&push_ring.outside_at, at, __ATOMIC_RELEASE);
    __atomic_store_n(&push_ring.outside, true, __ATOMIC_RELEASE);
}
void core::push_ring_back(u32 at) {
    push_ring.call_left = false;
    __atomic_store_n(&pfifo.cache.dma_get, at, __ATOMIC_RELEASE);
    __atomic_store_n(&push_ring.outside, false, __ATOMIC_RELEASE);
}
u32 core::push_ring_position() const {
    const auto &f = pfifo.cache;
    const auto &r = push_ring;
    if (f.subroutine & 1) return f.subroutine & ~3u;
    return r.wrapped && (f.dma_get < r.start || f.dma_get > r.end) ? r.left_at : f.dma_get;
}
void core::note_push_jump(u32 from, u32 to) {
    // A buffer called from the ring may end in a JUMP back, no RETURN, the game clearing SUBROUTINE
    // itself before its next CALL.
    auto &r = push_ring;
    const auto bring_back = [&] { if (to>=r.start && to<=std::max(r.end,r.outside_at+4))push_ring_back(to); };
    if ((pfifo.cache.subroutine & 1) && r.outside) {
        bring_back();
        return;
    }
    if (!r.wrapped) {
        // TEMP atomics: a job's pusher against the CPU's PUT (pull_job_note_put).
        const bool put_wrapped = __atomic_load_n(&r.put_wrapped, __ATOMIC_ACQUIRE);
        const u32 wrap_put = __atomic_load_n(&r.wrap_put, __ATOMIC_ACQUIRE);
        if (to < from && put_wrapped && wrap_put >= to && wrap_put < from && wrap_put - to < 0x20000u) {
            r.start = to;
            r.end = std::max(r.end, from + 4);
            r.wrapped = true;
            ++r.laps;
        }
    } else if (to == r.start && to < from) {
        r.end = std::max(r.end, from + 4);
        ++r.laps;
    } else if (from >= r.start && from < r.end && (to < r.start || to > r.end)) {
        r.left_at = from + 4;
    }
    if (r.outside) bring_back();
    else if (to < r.start || to > std::max(r.end, from)) push_ring_left(from);
}
void core::guard_ring_lap(u32 put, bool written) {
    guard_ring_lap(put, written, pfifo.cache.dma_put);
}
void core::guard_ring_lap(u32 put, bool written, u32 last) {
    if (!port.lapped_fences_release) return;
    auto &r = push_ring;
    if (written && put < last) {
        r.wrap_put = put;
        r.put_wrapped = true;
    }
    if (r.wrapped && put > last && last >= r.start) r.step = std::max(r.step, put - last);
    r.end = std::max(r.end, put);
    if (completions.empty()) return;
    const u64 lap = r.laps + (put < push_ring_position() ? 1u : 0u);
    const i64 size = static_cast<i64>(r.end) - static_cast<i64>(r.start);
    const i64 reach = std::max(static_cast<i64>(0x20000), 2 * static_cast<i64>(r.step));
    size_t count = 0;
    for (size_t n = 0; n < completions.size(); ++n) {
        const auto &c = completions[n];
        if (c.ring_epoch == r.epoch &&
           (static_cast<i64>(c.ring_lap) + 1 - static_cast<i64>(lap)) * size + static_cast<i64>(c.ring_at) - static_cast<i64>(put) >= reach) break;
        count = n + 1;
    }
    // TEMP pull_job_mode: a report waits for the renderer only ahead of a fence to be released now, which may not
    // pass it. Alone it holds nothing up: no commands of the writer's lie over it (Halo has one around nearly every draw).
    size_t reports_before = count;
    if (pull_job_mode >= 2) {
        reports_before = 0;
        for (size_t n = 0; n < count; ++n)
            if (completions[n].what != deferred_completion::kind::report && !completions[n].released) reports_before = n + 1;
    }
    size_t reports = 0;
    for (size_t n = 0; n < reports_before; ++n)
        if (completions[n].what == deferred_completion::kind::report) reports = n + 1;
    const u64 retired = completions_retired;
    complete_through(reports);
    count -= std::min<u64>(count, completions_retired - retired);
    const bool outer = writing_completions;
    writing_completions = true;
    for (size_t n = 0; n < count; ++n)
        if (!completions[n].released) {
            complete(completions[n]);
            completions[n].released = true;
        }
    writing_completions = outer;
}
bool core::backing_offset(const dma_address &at, u32 size, u32 &offset) {
    if (at.target == dma_target::local || at.target == dma_target::local_tiled) {
        offset = port.backing_address ? port.backing_address(port.context, at.address) : at.address;
        return static_cast<u64>(offset) + size <= memory_size;
    }
    return port.system_alias && port.system_alias(port.context, at, size, offset);
}
bool core::fence_report(deferred_completion &report) {
    dma_address at;
    u32 offset;
    if (!report.dma || !dma_translate(dma_decode(report.dma), report.offset, 16, at) || !backing_offset(at, 16, offset))
        return false;
    if (!ptimer.read(0x400, report.time[0])) report.time[0] = 0;
    if (!ptimer.read(0x410, report.time[1])) report.time[1] = 0;
    report.fenced = true;
    report.memory = offset;
    report.frame = vblanks;
    return true;
}
void core::publish_report_pages() {
    if (!report_page_emptied) return;
    report_page_emptied = false;
    const auto &was = host.report_pages;
    auto pages = decltype(host.report_pages){};
    for (u64 page = was.begin >> 12; was.begin < was.end && page <= (was.end - 1) >> 12 && page < report_page_refs.size(); ++page)
        if (report_page_refs[page]) pages.add(page << 12, (page + 1) << 12, memory_size);
    bool same = pages.begin == was.begin && pages.end == was.end;
    for (u64 word = pages.begin >> 18; same && pages.begin < pages.end && word <= (pages.end - 1) >> 18; ++word)
        same = pages.bits[word] == was.bits[word];
    if (same) return;
    host.report_pages = std::move(pages);
    ++host.pending_generation;
    publish_pending();
}
void core::settle_reports(u64 begin, u64 end, report_access access) {
    pull_job_tripwire("settle_reports");
    if (writing_completions || !host.report_pages.overlaps(begin, end)) return;
    size_t count = 0;
    u64 report = 0;
    for (auto at = fenced_report_at.lower_bound(static_cast<u32>(std::min<u64>(begin > 15 ? begin - 15 : 0, ~0u)));
        at != fenced_report_at.end() && at->first < end; ++at)
        if (static_cast<u64>(at->first) + 16 > begin && static_cast<size_t>(at->second - completions_retired) + 1 > count) {
            count = static_cast<size_t>(at->second - completions_retired) + 1;
            report = at->first;
        }
    if (!count) return;
    if (access != report_access::write && hand_over_by_progress) {
        const u64 number = completions_retired + count - 1;
        const u64 first = (std::max(begin, report) - report) / 4, last = (std::min(end, report + 16) - 1 - report) / 4;
        const u8 dwords = static_cast<u8>((2u << last) - (1u << first));
        if (access == report_access::unknown || number != looked_report || !(looked_dwords & dwords)) {
            if (access == report_access::read) {
                if (number != looked_report) looked_dwords = 0;
                looked_report = number;
                looked_dwords |= dwords;
            }
            fence_work work(*this);
            completions_due = std::max(completions_due, completions_retired + count);
            if (!completions[count - 1].job) flush_render_commands();
            advance_renderer();
            return;
        }
    }
    complete_through(count);
}
void core::complete_through(size_t count) {
    if (!count) return;
    fence_work work(*this);
    completions_due = std::max(completions_due, completions_retired + count);
    u64 job = completions[count - 1].job;
    if (!job) { flush_render_commands(); job = host.renderer.handed; }
    if (job && host.renderer.wait_drawn) {
        const u64 t0 = on_pull_job ? job_wait_now() : 0; // TEMP
        host.renderer.wait_drawn(host.renderer.context, job);
        if (t0) { job_waits[0].ns += job_wait_now() - t0; job_waits[0].n++; }
    }
    advance_renderer();
}
void core::complete_reports_at_vblank() {
    size_t count = 0;
    for (size_t n = 0; n < completions.size(); ++n)
        if (completions[n].fenced) {
            if (completions[n].frame + 2 > vblanks) break;
            count = n + 1;
        }
    complete_through(count);
}
void core::complete(const deferred_completion &completion) {
    switch (completion.what) {
        case deferred_completion::kind::semaphore: {
            dma_address at;
            if (completion.dma && dma_translate(dma_decode(completion.dma), completion.offset, 4, at))
                dma_store(at, &completion.value, 4);
            break;
        }
        case deferred_completion::kind::notifier: write_notifier(completion.dma, completion.offset); break;
        case deferred_completion::kind::report:
            write_report(completion.dma, completion.offset, completion.value, completion.fenced ? completion.time : nullptr);
            break;
        case deferred_completion::kind::pattern_colour: pgraph.regs[graphics::patt_color0 / 4] = completion.value; break;
    }
}
void core::advance_renderer() {
    pull_job_tripwire("advance_renderer");
    if (completions.empty() && !holding_for_renderer) return;
    fence_work work(*this);
    const std::atomic<u64> *finished = host.renderer.finished ? host.renderer.finished : host.renderer.drawn;
    const u64 drawn = finished ? finished->load(std::memory_order_acquire) : ~static_cast<u64>(0);
    bool reports_written = false;
    const bool outer = writing_completions;
    writing_completions = true;
    while (!completions.empty() && completions.front().job && completions.front().job <= drawn &&
          (!completions.front().fenced || completions_retired < completions_due)) {
        if (!completions.front().fenced) store_drawn_through(completions.front().job);
        if (!completions.front().released) complete(completions.front());
        reports_written = reports_written || completions.front().fenced;
        pop_completion();
    }
    writing_completions = outer;
    if (reports_written) publish_report_pages();
    if (finished && (renderer_waiting() || holding_for_renderer) && drawn >= host.renderer.handed)
        flush_render_commands();
}
bool core::push_completion(const deferred_completion &completion) {
    bool marked = false;
    if (completion.fenced) {
        fenced_report_at[completion.memory] = completions_retired + completions.size();
        const u64 pages = (memory_size + 4095) >> 12;
        if (report_page_refs.size() < pages) report_page_refs.resize(pages, 0);
        for (u64 page = completion.memory >> 12; page <= (static_cast<u64>(completion.memory) + 15) >> 12 && page < pages; ++page)
            marked |= !report_page_refs[page]++;
    } else {
        ++unfenced_completions;
    }
    completions.push_back(completion);
    auto &kept = completions.back();
    kept.ring_epoch = push_ring.epoch;
    kept.ring_lap = push_ring.laps;
    kept.ring_at = push_ring_position();
    return marked;
}
void core::pop_completion() {
    const deferred_completion &completion = completions.front();
    if (completion.fenced) {
        const auto at = fenced_report_at.find(completion.memory);
        if (at != fenced_report_at.end() && at->second == completions_retired) fenced_report_at.erase(at);
        for (u64 page = completion.memory >> 12; page <= (static_cast<u64>(completion.memory) + 15) >> 12 && page < report_page_refs.size(); ++page)
            report_page_emptied |= !--report_page_refs[page];
    } else {
        --unfenced_completions;
    }
    completions.pop_front();
    ++completions_retired;
}
void core::clear_completions() {
    completions.clear();
    completions_retired = completions_due = 0;
    unfenced_completions = 0;
    fenced_report_at.clear();
    looked_report = ~static_cast<u64>(0);
    std::fill(report_page_refs.begin(), report_page_refs.end(), 0);
    report_page_emptied = false;
}
bool core::renderer_waiting() const {
    if (unfenced_completions) return true;
    return holding_for_renderer && host.renderer.finished &&
           host.renderer.finished->load(std::memory_order_acquire) < host.renderer.handed;
}
i32 core::request_renderer_wake(void (*wake)()) {
    if (!host.renderer.notify_drawn || !wake) return -1;
    const u64 job = !completions.empty() && completions.front().job ? completions.front().job : host.renderer.handed;
    renderer_wake_job = job;
    if (host.renderer.notify_drawn(host.renderer.context, job, wake)) return 1;
    renderer_wake_job = 0;
    return 0;
}
void core::software_method(u32 subchannel, u32 method, u32 parameter) {
    auto &f = pfifo.cache;
    const u32 slot = (f.get & 0x3fc) >> 2;
    f.cache_method[slot] = ((subchannel & 7) << 13) | (method & 0x1ffc);
    f.cache_data[slot] = parameter;
    f.put = (f.get + 4) & 0x3fc;
    f.pull0 |= 0x100; // stopped on a software method
    pfifo.pending |= 1; // CACHE_ERROR
}
void core::stall_pusher(u32 error_bits, u32 get, u32 word) {
    // The pusher stops with the error in DMA_STATE and interrupts, DMA_PUSHER: the driver's handler
    // decides how the channel goes on.
    static constexpr const char *causes[8] = {"none", "a CALL inside a subroutine", "an invalid method",
        "a RETURN outside a subroutine", "an invalid command", "cause 5", "a word out of the DMA object's reach", "cause 7"};
    static bool said[8]{};
    if (const u32 cause = error_bits >> 29; !said[cause]) {
        said[cause] = true;
        const auto &f = pfifo.cache;
        std::fprintf(stderr, "[nvxx] DMA pusher error, %s: GET %08x PUT %08x word %08x, channel instance %05x\n",
                     causes[cause], get, f.dma_put, word, (f.dma_instance & 0xffffu) << 4);
    }
    pfifo.cache.dma_state |= error_bits;
    pfifo.pending |= 0x1000; // DMA_PUSHER
}
bool core::pull_continues(u32 instance) const {
    const auto &f = pfifo.cache;
    return (f.caches & 1) && (f.push0 & 1) && (f.dma_push & 1) && !(f.dma_push & 0x1000) && !(f.dma_state & 0xe0000000u) &&
           !(f.status & 0x10) && !(f.pull0 & 0x100) && pgraph.accepting() && !pfifo.requested &&
           (f.dma_ctl & f.dma_ctl_valid) && ((f.dma_instance & 0xffffu) << 4) == instance && push_view.valid &&
           push_view.instance == instance && push_view.ctl == f.dma_ctl;
}
// TEMP XBOX_LONG_JOB_MS: words the pull job moved this run, by class and method, for a long job's report.
job_method_row job_methods[256];
bool job_methods_on;
job_wait_row job_waits[4];
u64 job_wait_now() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
static void note_job_words(u32 cls, u32 method, u32 n) {
    const u32 key = cls << 16 | method;
    u32 i = (key * 2654435761u) >> 24;
    for (u32 k = 0; k < 256; ++k, i = (i + 1) & 255) {
        auto &r = job_methods[i];
        if (r.words && r.key != key) continue;
        r.key = key; r.words += n; r.runs++;
        return;
    }
}
void core::pfifo_pull() {
    if (port.method_observed) pfifo_pull_with<true>();
    else pfifo_pull_with<false>();
}
template<bool observed>
void core::pfifo_pull_with() {
    if (pulling || (pull_deferred && !on_pull_job)) return; // TEMP pull_deferred
    pulling = true;
    // Direct3D's GetVisibilityTestResult polls a visibility test's report.
    struct feed_renderer {
        core &gpu;
        ~feed_renderer() {
            const auto *progress = gpu.host.renderer.finished ? gpu.host.renderer.finished : gpu.host.renderer.drawn;
            if (progress && !gpu.host.render_commands.empty() &&
               ((gpu.host.render_commands.size() + gpu.host.merged_draws >= core::feed_commands &&
                 (!gpu.hand_over_by_progress || progress->load(std::memory_order_acquire) >= gpu.host.renderer.handed)) ||
                (gpu.hand_over_by_progress && gpu.report_unhanded())))
                gpu.flush_render_commands();
            if (gpu.publish_due && !on_pull_job) { // TEMP on_pull_job: the CPU's thread publishes as the job ends
                gpu.publish_due = false;
                gpu.publish_pending();
            }
        }
    } feed{*this};
    struct done_pulling { bool &flag; ~done_pulling() { flag = false; } } guard{pulling};
    auto &f = pfifo.cache;
    // The hardware puller runs continuously.
    for (u32 n = 0; n < 0x400000; ++n) {
        if (on_pull_job && pull_job_stop.load(std::memory_order_relaxed)) { ++pull_job_stops[15]; return; } // TEMP
        if (!(f.caches & 1)) return; // CACHE1 admitted
        if (!(f.push0 & 1)) return;
        if (!(f.dma_push & 1) || (f.dma_push & 0x1000)) return; // access and unread status
        if (f.dma_state & 0xe0000000u) return; // latched error stops dispatch
        if (f.status & 0x10) return; // driver commanded stall
        if (f.pull0 & 0x100) return; // a software method awaits the driver
        if (!pgraph.accepting()) { if (on_pull_job) ++pull_job_stops[0]; return; } // PGRAPH holds for its driver (TEMP count)
        if (on_pull_job && pfifo.requested) { ++pull_job_stops[13]; return; } // TEMP
        if (!pfifo.held && pfifo.requested && switch_to_requested_channel()) continue;
        u32 get = f.dma_get, put = f.dma_put;
        if (get == put) {
            pfifo.held = false;
            if (push_ring.outside) push_ring_back(get);
            if (on_pull_job) { ++pull_job_stops[14]; return; } // TEMP
            if (switch_to_requested_channel() || resume_unfinished_channel()) continue;
            return;
        }
        const u32 instance = (f.dma_instance & 0xffffu) << 4;
        load_dma_cache();
        // The pushbuffer lies wherever its DMA object says: local memory, or system memory the
        // board reaches over PCI or AGP. CACHE1 keeps the object until DMA_INSTANCE or DMA_CTL
        // changes, and the page a word lies in like its TLB.
        auto &view = push_view;
        if (!view.valid || view.instance != instance || view.ctl != f.dma_ctl) {
            view.object = dma_decode(instance);
            view.instance = instance;
            view.ctl = f.dma_ctl;
            view.page = ~0u;
            view.valid = true;
        }
        const u32 limit = view.object.limit;
        u32 word;
        dma_address at;
        const u8 *bytes = nullptr;
        const u32 position = view.object.adjust + get;
        bool translated = get <= limit && put <= limit;
        bool in_page = false;
        if (translated && (position >> 12) == view.page && (position & 0xfffu) <= 0xffcu && limit - get >= 3) {
            at = {view.page_target, view.page_base + (position & 0xfffu)};
            in_page = true;
        } else if (translated && (translated = dma_translate(view.object, get, 4, at)) && (position & 0xfffu) <= 0xffcu) {
            view.page = position >> 12;
            view.page_target = at.target;
            view.page_base = at.address - (position & 0xfffu);
            view.page_bytes = nullptr;
            view.clean_generation = ~0ull;
            if ((at.target == dma_target::local || at.target == dma_target::local_tiled) && port.memory &&
               static_cast<u64>(view.page_base) + 4096 <= memory_size &&
               (!port.backing_address || port.backing_address(port.context, view.page_base) == view.page_base))
                view.page_bytes = port.memory(port.context) + view.page_base;
            in_page = true;
        }
        bool clean_page = false;
        if (in_page && view.page_bytes) {
            if (view.clean_generation != host.pending_generation) {
                view.clean = push_page_clean(view.page_base);
                view.clean_generation = host.pending_generation;
            }
            clean_page = view.clean;
        }
        if (clean_page)
            bytes = view.page_bytes + (position & 0xfffu);
        else if (!translated || !(bytes = dma_bytes(at, 4))) {
            stall_pusher(6u << 29, get, 0);
            return;
        }
        std::memcpy(&word, bytes, 4);
        const u32 advance = (get + 4 > limit) ? 0 : get + 4;
        const u32 count = (f.dma_state >> 18) & 0x7ff;
        if (count) {
            // Data words of an open method passage. The 3D object's FLIP_STALL holds here, the word
            // unread, until the vblank handler's INCREMENT moves READ past WRITE.
            u32 subchannel = (f.dma_state >> 13) & 7;
            u32 offset = position & 0xfffu;
            for (;;) {
                const u32 left = (f.dma_state >> 18) & 0x7ff;
                const bool increments = (f.dma_state & 1) == 0;
                const u32 method = f.dma_state & 0x1ffc;
                if (on_pull_job && pull_job_stop.load(std::memory_order_relaxed)) { ++pull_job_stops[15]; return; } // TEMP
                if (on_pull_job && !pull_job_takes(subchannel, method, word)) return; // TEMP
                pfifo.held = (method == 0x130 && flip_stall_holds(subchannel)) ||
                           ((method == 0x12c || method == 0x130 || method == 0x100) && present_holds(subchannel, method, word)) ||
                           (host.renderer.finished && renderer_may_hold(subchannel, method) &&
                            renderer_holds(subchannel, method));
                if (pfifo.held) { if (on_pull_job) ++pull_job_stops[9]; return; } // TEMP count
                if (pull_stop_for_job && pull_job_takes(subchannel, method, word, false)) { pull_wants_job = true; return; } // TEMP
                u32 taken = 0;
                if (f.dcount && left > 1) {
                    u32 n = std::min(left, (0x1000u - offset) / 4);
                    n = std::min<u32>(n, static_cast<u32>((static_cast<u64>(limit) + 1 - get) / 4));
                    if (put > get) n = std::min(n, (put - get) / 4);
                    const u8 *span = n <= 1 ? nullptr : clean_page ? view.page_bytes + offset : dma_bytes(at, n * 4);
                    if ((taken = span ? puller_burst<observed>(subchannel, method, increments, span, n) : 0)) {
                        if (on_pull_job && job_methods_on) note_job_words(pgraph.context_cache[subchannel][0] & 0xfff, method, taken); // TEMP
                        get += taken * 4;
                        if (get > limit) get = 0;
                        f.dcount += taken;
                        if (increments) f.dma_state = (f.dma_state & ~0x1ffcu) | ((method + taken * 4) & 0x1ffcu);
                        f.dma_state = (f.dma_state & ~0x1ffc0000u) | ((left - taken) << 18);
                        f.dma_get = get;
                        f.status &= ~0x10u;
                        offset += taken * 4;
                    }
                }
                if (!taken) {
                    if (on_pull_job && job_methods_on) note_job_words(pgraph.context_cache[subchannel][0] & 0xfff, method, 1); // TEMP
                    get = (get + 4 > limit) ? 0 : get + 4;
                    if ((method == 0x17fc || method == 0x1800 || method == 0x1808) && !observed &&
                       !pgraph.notify_pending && !g2d.pending && (f.push1 & 0x1f) == graphics_channel &&
                       !(software_bound & (1u << subchannel))) {
                        const u32 cls = pgraph.context_cache[subchannel][0] & 0xfff;
                        if (cls && !is_2d_class(cls)) {
                            ++pgraph.evidence.methods;
                            pgraph.load_object(subchannel);
                            if (draw_method(method, word) == method_outcome::applied) goto consumed;
                            report_unmodelled(model.name, "PGRAPH method or its parameter not modelled (class << 16 | method)", static_cast<u64>(cls) << 16 | method);
                            goto consumed;
                        }
                    }
                    puller_method<observed>(subchannel, method, word);
                    consumed:
                    ++f.dcount;
                    if (increments) f.dma_state = (f.dma_state & ~0x1ffcu) | ((method + 4) & 0x1ffcu);
                    f.dma_state = (f.dma_state & ~0x1ffc0000u) | ((left - 1) << 18);
                    f.dma_get = get;
                    f.status &= ~0x10u;
                    offset += 4;
                }
                put = f.dma_put;
                if (!clean_page || !get || offset > 0xffcu || get == put || put > limit ||
                   !pull_continues(instance) || view.clean_generation != host.pending_generation) break;
                std::memcpy(&word, view.page_bytes + offset, 4);
                if ((f.dma_state >> 18) & 0x7ff) continue;
                const u32 kind = word & 0xe0030003u, words = (word >> 18) & 0x7ff;
                const u32 first = (get + 4 > limit) ? 0 : get + 4;
                if ((kind != 0 && kind != 0x40000000u) || !words || !first || first == put || limit - first < 3 ||
                   offset + 4 > 0xffcu) break;
                get = first;
                f.dma_state = (f.dma_state & ~0x1ffcffffu) | (kind ? 1u : 0u)
                          | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (words << 18);
                f.dcount = 0;
                f.dma_get = get;
                f.status &= ~0x10u;
                subchannel = (f.dma_state >> 13) & 7;
                offset += 4;
                std::memcpy(&word, view.page_bytes + offset, 4);
            }
            continue;
        } else if ((word & 0xe0000003u) == 0x20000000u) {
            // Old JUMP form.
            f.jmp_shadow = get + 4; get = word & 0x1fffffffu;
            note_push_jump(f.jmp_shadow - 4, get);
        } else if ((word & 3u) == 1) {
            f.jmp_shadow = get + 4; get = word & ~3u;
            note_push_jump(f.jmp_shadow - 4, get);
        } else if ((word & 3u) == 2) {
            if (f.subroutine & 1) { stall_pusher(1u << 29, get, word); return; }
            f.subroutine = get + 4; f.subroutine |= 1;
            if (!push_ring.outside) { push_ring.call_left = true; push_ring_left(get); }
            get = word & ~3u;
        } else if (word == 0x00020000u) {
            if (!(f.subroutine & 1)) { stall_pusher(3u << 29, get, word); return; }
            get = f.subroutine & ~3u; f.subroutine = 0;
            if (push_ring.call_left) push_ring_back(get);
        } else if ((word & 0xe0030003u) == 0) {
            get = advance;
            f.dma_state = (f.dma_state & ~0x1ffcffffu)
                      | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (((word >> 18) & 0x7ff) << 18);
            f.dcount = 0;
        } else if ((word & 0xe0030003u) == 0x40000000u) {
            get = advance;
            f.dma_state = (f.dma_state & ~0x1ffcffffu) | 1u
                      | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (((word >> 18) & 0x7ff) << 18);
            f.dcount = 0;
        } else {
            if (port.command_fault)
                port.command_fault(port.context, {instance, instance_dword(instance), limit, instance_dword(instance + 8),
                                                 at.address, get, put, word});
            stall_pusher(4u << 29, get, word); return;
        }
        f.dma_get = get;
        // A consumed word clears the low-mark hold.
        f.status &= ~0x10u;
    }
}
}
