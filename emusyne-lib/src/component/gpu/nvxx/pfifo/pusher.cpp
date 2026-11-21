#include "../nvxx.h"
#include <algorithm>
#include <cstdio>

namespace NVxx {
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
}
