//
// Created by . on 3/9/25.
//

#include <atomic>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include "../debug.h"
#include "dbglog.h"
#include "debugger.h"

#define EMUSYNE_TRACE_FILE_NAME "trace_log.txt"

namespace {
struct dbglog_file_sink {
    FILE *file{};
    std::atomic<bool> enabled{false};
    std::atomic<u64> bytes{0};
    std::atomic<bool> hit_cap{false};
    char dir[1024]{};
    char path[1100]{};
};

static dbglog_file_sink &get_dbglog_file_sink()
{
    static dbglog_file_sink sink{};
    return sink;
}

static bool dbglog_file_ensure_open(dbglog_file_sink &sink)
{
    if (sink.file) return true;
    snprintf(sink.path, sizeof(sink.path), "%s%s", sink.dir, EMUSYNE_TRACE_FILE_NAME);
    sink.file = fopen(sink.path, "w");
    if (!sink.file) {
        fprintf(stderr, "trace log: failed to open '%s'\n", sink.path);
        return false;
    }
    setvbuf(sink.file, nullptr, _IOFBF, 1 << 16);
    fputs("# emusyne trace start\n", sink.file);
    return true;
}

static void dbglog_file_write_line(const char *txt)
{
    dbglog_file_sink &sink = get_dbglog_file_sink();
    if (!sink.enabled.load(std::memory_order_acquire)) return;
    FILE *f = sink.file;
    if (!f) return;
    const i32 n = fprintf(f, "%s\n", txt);
    if (n <= 0) return;
    const u64 total = sink.bytes.fetch_add(static_cast<u64>(n), std::memory_order_relaxed) + static_cast<u64>(n);
    if (total >= DBGLOG_FILE_CAP_BYTES) {
        fputs("# emusyne trace stopped: size cap reached\n", f);
        sink.hit_cap.store(true, std::memory_order_relaxed);
        sink.enabled.store(false, std::memory_order_release);
    }
}
}

void dbglog_file_set_dir(const char *dir)
{
    dbglog_file_sink &sink = get_dbglog_file_sink();
    if (sink.file || !dir) return;
    snprintf(sink.dir, sizeof(sink.dir), "%s", dir);
}

bool dbglog_file_set_enabled(bool on)
{
    dbglog_file_sink &sink = get_dbglog_file_sink();
    if (!on) { sink.enabled.store(false, std::memory_order_release); return false; }
    if (sink.hit_cap.load(std::memory_order_relaxed)) return false;
    if (!dbglog_file_ensure_open(sink)) return false;
    sink.enabled.store(true, std::memory_order_release);
    return true;
}

bool dbglog_file_enabled() { return get_dbglog_file_sink().enabled.load(std::memory_order_acquire); }
u64 dbglog_file_bytes() { return get_dbglog_file_sink().bytes.load(std::memory_order_relaxed); }
bool dbglog_file_hit_cap() { return get_dbglog_file_sink().hit_cap.load(std::memory_order_relaxed); }
const char *dbglog_file_path() { return get_dbglog_file_sink().path; }

void dbglog_file_flush()
{
    dbglog_file_sink &sink = get_dbglog_file_sink();
    FILE *f = sink.file; // stdio locks make concurrent fflush/fprintf safe
    if (f && sink.enabled.load(std::memory_order_acquire)) fflush(f);
}

dbglog_category_node &dbglog_view::get_category_root()
{
    return category_root;
}

dbglog_category_node &dbglog_category_node::add_node(dbglog_view &dv, const char *inname, const char *inshort_name, u32 id, u32 color)
{
    //printf("\nAdd %s with ID %d", inname, id);
    dbglog_category_node &d = children.emplace_back();
    d.parent = this;
    snprintf(d.name, sizeof(d.name), "%s", inname);
    if (inshort_name)
        snprintf(d.short_name, sizeof(d.short_name), "%s", inshort_name);
    d.category_id = id;
    d.color = color;
    dv.id_to_category[id] = &d;
    dv.id_to_color[id] = color;
    return d;
}

void dbglog_view::extra_printf(const char *format, ...) {
    dbglog_entry *e = last_added;
    if (!e) return;
    e->extra.quickempty();
    va_list va;
    va_start(va, format);
    e->extra.vsprintf(format, va);
    va_end(va);
    if (e->file_written && e->extra.ptr[0]) dbglog_file_write_line(e->extra.ptr);
    __atomic_store_n(&updated, 3u, __ATOMIC_RELAXED);
}

void dbglog_view::set_enabled(u32 id, bool enabled)
{
    if (enabled && !items.data) items.data = std::make_unique<dbglog_entry[]>(MAX_DBGLOG_LINES);
    __atomic_store_n(&ids_enabled[id], static_cast<u32>(enabled), __ATOMIC_RELEASE);
}

void dbglog_view::add_printf(u32 id, u64 timecode, dbglog_severity severity, const char *format, ...) {
    if (!__atomic_load_n(&ids_enabled[id], __ATOMIC_ACQUIRE)) return;
    const u64 n = items.written;
    const bool held = (n >= MAX_DBGLOG_LINES) &&
                      ((n - MAX_DBGLOG_LINES) >= __atomic_load_n(&items.read_floor, __ATOMIC_SEQ_CST));
    char held_text[256];
    const char *text;
    va_list va;
    va_start(va, format);
    if (held) {
        last_added = nullptr;
        vsnprintf(held_text, sizeof(held_text), format, va);
        text = held_text;
    } else {
        dbglog_entry *e = &items.data[n % MAX_DBGLOG_LINES];
        last_added = e;
        e->category_id = id;
        e->timecode = timecode;
        e->severity = severity;
        e->text.quickempty();
        e->extra.quickempty();
        e->text.vsprintf(format, va);
        e->file_written = true;
        text = e->text.ptr;
    }
    va_end(va);
    dbglog_file_write_line(text);

    if (!held) {
        items.written = n + 1;
        __atomic_store_n(&items.published, n + 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&id_to_last_fires[id], timecode, __ATOMIC_RELAXED);
    __atomic_store_n(&newest_timecode, timecode, __ATOMIC_RELAXED);
    __atomic_store_n(&updated, 3u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&id_break[id], __ATOMIC_RELAXED)) {
        char reason[500];
        snprintf(reason, sizeof(reason), "DBG BREAK FOR CAT: %s - %s!", id_to_category[id]->name, text);
        dbg_break(reason, timecode);
    }
}

dbglog_read_window dbglog_view::begin_read()
{
    constexpr u64 visible = MAX_DBGLOG_LINES - DBGLOG_READ_SLACK;
    dbglog_read_window w{};
    if (!items.data) return w;
    const u64 n0 = __atomic_load_n(&items.published, __ATOMIC_ACQUIRE);
    const u64 floor = n0 > visible ? n0 - visible : 0;
    __atomic_store_n(&items.read_floor, floor, __ATOMIC_SEQ_CST);
    w.end = __atomic_load_n(&items.published, __ATOMIC_SEQ_CST);
    w.first = std::max(floor, w.end > visible ? w.end - visible : 0);
    return w;
}

void dbglog_view::end_read()
{
    __atomic_store_n(&items.read_floor, DBGLOG_NOT_READING, __ATOMIC_RELEASE);
}

u32 dbglog_view::count_visible_lines(const dbglog_read_window &w) const
{
    u32 n = 0;
    for (u64 i = w.first; i < w.end; i++) {
        if (__atomic_load_n(&ids_enabled[line(i).category_id], __ATOMIC_RELAXED)) n++;
    }
    return n;
}

u64 dbglog_view::get_nth_visible(const dbglog_read_window &w, u32 n) const
{
    u32 nth = 0;
    for (u64 i = w.first; i < w.end; i++) {
        if (__atomic_load_n(&ids_enabled[line(i).category_id], __ATOMIC_RELAXED)) {
            if (nth == n) return i;
            nth++;
        }
    }
    return w.end;
}

u64 dbglog_view::get_next_visible(const dbglog_read_window &w, u64 i) const
{
    for (i++; i < w.end; i++) {
        if (__atomic_load_n(&ids_enabled[line(i).category_id], __ATOMIC_RELAXED)) return i;
    }
    return w.end;
}

bool dbglog_view::last_fire_age(u32 id, i64 &age) const
{
    const u64 last = __atomic_load_n(&id_to_last_fires[id], __ATOMIC_RELAXED);
    if (!last) return false;
    age = static_cast<i64>(__atomic_load_n(&newest_timecode, __ATOMIC_RELAXED) - last);
    return true;
}
