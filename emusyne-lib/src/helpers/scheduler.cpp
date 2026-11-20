#include "dc_diag.h"
#include <cstdio>
#include <cstring>
#include <cassert>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <unordered_set>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include "scheduler.h"
#include "helpers/debug.h"

#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
void scheduler_deadline_diagnostic::note(const scheduler_event &event,
                                         scheduler_callback callback,
                                         u64 actual, u64 late_cycles) {
    if (late_cycles <= clock_hz / 2200) return;
    ++misses;
    max_late_cycles = std::max(max_late_cycles, late_cycles);
    if (misses > 8 && (misses & (misses - 1)) != 0) return;
    std::fprintf(stderr,
        "[scheduler-deadline] WARNING miss=%llu late_cycles=%llu late_us=%.3f "
        "max_late_cycles=%llu limit_us=%.3f scheduled=%lld actual=%llu "
        "clock_hz=%llu callback=%p key=%llu tag=%u event=%llu\n",
        static_cast<unsigned long long>(misses),
        static_cast<unsigned long long>(late_cycles),
        static_cast<f64>(late_cycles) * 1e6 / static_cast<f64>(clock_hz),
        static_cast<unsigned long long>(max_late_cycles), 1e6 / 2200.0,
        static_cast<long long>(event.timecode), static_cast<unsigned long long>(actual),
        static_cast<unsigned long long>(clock_hz), reinterpret_cast<const void *>(callback),
        static_cast<unsigned long long>(event.key), event.tag,
        static_cast<unsigned long long>(event.id));
}
#endif

namespace schedprof {
bool enabled = [] { const char *e = getenv("DC_EVPROF"); return e && *e != '0'; }();

namespace {
    struct slot_t { const void *key; unsigned long long ns; u32 n; };
    constexpr u32 CAP = 256;
    slot_t g_slots[CAP];

    inline slot_t &find(const void *key) {
        u32 h = static_cast<u32>(reinterpret_cast<uintptr_t>(key) >> 4) & (CAP - 1);
        for (u32 i = 0; i < CAP; i++, h = (h + 1) & (CAP - 1)) {
            if (g_slots[h].key == key || g_slots[h].key == nullptr) { g_slots[h].key = key; return g_slots[h]; }
        }
        return g_slots[0];
    }
}

inline unsigned long long now_ns() {
    return static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count());
}

void charge(const void *key, unsigned long long ns) { slot_t &s = find(key); s.ns += ns; s.n++; }

void reset() { memset(g_slots, 0, sizeof(g_slots)); }

void dump(void *stream, f64 frame_ms)
{
    FILE *f = static_cast<FILE *>(stream);
    for (i32 rank = 0; rank < 6; rank++) {
        u32 best = CAP;
        for (u32 i = 0; i < CAP; i++)
            if (g_slots[i].key && (best == CAP || g_slots[i].ns > g_slots[best].ns)) best = i;
        if (best == CAP || g_slots[best].ns == 0) break;
        const void *k = g_slots[best].key;
        const char *name = "?";
        if (k == reinterpret_cast<const void *>(1)) name = "SH4-run-chunk";
#ifndef _WIN32
        else { Dl_info di; if (dladdr(k, &di) && di.dli_sname) name = di.dli_sname; }
#endif
        fprintf(f, "    %-52.52s %7.2f ms (%5.1f%%) x%u\n", name,
                g_slots[best].ns / 1e6, 100.0 * (g_slots[best].ns / 1e6) / (frame_ms > 0 ? frame_ms : 1),
                g_slots[best].n);
        g_slots[best].ns = 0;
    }
}
} // namespace schedprof

namespace jitterprof {
bool enabled = [] { const char *e = getenv("SCHED_JITTER_PROFILE"); return e && *e != '0'; }();
namespace {
    unsigned long long g_hist[9];
    unsigned long long g_count, g_max;
    const void *g_max_cb;
    long long g_max_clock;
    constexpr unsigned long long edges[8] = {8, 32, 128, 512, 2048, 8192, 32768, 131072};
    struct dumper {
        ~dumper() {
            if (!enabled || !g_count) return;
            static constexpr const char *bucket_name[9] = {"<=8", "<=32", "<=128", "<=512",
                                                           "<=2k", "<=8k", "<=32k", "<=128k",
                                                           ">128k"};
            fprintf(stderr, "[SCHED-JITTER] n=%llu max=%llu cb=%p at_clock=%lld buckets{",
                    g_count, g_max, g_max_cb, g_max_clock);
            for (u32 i = 0; i < 9; i++)
                fprintf(stderr, "%s%s=%llu", i ? " " : "", bucket_name[i], g_hist[i]);
            fputs("}\n", stderr);
        }
    } g_dumper;
}
inline void note(const void *cb, long long jitter, long long clock) {
    const unsigned long long j = jitter < 0 ? 0 : static_cast<unsigned long long>(jitter);
    u32 bucket = 8;
    for (u32 i = 0; i < 8; i++) if (j <= edges[i]) { bucket = i; break; }
    g_hist[bucket]++;
    g_count++;
    if (j > g_max) { g_max = j; g_max_cb = cb; g_max_clock = clock; }
}
} // namespace jitterprof

namespace eventtrace {
namespace {
    struct state_t {
        FILE *file{};
        unsigned long long sequence{};
        unsigned long long hash{1469598103934665603ull};
        unsigned long long every{};
        long long from{};
        long long to{std::numeric_limits<long long>::max()};
        bool detailed_window{};

        state_t() {
            const char *path = getenv("SCHED_EVENT_TRACE");
            if (!path || !*path) return;
            file = fopen(path, "w");
            if (const char *value = getenv("SCHED_EVENT_TRACE_FROM")) {
                from = strtoll(value, nullptr, 10);
                detailed_window = true;
            }
            if (const char *value = getenv("SCHED_EVENT_TRACE_TO")) {
                to = strtoll(value, nullptr, 10);
                detailed_window = true;
            }
            if (const char *value = getenv("SCHED_EVENT_TRACE_EVERY"))
                every = strtoull(value, nullptr, 10);
            if (!every && !detailed_window) detailed_window = true;
        }
        ~state_t() {
            if (!file) return;
            if (every)
                fprintf(file, "final n=%llu h=%016llx\n", sequence, hash);
            fclose(file);
        }
    } state;
}

inline void note(const scheduler_event *event, const void *callback, long long actual,
                 long long jitter) {
    if (!state.file) return;
    const unsigned long long sequence = state.sequence++;

    uintptr_t image_offset = reinterpret_cast<uintptr_t>(callback);
    const char *symbol = "?";
#ifndef _WIN32
    Dl_info info{};
    if (dladdr(callback, &info)) {
        image_offset -= reinterpret_cast<uintptr_t>(info.dli_fbase);
        if (info.dli_sname) symbol = info.dli_sname;
    }
#endif
    const auto mix = [](unsigned long long hash, unsigned long long value) {
        return (hash ^ value) * 1099511628211ull;
    };
    state.hash = mix(state.hash, static_cast<unsigned long long>(event->timecode));
    state.hash = mix(state.hash, static_cast<unsigned long long>(actual));
    state.hash = mix(state.hash, static_cast<unsigned long long>(jitter));
    state.hash = mix(state.hash, static_cast<unsigned long long>(image_offset));
    state.hash = mix(state.hash, static_cast<unsigned long long>(event->key));
    state.hash = mix(state.hash, event->tag);
    state.hash = mix(state.hash, static_cast<unsigned long long>(event->id));

    if (state.detailed_window && actual >= state.from && actual <= state.to)
        fprintf(state.file,
                "n=%llu scheduled=%lld actual=%lld jitter=%lld callback=%llx symbol=%s "
                "key=%llu tag=%u id=%llu h=%016llx\n",
                sequence, static_cast<long long>(event->timecode), actual, jitter,
                static_cast<unsigned long long>(image_offset), symbol,
                static_cast<unsigned long long>(event->key), event->tag,
                static_cast<unsigned long long>(event->id), state.hash);
    if (state.every && (sequence + 1) % state.every == 0) {
        fprintf(state.file, "ck=%llu actual=%lld h=%016llx\n", sequence + 1, actual, state.hash);
        fflush(state.file);
    }
}
} // namespace eventtrace

void scheduler_t::del_event(scheduler_event *e)
{
    to_delete.items[to_delete.num++] = e;
    //printf("\nDELETE EVENT ID %lld", e->id);
    //if (e->id == 110) {

    //}
    e->next = nullptr;
    if (to_delete.num == SCHEDULER_DELETE_NUM) {
        printf("\nFILLED UP!");
        for (auto &item : to_delete.items) {
            if (item) {
                free(item);
                item = nullptr;
            }
        }
        to_delete.num = 0;
    }
}

scheduler_t::scheduler_t(u64 *in_clock) : clock(in_clock)
{
}

scheduler_t::scheduler_t(i64 *in_clock) : clock(reinterpret_cast<u64 *>(in_clock))
{
}


scheduler_t::~scheduler_t()
{
    clear();
}

void scheduler_t::clear()
{
    scheduler_event *cur = first_event;
    while (cur != nullptr) {
        scheduler_event *d = cur;

        cur = cur->next;

        if (d->still_sched) *d->still_sched = false;
        del_event(d);
    }
    set_first_event(nullptr);
}

scheduler_event *scheduler_t::alloc_event(i64 timecode, u64 key, scheduler_event *next, u64 id) {
    scheduler_event *se;

    // Reuse a if we can. FOR SPEED!
    if (to_delete.num) {
        to_delete.num--;
        se = to_delete.items[to_delete.num];
        to_delete.items[to_delete.num] = nullptr;
    }
    else {
        se = static_cast<scheduler_event *>(malloc(sizeof(scheduler_event)));
        if (!se) printf("\nWARN BAD SE PTR!");
    }

    se->timecode = timecode;
    se->id = id;
    se->key = key;
    se->next = next;
    se->tag = 0;
    se->identity = {};
    return se;
}

scheduled_bound_function *scheduler_t::bind_function(scheduler_callback func, void *ptr)
{
    auto *f = static_cast<scheduled_bound_function *>(malloc(sizeof(scheduled_bound_function)));
    f->func[0] = func;
    f->func[1] = func;
    f->ptr = ptr;
    return f;
}

void scheduler_t::delete_if_exist(u64 id)
{
    // If empty...
    if (first_event == nullptr) return;
    if (id == 0) return;

    // If first/one...
    scheduler_event *e;
    if (first_event->id == id) {
        e = first_event;
        set_first_event(e->next);

        if (e->still_sched) *e->still_sched = false;
        //printf("\n\n\nSCHED:Deleting first event!");
        del_event(e);
        return;
    }
    e = first_event;
    scheduler_event *last = nullptr;

    while (e != nullptr) {
        if (e->id == id) {
            // Delete current.
            if (last) last->next = e->next;
            if (e->still_sched) *e->still_sched = false;
            del_event(e);
            return;
        }

        //printf("\n\n\nSCHED:Deleting event!");
        last = e;
        e = e->next;
    }
}

template u64 scheduler_t::bind_or_run<true>(scheduler_event *e, void *ptr, scheduler_callback func,
    scheduler_callback func_debug, i64 timecode, u64 key, bool *still_sched, scheduler_event_identity identity);
template u64 scheduler_t::bind_or_run<false>(scheduler_event *e, void *ptr, scheduler_callback func,
    scheduler_callback func_debug, i64 timecode, u64 key, bool *still_sched, scheduler_event_identity identity);

template<bool do_debug>
u64 scheduler_t::bind_or_run(scheduler_event *e, void *ptr, scheduler_callback func, scheduler_callback func_debug,
    i64 timecode, u64 key, bool *still_sched, scheduler_event_identity identity) {
    if (!e) {
        if (still_sched) *still_sched = false;
        if constexpr (do_debug) func_debug(ptr, key, timecode, 0);
        else func(ptr, key, timecode, 0);
        return 0;
    }

    if (still_sched) *still_sched = true;
    e->bound_func.ptr = ptr;
    e->bound_func.func[0] = func;
    e->bound_func.func[1] = func_debug;
    e->still_sched = still_sched;
    e->identity = identity;
    return e->id;
}

u64 scheduler_t::bind_or_run(scheduler_event *e, void *ptr, scheduler_callback func, i64 timecode, u64 key,
    bool *still_sched, scheduler_event_identity identity) {
    if (!e) {
        if (still_sched) *still_sched = false;
        func(ptr, key, timecode, 0);
        return 0;
    }

    if (still_sched) *still_sched = true;
    e->bound_func.ptr = ptr;
    e->bound_func.func[0] = func;
    e->bound_func.func[1] = func;
    e->still_sched = still_sched;
    e->identity = identity;
    return e->id;
}

void scheduler_t::pprint_list(char *s)
{
    return;
    //printf("\n\nScheduled tasks %s:", s);
    scheduler_event *e = first_event;
    u32 i = 0;
    while (e) {
        //printf("\n%d. %lld", i++, e->id);
        e = e->next;
    }
    //printf("\n");
}

u64 scheduler_t::add_or_run_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
    scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 1);
    return bind_or_run(e, ptr, callback, timecode, key, still_sched, identity);
}

template u64 scheduler_t::add_or_run_abs<false>(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
    scheduler_callback callback_debug, bool *still_sched, scheduler_event_identity identity);
template u64 scheduler_t::add_or_run_abs<true>(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
    scheduler_callback callback_debug, bool *still_sched, scheduler_event_identity identity);

template<bool do_debug>
u64 scheduler_t::add_or_run_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
    scheduler_callback callback_debug, bool *still_sched, scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 1);
    return bind_or_run<do_debug>(e, ptr, callback, callback_debug, timecode, key, still_sched, identity);
}

u64 scheduler_t::only_add_abs_w_tag(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
    u32 tag, scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 0);
    u64 id = bind_or_run(e, ptr, callback, timecode, key, still_sched, identity);
    e->tag = tag;
    //printf("\n%lld %lld", id, key);
    return id;
}

u64 scheduler_t::only_add_abs_w_tag(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
    scheduler_callback callback_debug, bool *still_sched, u32 tag, scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 0);
    u64 id = bind_or_run<false>(e, ptr, callback, callback_debug, timecode, key, still_sched, identity);
    e->tag = tag;
    //printf("\n%lld %lld", id, key);
    return id;
}

u64 scheduler_t::only_add_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
    scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 0);
    u64 id = bind_or_run(e, ptr, callback, timecode, key, still_sched, identity);
    //printf("\n%lld %lld", id, key);
    return id;
}

u64 scheduler_t::only_add_abs(i64 timecode, u64 key, void *ptr, scheduler_callback callback,
    scheduler_callback callback_debug, bool *still_sched, scheduler_event_identity identity) {
    scheduler_event *e = add_abs(timecode, key, 0);
    // bind or run will only run if it gets a pointer *e
    u64 id = bind_or_run<false>(e, ptr, callback, callback_debug, timecode, key, still_sched, identity);
    return id;
}

u64 scheduler_t::add_after_first_event(void *ptr, scheduler_callback callback, scheduler_callback callback_debug,
    bool *still_sched, scheduler_event_identity identity) {
    if (first_event == nullptr) {
        return only_add_abs(static_cast<i64>(current_time()) + 1, 0, ptr, callback, callback_debug, still_sched,
            identity);
    }
    const i64 tc = first_event->timecode;
    *clock = static_cast<u64>(tc);

    scheduler_event *insert_after = first_event;
    while (insert_after->next != nullptr && insert_after->next->timecode == tc)
        insert_after = insert_after->next;

    u64 id = id_counter++;
    scheduler_event *e = alloc_event(tc, 0, insert_after->next, id);
    insert_after->next = e;
    e->bound_func.ptr = ptr;
    e->bound_func.func[0] = callback;
    e->bound_func.func[1] = callback_debug;
    e->still_sched = still_sched;
    e->identity = identity;
    if (still_sched) *still_sched = true;
    return id;
}

u64 scheduler_t::add_next(u64 key, void *ptr, scheduler_callback callback, bool *still_sched,
    scheduler_event_identity identity) {
    u64 id = id_counter++;
    //printf("\nscheduler_add_next(id:%lld)", id-100);
    set_first_event(alloc_event(0, key, first_event, id));
    if (still_sched) *still_sched = true;
    first_event->bound_func.ptr = ptr;
    first_event->bound_func.func[0] = callback;
    first_event->bound_func.func[1] = callback;
    first_event->still_sched = still_sched;
    first_event->identity = identity;
    return id;
}

u64 scheduler_t::add_next(u64 key, void *ptr, scheduler_callback callback, scheduler_callback callback_debug,
    bool *still_sched, scheduler_event_identity identity) {
    u64 id = id_counter++;
    set_first_event(alloc_event(0, key, first_event, id));
    if (still_sched) *still_sched = true;
    first_event->bound_func.ptr = ptr;
    first_event->bound_func.func[0] = callback;
    first_event->bound_func.func[1] = callback_debug;
    first_event->still_sched = still_sched;
    first_event->identity = identity;
    return id;
}

scheduler_event *scheduler_t::add_abs(i64 timecode, u64 key, u32 do_instant) {
    u32 instant = 0;
    //assert(timecode>=-2);
    //assert(timecode<50000);
    u64 id = id_counter++;
    //printf("\nAdd item timecode:%lld id:%lld", timecode, id);
    i64 curtime = current_time();
    if ((timecode <= curtime) || (timecode == 0)) {
        if (do_instant) {
            return nullptr;
        }
        else {
            set_first_event(alloc_event(timecode, key, first_event, id));
            return first_event;
        }
    }

    // Insert into linked list at correct place
    // No events currently...
    scheduler_event *re = nullptr;
    if (first_event == nullptr) {
        //printf("\nMAKE FIRST %lld!", id);
        set_first_event(alloc_event(timecode, key, nullptr, id));
        return first_event;
    }
    else if (first_event->next == nullptr) { // If there's only one item...
        if (timecode <= first_event->timecode) { // Insert before first
            //printf("\n1 there. insert before!");
            set_first_event(alloc_event(timecode, key, first_event, id)); re = first_event;
        }
        else { // Insert after first
            //printf("\n1 there. insert after!");
            re = first_event->next = alloc_event(timecode, key, nullptr, id);
        }
        return re;
    }

    // First see if we insert to the first...
    if (first_event->timecode > timecode) {
        //printf("\ninsert first of many!");
        set_first_event(alloc_event(timecode, key, first_event, id));
        return first_event;
    }

    // If we're at this point, the list has two or more events, and does not need an insertion at the start.
    // Find one to insert AFTER
    scheduler_event *insert_after = first_event;
    while (insert_after->next != nullptr) {
        if (insert_after->next->timecode > timecode) break;
        insert_after = insert_after->next;
    }

    scheduler_event *after_after = nullptr;
    if (insert_after->next) after_after = insert_after->next;
    re = insert_after->next = alloc_event(timecode, key, after_after, id);
    //printf("\nInserted later after %lld", insert_after->id);
    return re;
}


#if DC_EVCOUNT
u64 g_ev_total = 0, g_sh4_segments = 0;
#endif

template<bool do_debug>
u32 scheduler_t::dispatch_first()
{
    scheduler_event *e = first_event;
    const i64 actual = current_time();
    const i64 jitter = actual - e->timecode;
    const auto callback = e->bound_func.func[do_debug];
#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
    if (deadline_diagnostic.enabled)
        deadline_diagnostic.note(*e, callback, static_cast<u64>(actual),
                                 static_cast<u64>(jitter));
#endif
    if (jitterprof::enabled)
        jitterprof::note(reinterpret_cast<const void *>(callback), jitter, actual);
    eventtrace::note(e, reinterpret_cast<const void *>(callback), actual, jitter);
    set_first_event(e->next);
    if (e->still_sched) *e->still_sched = false;
    e->next = nullptr;
#if DC_EVCOUNT
    g_ev_total++;
#endif
    in_event = true;
    if (schedprof::enabled) {
        const auto t0 = schedprof::now_ns();
        callback(e->bound_func.ptr, e->key, actual, static_cast<u32>(jitter));
        schedprof::charge(reinterpret_cast<const void *>(callback), schedprof::now_ns() - t0);
    } else {
        callback(e->bound_func.ptr, e->key, actual, static_cast<u32>(jitter));
    }
    const u32 tag = e->tag;
    del_event(e);
    in_event = false;
    return tag;
}

template<bool do_debug, scheduler_execution execution, bool until_tag>
void scheduler_t::run_loop(u64 limit)
{
    constexpr bool event_only = execution == scheduler_execution::event_only;
    const u64 exit_at = *clock + limit;
    if constexpr (!until_tag && !event_only)
        cycles_left_to_run += static_cast<i64>(limit);

    while (!dbg.do_break && first_event) {
        loop_start_clock = current_time();
        if constexpr (event_only) {
            if constexpr (!until_tag) {
                if (*clock >= exit_at) break;
            }
            if (first_event->timecode > current_time())
                *clock = static_cast<u64>(first_event->timecode);
        } else {
            if (first_event->timecode > loop_start_clock) {
                if constexpr (!until_tag) {
                    if (cycles_left_to_run <= 0) break;
                }
                i64 budget = first_event->timecode - loop_start_clock;
                if constexpr (execution == scheduler_execution::bounded)
                    budget = std::min(budget, max_block_size);
                if constexpr (!until_tag)
                    budget = std::min(budget, cycles_left_to_run);
                in_event = false;
                if constexpr (until_tag) run_horizon = INT64_MAX;
                else run_horizon = loop_start_clock + cycles_left_to_run;
#if DC_EVCOUNT
                g_sh4_segments++;
#endif
                if (schedprof::enabled) {
                    const auto t0 = schedprof::now_ns();
                    run.func[do_debug](run.ptr, budget, *clock, 0);
                    schedprof::charge(reinterpret_cast<const void *>(1), schedprof::now_ns() - t0);
                } else {
                    run.func[do_debug](run.ptr, budget, *clock, 0);
                }
                if constexpr (!until_tag)
                    cycles_left_to_run -= current_time() - loop_start_clock;
                continue;
            }
        }

        const i64 before = current_time();
        const u32 dispatched_tag = dispatch_first<do_debug>();
        if constexpr (until_tag) {
            if (dispatched_tag == limit) break;
        } else if constexpr (!event_only) {
            const i64 elapsed = current_time() - before;
            cycles_left_to_run -= elapsed;
            if (elapsed && cycles_left_to_run <= 0) break;
        }
    }
    if (dbg.do_break) cycles_left_to_run = 0;
    in_event = false;
}

template<bool do_debug, scheduler_execution execution>
void scheduler_t::run_for_cycles(u64 howmany)
{
    run_loop<do_debug, execution, false>(howmany);
}

template<bool do_debug, scheduler_execution execution>
void scheduler_t::run_til_tag(u32 tag)
{
    run_loop<do_debug, execution, true>(tag);
}

#define INSTANTIATE_SCHEDULER(execution) \
    template void scheduler_t::run_for_cycles<false, execution>(u64); \
    template void scheduler_t::run_for_cycles<true, execution>(u64); \
    template void scheduler_t::run_til_tag<false, execution>(u32); \
    template void scheduler_t::run_til_tag<true, execution>(u32);
INSTANTIATE_SCHEDULER(scheduler_execution::bounded)
INSTANTIATE_SCHEDULER(scheduler_execution::event_only)
INSTANTIATE_SCHEDULER(scheduler_execution::bus_cpu_split)
#undef INSTANTIATE_SCHEDULER

void scheduler_t::from_event_adjust_master_clock(i64 howmany)
{
    // If called from an event, this will accurately adjust the clock.
    // If called from inside a cycle block, this may cause jitter; adjust there as well!
    //assert(in_event);
    *(clock) += howmany;
}

#include "helpers/serialize/serialize.h"

void scheduler_t::register_callback(void *ptr, scheduler_callback func, scheduler_callback func_debug, bool *still_sched)
{
    bool found = false;
    for (auto &r : reg_funcs)
        if (r.ptr == ptr && r.func[0] == func && r.func[1] == func_debug) { found = true; break; }
    if (!found)
        reg_funcs.push_back({
            .ptr = ptr,
            .func = {func, func_debug},
            .still_sched = still_sched,
        });

    if (reg_stills.empty()) reg_stills.push_back(nullptr);
    if (still_sched) {
        bool sf = false;
        for (auto *s : reg_stills) if (s == still_sched) { sf = true; break; }
        if (!sf) reg_stills.push_back(still_sched);
    }
}

void scheduler_t::register_callback(scheduler_event_identity identity, void *ptr, scheduler_callback func,
    scheduler_callback func_debug, bool *still_sched) {
    assert(identity.device_id);
    assert(identity.callback_id);
    for (reg_func_t &registered : reg_funcs) {
        if (registered.ptr != ptr || registered.func[0] != func || registered.func[1] != func_debug) continue;
        registered.still_sched = still_sched;
        registered.identity = identity;
        return;
    }
    reg_funcs.push_back({
        .ptr = ptr,
        .func = {func, func_debug},
        .still_sched = still_sched,
        .identity = identity,
    });
}

void scheduler_t::unregister_callbacks_for_device(u64 device_id) {
    cancel_events_for_device(device_id);
    std::erase_if(reg_cancellations, [device_id](const reg_cancellation_t &r) {
        return r.device_id && *r.device_id == device_id;
    });
    for (auto registered = reg_funcs.begin(); registered != reg_funcs.end();) {
        if (!registered->identity.device_id || *registered->identity.device_id != device_id) {
            registered++;
            continue;
        }
        bool *still_sched = registered->still_sched;
        registered = reg_funcs.erase(registered);
        if (!still_sched) continue;
        reg_stills.erase(std::remove(reg_stills.begin(), reg_stills.end(), still_sched), reg_stills.end());
    }
}

void scheduler_t::register_cancellation_pointer(u64 *event_id, const u64 *device_id, u32 slot_id)
{
    assert(event_id);
    assert(bool(device_id) == bool(slot_id));
    for (const auto &r : reg_cancellations) {
        if (r.event_id != event_id) continue;
        assert(r.device_id == device_id && r.slot_id == slot_id);
        return;
    }
    reg_cancellations.push_back({event_id, device_id, slot_id});
}

void scheduler_t::serialize(serialized_state &state)
{
    if (reg_stills.empty()) reg_stills.push_back(nullptr);
    std::unordered_set<u64> pending;
    for (scheduler_event *e = first_event; e; e = e->next) pending.insert(e->id);
    u32 count = pending.size();
    Sadd(state, &count, sizeof(count));
    for (scheduler_event *e = first_event; e; e = e->next) {
        u32 fi = 0xFFFFFFFFu, si = 0;
        for (u32 i = 0; i < reg_funcs.size(); i++)
            if (reg_funcs[i].ptr == e->bound_func.ptr && reg_funcs[i].func[0] == e->bound_func.func[0]
                && reg_funcs[i].func[1] == e->bound_func.func[1]) { fi = i; break; }
        for (u32 i = 0; i < reg_stills.size(); i++)
            if (reg_stills[i] == e->still_sched) { si = i; break; }
        assert(fi != 0xFFFFFFFFu);
        assert(reg_stills[si] == e->still_sched);
        Sadd(state, &fi, sizeof(fi));
        Sadd(state, &si, sizeof(si));
        Sadd(state, &e->timecode, sizeof(e->timecode));
        Sadd(state, &e->key, sizeof(e->key));
        Sadd(state, &e->tag, sizeof(e->tag));
        Sadd(state, &e->id, sizeof(e->id));
    }
    Sadd(state, &id_counter, sizeof(id_counter));
    const u32 handles = reg_cancellations.size();
    Sadd(state, &handles, sizeof(handles));
    for (const auto &handle : reg_cancellations) {
        const u64 id = pending.contains(*handle.event_id) ? *handle.event_id : 0;
        Sadd(state, &id, sizeof(id));
    }
}

bool scheduler_t::validate_serialized_events(const serialized_state &state, u64 end) const
{
    u64 pos = state.iter.offset;
    if (end > state.buf.size() || pos > end || end - pos < sizeof(u32)) return false;
    const auto read = [&](auto &value) {
        memcpy(&value, state.buf.data() + pos, sizeof(value));
        pos += sizeof(value);
    };
    u32 count;
    read(count);
    constexpr u64 event_bytes = sizeof(u32) * 3 + sizeof(u64) * 3;
    if (count > (end - pos) / event_bytes) return false;
    i64 previous = std::numeric_limits<i64>::min();
    std::unordered_set<u64> pending;
    u64 max_id = 0;
    for (u32 i = 0; i < count; ++i) {
        u32 fi, si, tag;
        i64 when;
        u64 key, id;
        read(fi); read(si); read(when); read(key); read(tag); read(id);
        if (fi >= reg_funcs.size() || si >= reg_stills.size() || when < previous ||
            !id || !pending.insert(id).second) return false;
        previous = when;
        max_id = std::max(max_id, id);
    }
    if (end - pos < sizeof(u64) + sizeof(u32)) return false;
    u64 next_id;
    u32 handles;
    read(next_id); read(handles);
    if (next_id <= max_id || handles != reg_cancellations.size() ||
        end - pos != handles * sizeof(u64)) return false;
    for (u32 i = 0; i < handles; ++i) {
        u64 id;
        read(id);
        if (id && !pending.contains(id)) return false;
    }
    return true;
}

bool scheduler_t::deserialize(serialized_state &state)
{
    u64 end = state.buf.size();
    if (state.iter.offset > end) return false;
    for (const auto &section : state.sections) {
        if (section.offset != state.iter.offset) continue;
        if (section.sz > state.buf.size() - state.iter.offset) return false;
        end = section.offset + section.sz;
        break;
    }
    if (!validate_serialized_events(state, end)) return false;
    clear();
    for (auto *still : reg_stills) if (still) *still = false;
    u32 count = 0;
    Sload(state, &count, sizeof(count));
    scheduler_event *tail = nullptr;
    for (u32 i = 0; i < count; i++) {
        u32 fi = 0, si = 0; i64 timecode = 0; u64 key = 0; u32 tag = 0; u64 id = 0;
        Sload(state, &fi, sizeof(fi));
        Sload(state, &si, sizeof(si));
        Sload(state, &timecode, sizeof(timecode));
        Sload(state, &key, sizeof(key));
        Sload(state, &tag, sizeof(tag));
        Sload(state, &id, sizeof(id));
        scheduler_event *e = alloc_event(timecode, key, nullptr, id);
        e->bound_func.ptr = reg_funcs[fi].ptr;
        e->bound_func.func[0] = reg_funcs[fi].func[0];
        e->bound_func.func[1] = reg_funcs[fi].func[1];
        e->still_sched = reg_stills[si];
        e->tag = tag;
        if (e->still_sched) *e->still_sched = true;
        if (tail) tail->next = e; else first_event = e;
        tail = e;
    }
    Sload(state, &id_counter, sizeof(id_counter));
    u32 handles;
    Sload(state, &handles, sizeof(handles));
    for (const auto &handle : reg_cancellations) Sload(state, handle.event_id, sizeof(*handle.event_id));
    set_first_event(first_event);
    return true;
}

void scheduler_t::serialize_stable(serialized_state &state) {
    std::unordered_set<u64> pending;
    for (scheduler_event *event = first_event; event; event = event->next) {
        assert(event->identity.valid());
        pending.insert(event->id);
    }
    const u32 count = pending.size();
    Sadd(state, &count, sizeof(count));
    for (scheduler_event *event = first_event; event; event = event->next) {
        const u64 device_id = event->identity.device_id ? *event->identity.device_id : 0;
        Sadd(state, &device_id, sizeof(device_id));
        Sadd(state, &event->identity.callback_id, sizeof(event->identity.callback_id));
        Sadd(state, &event->timecode, sizeof(event->timecode));
        Sadd(state, &event->key, sizeof(event->key));
        Sadd(state, &event->tag, sizeof(event->tag));
        Sadd(state, &event->id, sizeof(event->id));
    }
    Sadd(state, &id_counter, sizeof(id_counter));
    const u32 handles = reg_cancellations.size();
    Sadd(state, &handles, sizeof(handles));
    for (const auto &handle : reg_cancellations) {
        assert(handle.device_id && *handle.device_id && handle.slot_id);
        const u64 device_id = handle.device_id ? *handle.device_id : 0;
        const u64 id = pending.contains(*handle.event_id) ? *handle.event_id : 0;
        Sadd(state, &device_id, sizeof(device_id));
        Sadd(state, &handle.slot_id, sizeof(handle.slot_id));
        Sadd(state, &id, sizeof(id));
    }
}

bool scheduler_t::deserialize_stable(serialized_state &state) {
    u64 pos = state.iter.offset, end = state.buf.size();
    if (pos > end) return false;
    for (const auto &section : state.sections) {
        if (section.offset != pos) continue;
        if (section.sz > end - pos) return false;
        end = pos + section.sz;
        break;
    }
    const auto read = [&](auto &value) {
        if (end - pos < sizeof(value)) return false;
        memcpy(&value, state.buf.data() + pos, sizeof(value));
        pos += sizeof(value);
        return true;
    };
    struct saved_event {
        reg_func_t *binding;
        i64 timecode;
        u64 key;
        u32 tag;
        u64 id;
    };
    std::vector<saved_event> events;
    std::unordered_set<u64> pending;
    u32 count;
    constexpr u64 event_bytes = sizeof(u64) * 4 + sizeof(u32) * 2;
    if (!read(count) || count > (end - pos) / event_bytes) return false;
    u64 max_id = 0;
    i64 previous = std::numeric_limits<i64>::min();
    for (u32 index = 0; index < count; ++index) {
        u64 device_id;
        u32 callback_id;
        saved_event event{};
        if (!read(device_id) || !read(callback_id) || !read(event.timecode) ||
            !read(event.key) || !read(event.tag) || !read(event.id)) return false;
        if (!device_id || !callback_id || !event.id || event.timecode < previous ||
            !pending.insert(event.id).second) return false;
        previous = event.timecode;
        max_id = std::max(max_id, event.id);
        for (auto &registered : reg_funcs) {
            if (!registered.identity.device_id || *registered.identity.device_id != device_id ||
                registered.identity.callback_id != callback_id) continue;
            if (event.binding) return false;
            event.binding = &registered;
        }
        if (!event.binding) return false;
        events.push_back(event);
    }
    u64 next_id;
    u32 handles;
    if (!read(next_id) || !read(handles) || next_id <= max_id || handles != reg_cancellations.size() ||
        end - pos != static_cast<u64>(handles) * (sizeof(u64) * 2 + sizeof(u32))) return false;
    std::vector<std::pair<u64 *, u64>> values;
    std::unordered_set<u64 *> seen_handles;
    for (u32 index = 0; index < handles; ++index) {
        u64 device_id, id;
        u32 slot_id;
        if (!read(device_id) || !read(slot_id) || !read(id) || !device_id || !slot_id ||
            (id && !pending.contains(id))) return false;
        u64 *handle = nullptr;
        for (const auto &registered : reg_cancellations) {
            if (!registered.device_id || *registered.device_id != device_id || registered.slot_id != slot_id)
                continue;
            if (handle) return false;
            handle = registered.event_id;
        }
        if (!handle || !seen_handles.insert(handle).second) return false;
        values.emplace_back(handle, id);
    }

    clear();
    for (auto &registered : reg_funcs)
        if (registered.still_sched) *registered.still_sched = false;
    scheduler_event *tail = nullptr;
    for (const auto &saved : events) {
        scheduler_event *event = alloc_event(saved.timecode, saved.key, nullptr, saved.id);
        event->bound_func.ptr = saved.binding->ptr;
        event->bound_func.func[0] = saved.binding->func[0];
        event->bound_func.func[1] = saved.binding->func[1];
        event->still_sched = saved.binding->still_sched;
        event->identity = saved.binding->identity;
        event->tag = saved.tag;
        if (event->still_sched) *event->still_sched = true;
        if (tail) tail->next = event; else first_event = event;
        tail = event;
    }
    for (const auto &[handle, id] : values) *handle = id;
    id_counter = next_id;
    state.iter.offset = pos;
    set_first_event(first_event);
    return true;
}

void scheduler_t::cancel_events_for_device(u64 device_id) {
    scheduler_event *event = first_event;
    scheduler_event *previous = nullptr;
    while (event) {
        scheduler_event *next = event->next;
        if (event->identity.device_id && *event->identity.device_id == device_id) {
            if (previous) previous->next = next;
            else
                first_event = next;
            if (event->still_sched) *event->still_sched = false;
            del_event(event);
        } else {
            previous = event;
        }
        event = next;
    }
    set_first_event(first_event);
}
