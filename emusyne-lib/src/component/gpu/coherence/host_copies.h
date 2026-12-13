#pragma once
#include "helpers/int.h"
#include "source_check.h"
#include <algorithm>
#include <cstddef>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace coherence {
struct host_copy {
    bool stored{};
    u64 stored_hash{}, stored_base{}, stored_length{};
    u64 stored_stamp{};
    u32 pending{};
    u64 serial{};
    u64 last_job{};
    // Memory found not to hold the stored image: the write log's stamp from before that look, and the image it was
    // looked for. Nothing written there since, it still does not, and is not hashed again.
    u64 differs_stamp{}, differs_hash{}, differs_base{}, differs_length{};
    bool holds(const u8 *memory, u64 memory_size, const char *what) {
        if (!stored || !stored_length) return false;
        if (differs_stamp && differs_hash == stored_hash && differs_base == stored_base && differs_length == stored_length &&
            source_check::logged_still_differs(memory, memory_size, stored_base, stored_length, differs_stamp, stored_hash, what))
            return false;
        u64 differs = 0;
        if (source_check::unchanged(memory, memory_size, stored_base, stored_length, stored_stamp, stored_hash, what, &differs)) {
            differs_stamp = 0;
            return true;
        }
        differs_stamp = differs;
        differs_hash = stored_hash;
        differs_base = stored_base;
        differs_length = stored_length;
        return false;
    }
};

template<typename Key, typename Record, typename Hash, typename Stores>
struct host_copies {
    std::unordered_map<Key, Record, Hash> records;
    Record &operator[](const Key &key) { return records[key]; }
    auto find(const Key &key) { return records.find(key); }
    auto find(const Key &key) const { return records.find(key); }
    auto begin() { return records.begin(); }
    auto end() { return records.end(); }
    auto begin() const { return records.begin(); }
    auto end() const { return records.end(); }
    u64 serial{};
    void mark_drawn(Record &record) { record.serial = ++serial; }

    struct batch {
        u64 job{};
        std::vector<Key> keys;
        std::vector<std::pair<u32, u32>> ranges;
        Stores stores;
    };
    std::deque<batch> pending;
    template<typename SpanOf>
    static auto one_span(SpanOf &span_of) {
        return [&span_of](const Key &key, auto add) {
            const auto span = span_of(key);
            add(u64(span.first), u64(span.second));
        };
    }

    void hand_over(batch &&handed, bool merged) {
        for (const Key &key : handed.keys) records[key].last_job = handed.job;
        if (merged && !pending.empty()) {
            batch &all = pending.back();
            all.job = handed.job;
            for (const Key &key : handed.keys)
                if (std::find(all.keys.begin(), all.keys.end(), key) == all.keys.end()) all.keys.push_back(key);
            for (const auto &range : handed.ranges)
                if (std::find(all.ranges.begin(), all.ranges.end(), range) == all.ranges.end()) all.ranges.push_back(range);
        } else {
            pending.push_back(std::move(handed));
        }
    }

    [[nodiscard]] size_t last_over(u32 begin, u32 end) const {
        size_t last = pending.size();
        for (size_t i = 0; i < pending.size(); ++i)
            for (const auto &[from, to] : pending[i].ranges)
                if (begin < to && end > from) last = i;
        return last;
    }

    template<typename SpanOf>
    std::vector<Key> closure(u32 begin, u32 end, SpanOf span_of) {
        return closure_of_spans(begin, end, one_span(span_of));
    }

    template<typename SpansOf>
    std::vector<Key> closure_of_spans(u32 begin, u32 end, SpansOf spans_of) {
        const batch &all = pending.back();
        std::vector<Key> order;
        std::vector<std::pair<u64, u64>> spans{{begin, end}};
        for (bool grew = true; grew;) {
            grew = false;
            for (const Key &key : all.keys) {
                if (std::find(order.begin(), order.end(), key) != order.end()) continue;
                bool meets = false;
                spans_of(key, [&](u64 from, u64 to) {
                    meets = meets || std::any_of(spans.begin(), spans.end(),
                                                 [&](const auto &s) { return from < s.second && to > s.first; });
                });
                if (!meets) continue;
                order.push_back(key);
                spans_of(key, [&](u64 from, u64 to) { spans.emplace_back(from, to); });
                grew = true;
            }
        }
        if (order.empty()) return order;
        std::sort(order.begin(), order.end(), [&](const Key &a, const Key &b) { return records[a].serial < records[b].serial; });
        return order;
    }

    template<typename Leaves, typename SpanOf>
    void leave(Leaves leaves, SpanOf span_of, u64 memory_size) {
        leave_spans(leaves, one_span(span_of), memory_size);
    }

    template<typename Leaves, typename SpansOf>
    void leave_spans(Leaves leaves, SpansOf spans_of, u64 memory_size) {
        batch &all = pending.back();
        std::erase_if(all.keys, leaves);
        all.ranges.clear();
        for (const Key &key : all.keys)
            spans_of(key, [&](u64 from, u64 to) {
                if (to > from && to <= memory_size) all.ranges.push_back({static_cast<u32>(from), static_cast<u32>(to)});
            });
        if (all.keys.empty()) pending.clear();
    }

    void pending_memory(u64 memory_size, std::vector<u64> &pages, std::vector<std::pair<u32, u32>> &ranges, u32 &begin,
                        u32 &end) const {
        u32 first = 0xffffffffu, last = 0;
        pages.assign(static_cast<size_t>((memory_size + (static_cast<u64>(64) << 12) - 1) >> 18), 0);
        ranges.clear();
        for (const auto &batch : pending)
            for (const auto &[from, to] : batch.ranges) {
                first = std::min(first, from);
                last = std::max(last, to);
                if (to <= from) continue;
                ranges.emplace_back(from, to);
                const u64 final_page = std::min<u64>((u64(to) - 1) >> 12, static_cast<u64>(pages.size()) * 64 - 1);
                for (u64 page = from >> 12; page <= final_page; ++page) pages[page >> 6] |= static_cast<u64>(1) << (page & 63);
            }
        std::sort(ranges.begin(), ranges.end());
        size_t joined = 0;
        for (const auto &range : ranges) {
            if (joined && range.first <= ranges[joined - 1].second)
                ranges[joined - 1].second = std::max(ranges[joined - 1].second, range.second);
            else ranges[joined++] = range;
        }
        ranges.resize(joined);
        begin = last ? first : 0;
        end = last;
    }
};

template<typename Key, typename Hash, typename Stores>
struct early_stores {
    std::unordered_set<Key, Hash> read_back;
    static constexpr u64 read_back_bytes = 64 * 1024;
    void read(const Key &key, u64 bytes) {
        if (bytes <= read_back_bytes) read_back.insert(key);
    }
    struct entry {
        u64 job{};
        Stores stores;
    };
    std::deque<entry> ring;
    static constexpr size_t count = 64;
    void add(u64 job, Stores stores) {
        ring.push_back({job, std::move(stores)});
        if (ring.size() > count) ring.pop_front();
    }

    [[nodiscard]] const entry *of(u64 job) const {
        for (const auto &e : ring)
            if (e.job == job) return &e;
        return nullptr;
    }
};
}
