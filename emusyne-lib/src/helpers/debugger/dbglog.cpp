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

void dbglog_view::add_item(u32 id, u64 timecode, dbglog_severity severity, const char *txt)
{
    printf("\nLog ID %d", id);
    if (!this->ids_enabled[id]) return;
    if (this->items.len >= MAX_DBGLOG_LINES) {
        // Move first entry forward
        this->items.first_entry = (this->items.first_entry + 1) % MAX_DBGLOG_LINES;
    }
    dbglog_entry *e = &this->items.data[this->items.next_entry];
    e->category_id = id;
    e->timecode = timecode;
    e->severity = severity;
    e->text.quickempty();
    e->extra.quickempty();
    e->text.sprintf("%s", txt);
    e->file_written = false;
    dbglog_file_write_line(e->text.ptr);
    e->file_written = true;

    this->items.next_entry = (this->items.next_entry + 1) % MAX_DBGLOG_LINES;

    if (this->items.len < MAX_DBGLOG_LINES) {
        this->items.len++;
    }
    this->updated = 3;
}


void dbglog_view::extra_printf( const char *format, ...) {
    dbglog_entry *e = last_added;
    if (!e) {
        printf("\nWARN IT IS NULL!?");
        return;
    }
    e->extra.quickempty();
    va_list va;
    va_start(va, format);
    e->extra.vsprintf(format, va);
    va_end(va);
    if (e->file_written && e->extra.ptr[0]) dbglog_file_write_line(e->extra.ptr);
    updated = 3;
}

void dbglog_view::set_enabled(u32 id, bool enabled)
{
    if (enabled && !items.data) items.data = std::make_unique<dbglog_entry[]>(MAX_DBGLOG_LINES);
    __atomic_store_n(&ids_enabled[id], static_cast<u32>(enabled), __ATOMIC_RELEASE);
}

void dbglog_view::add_printf(u32 id, u64 timecode, dbglog_severity severity, const char *format, ...) {
    if (!__atomic_load_n(&ids_enabled[id], __ATOMIC_ACQUIRE)) return;
    if (items.len >= MAX_DBGLOG_LINES) {
        // Move first entry forward
        items.first_entry = (items.first_entry + 1) % MAX_DBGLOG_LINES;
    }
    id_to_last_fires[id] = timecode;
    dbglog_entry *e = &items.data[items.next_entry];
    last_added = e;
    e->category_id = id;
    e->timecode = timecode;
    e->severity = severity;
    e->text.quickempty();
    e->extra.quickempty();
    e->file_written = false;

    items.next_entry = (items.next_entry + 1) % MAX_DBGLOG_LINES;

    if (items.len < MAX_DBGLOG_LINES) {
        items.len++;
    }

    va_list va;
    va_start(va, format);
    e->text.vsprintf(format, va);
    va_end(va);
    dbglog_file_write_line(e->text.ptr);
    e->file_written = true;
    updated = 3;
    if (id_break[id]) {
        char reason[500];
        snprintf(reason, sizeof(reason), "DBG BREAK FOR CAT: %s - %s!", id_to_category[id]->name, e->text.ptr);
        dbg_break(reason, timecode);
    }
}

void dbglog_view::render_to_buffer(char *output, u64 sz)
{
    u32 total_line = 0;
    u32 total_len = 0;
    char *ptr = output;
    *ptr = 0;
    u32 idx = items.first_entry;
    while (total_line<items.len) {
        dbglog_entry *item = &items.data[idx];
        idx = (idx + 1) % items.len;
        total_line++;
        if (!ids_enabled[item->category_id]) continue;

        if (total_len >= sz) {
            printf("\nERROR EXCEED VIEW RENDER BUFFER SIZE!");
            return;
        }
        u32 len = snprintf(ptr, sz - total_len, "\n%s", item->text.ptr);
        total_len += len;
        ptr += len;
    }
}

u32 dbglog_view::count_visible_lines()
{
    u32 n = 0;
    u32 idx = items.first_entry;
    for (u32 i = 0; i < items.len; i++) {
        dbglog_entry *e = &items.data[idx];
        if (ids_enabled[e->category_id]) n++;

        idx = (idx + 1) % items.len;
    }
    return n;
}

u32 dbglog_view::get_nth_visible(u32 n)
{
    u32 nth = 0;
    u32 idx = items.first_entry;
    for (u32 i = 0; i < items.len; i++) {
        dbglog_entry *e = &items.data[idx];
        if (ids_enabled[e->category_id]) {
            if (nth == n) return idx;
            nth++;
        }

        idx = (idx + 1) % items.len;
    }
    return 0;
}

u32 dbglog_view::get_next_visible(u32 start)
{
    u32 idx = (start + 1) % items.len;
    for (u32 i = 0; i < items.len; i++) {
        dbglog_entry *e = &items.data[idx];
        if (ids_enabled[e->category_id]) {
            return idx;
        }

        idx = (idx + 1) % items.len;
    }
    return start;
}
