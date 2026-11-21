#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace X86::memory_timing {

using u32 = std::uint32_t;
using u64 = std::uint64_t;
enum class access_kind { fetch, load, store };
enum class memory_type { write_back, uncacheable };

struct geometry { u32 entries, ways, line_bytes; };
struct configuration {
    std::string_view name;
    geometry l1i{512, 4, 32}, l1d{512, 4, 32}, l2{16384, 4, 32};
    geometry itlb{32, 4, 1}, dtlb{64, 4, 1};
    u32 directory_entries{2};
    static configuration pentium2() { return {"p2"}; }
    static configuration katmai() { return {"p3-katmai"}; }
    static configuration coppermine() {
        configuration c{"p3-coppermine"}; c.l2 = {8192, 8, 32}; return c;
    }
};

class cache {
public:
    struct line {
        u64 number{}, age{};
        bool valid{}, dirty{}, global{};
    };
private:
    geometry g;
    std::vector<line> lines;
    u64 clock{};
    u32 start(u64 number) const { return u32(number % (g.entries / g.ways)) * g.ways; }
public:
    explicit cache(geometry shape) : g(shape) {
        if (!g.entries || !g.ways || g.entries % g.ways || !g.line_bytes ||
            (g.line_bytes & (g.line_bytes - 1)))
            throw std::invalid_argument("invalid cache geometry");
        lines.resize(g.entries);
    }

    line *find(u64 address, bool touch = true) {
        const auto number = address / g.line_bytes;
        for (u32 i = start(number); i < start(number) + g.ways; ++i) {
            auto &l = lines[i];
            if (l.valid && l.number == number) {
                if (touch) l.age = ++clock;
                return &l;
            }
        }
        return nullptr;
    }

    line insert(u64 address, bool dirty = false, bool global = false) {
        if (auto *l = find(address)) { l->dirty |= dirty; l->global = global; return {}; }
        const auto number = address / g.line_bytes;
        auto *victim = &lines[start(number)];
        for (u32 i = start(number); i < start(number) + g.ways; ++i) {
            auto &l = lines[i];
            if (!l.valid) { victim = &l; break; }
            if (l.age < victim->age) victim = &l;
        }
        const line old = *victim;
        *victim = {number, ++clock, true, dirty, global};
        return old;
    }

    line erase(u64 address) {
        if (auto *l = find(address, false)) { auto old = *l; *l = {}; return old; }
        return {};
    }

    void clear(bool preserve_global = false) {
        for (auto &l : lines) if (!preserve_global || !l.global) l = {};
    }

    template<class F> void for_each(F f) {
        for (auto &l : lines) if (l.valid) f(l);
    }

    u32 line_bytes() const { return g.line_bytes; }
};

#define X86_MEMORY_TIMING_COUNTERS(X) \
    X(fetches) X(loads) X(stores) X(demand_bytes) \
    X(itlb_lookups) X(itlb_misses) X(dtlb_lookups) X(dtlb_misses) \
    X(page_walks) X(directory_cache_hits) X(directory_reads) X(table_reads) \
    X(observed_ad_updates) X(observed_a_sets) X(observed_d_sets) \
    X(l1i_lookups) X(l1i_misses) X(l1d_lookups) X(l1d_misses) \
    X(walker_l1_lookups) X(walker_l1_misses) X(ad_l1_lookups) X(ad_l1_misses) \
    X(l2_lookups) X(l2_misses) X(walker_l2_lookups) X(walker_l2_misses) \
    X(memory_line_reads) X(memory_line_writebacks) X(l1_writebacks) \
    X(inclusion_invalidations) X(uncacheable_accesses) X(uncacheable_bytes) \
    X(mmio_reads) X(mmio_writes) X(mmio_bytes) X(port_reads) X(port_writes) \
    X(cr3_reloads) X(invlpgs) X(cache_flushes) X(other_tlb_flushes)

struct counters {
#define X86_MT_FIELD(n) u64 n{};
    X86_MEMORY_TIMING_COUNTERS(X86_MT_FIELD)
#undef X86_MT_FIELD
    counters operator-(const counters &b) const {
        counters c;
#define X86_MT_SUB(n) c.n=n-b.n;
        X86_MEMORY_TIMING_COUNTERS(X86_MT_SUB)
#undef X86_MT_SUB
        return c;
    }

    template<class F> void visit(F f) const {
#define X86_MT_VISIT(n) f(#n,n);
        X86_MEMORY_TIMING_COUNTERS(X86_MT_VISIT)
#undef X86_MT_VISIT
    }
};
#undef X86_MEMORY_TIMING_COUNTERS

struct demand {
    access_kind kind{access_kind::load};
    u32 linear{}, physical{}, size{1};
    bool paging{}, global{}, mmio{};
    memory_type type{memory_type::write_back};
    u32 pde_address{}, pte_address{};
    memory_type pde_type{memory_type::write_back}, pte_type{memory_type::write_back};
};

class model {
    enum class source { instruction, data, walker, ad_update };
    configuration cfg;
    cache l1i, l1d, l2, itlb, dtlb, directory;
    counters count{}, previous{};
    u32 cr3{};
    bool pge{};

    void evict_l2(cache::line old) {
        if (!old.valid) return;
        const u64 address = old.number * l2.line_bytes();
        const auto i = l1i.erase(address), d = l1d.erase(address);
        count.inclusion_invalidations += u64(i.valid) + u64(d.valid);
        if (old.dirty || d.dirty) ++count.memory_line_writebacks;
    }

    void access_l2(u64 address, bool writeback, source origin) {
        ++count.l2_lookups;
        if (origin == source::walker) ++count.walker_l2_lookups;
        if (auto *l = l2.find(address)) { l->dirty |= writeback; return; }
        ++count.l2_misses;
        if (origin == source::walker) ++count.walker_l2_misses;
        if (!writeback) ++count.memory_line_reads;
        evict_l2(l2.insert(address, writeback));
    }

    void access_line(u64 address, bool write, source origin) {
        const bool instruction = origin == source::instruction;
        auto &l1 = instruction ? l1i : l1d;
        if (instruction) ++count.l1i_lookups; else ++count.l1d_lookups;
        if (origin == source::walker) ++count.walker_l1_lookups;
        if (origin == source::ad_update) ++count.ad_l1_lookups;
        if (auto *l = l1.find(address)) { l->dirty |= write; return; }
        if (instruction) ++count.l1i_misses; else ++count.l1d_misses;
        if (origin == source::walker) ++count.walker_l1_misses;
        if (origin == source::ad_update) ++count.ad_l1_misses;
        access_l2(address, false, origin);
        const auto old = l1.insert(address, write);
        if (old.valid && old.dirty) {
            ++count.l1_writebacks;
            access_l2(old.number * l1.line_bytes(), true, source::data);
        }
    }

    void physical_access(u32 address, u32 size, bool write, source origin, memory_type type) {
        if (type == memory_type::uncacheable) {
            ++count.uncacheable_accesses; count.uncacheable_bytes += size; return;
        }
        const auto bytes = l1d.line_bytes();
        const u64 last = u64(address) + size - 1;
        for (u64 line = u64(address) / bytes * bytes; line <= last; line += bytes)
            access_line(line, write, origin);
    }

    void translation(const demand &d) {
        if (!d.paging) return;
        auto &tlb = d.kind == access_kind::fetch ? itlb : dtlb;
        if (d.kind == access_kind::fetch) ++count.itlb_lookups; else ++count.dtlb_lookups;
        if (tlb.find(d.linear >> 12)) return;
        if (d.kind == access_kind::fetch) ++count.itlb_misses; else ++count.dtlb_misses;
        ++count.page_walks;
        if (directory.find(d.pde_address)) ++count.directory_cache_hits;
        else {
            ++count.directory_reads;
            physical_access(d.pde_address, 4, false, source::walker, d.pde_type);
            directory.insert(d.pde_address);
        }
        ++count.table_reads;
        physical_access(d.pte_address, 4, false, source::walker, d.pte_type);
        tlb.insert(d.linear >> 12, false, pge && d.global);
    }
public:
    explicit model(configuration config = configuration::pentium2()) : cfg(config),
        l1i(cfg.l1i), l1d(cfg.l1d), l2(cfg.l2), itlb(cfg.itlb), dtlb(cfg.dtlb),
        directory({cfg.directory_entries, cfg.directory_entries, 1}) {
        if (cfg.l1i.line_bytes != cfg.l1d.line_bytes || cfg.l1d.line_bytes != cfg.l2.line_bytes)
            throw std::invalid_argument("mixed cache-line sizes are not supported");
    }

    const configuration &config() const { return cfg; }
    const counters &total() const { return count; }
    counters frame() { auto delta = count - previous; previous = count; return delta; }

    void access(const demand &d) {
        if (!d.size || d.size > 4096 || (d.linear & 4095) + d.size > 4096 ||
            (d.physical & 4095) + d.size > 4096 || (d.linear & 4095) != (d.physical & 4095))
            throw std::invalid_argument("demand must be one translated 4-KiB-page span");
        if (d.paging && ((d.pde_address | d.pte_address) & 3))
            throw std::invalid_argument("unaligned paging-entry address");
        if (d.mmio && (d.kind == access_kind::fetch || d.type != memory_type::uncacheable))
            throw std::invalid_argument("MMIO must be an uncacheable data transaction");
        if (d.kind == access_kind::fetch) ++count.fetches;
        else if (d.kind == access_kind::load) ++count.loads;
        else ++count.stores;
        count.demand_bytes += d.size;
        translation(d);
        if (d.mmio) {
            if (d.kind == access_kind::store) ++count.mmio_writes; else ++count.mmio_reads;
            count.mmio_bytes += d.size;
        }
        physical_access(d.physical, d.size, d.kind == access_kind::store,
            d.kind == access_kind::fetch ? source::instruction : source::data, d.type);
    }

    void ad_update(u32 physical, u32 before, u32 after,
                   memory_type type = memory_type::write_back) {
        const u32 changed = before ^ after;
        if ((physical & 3) || !changed || (changed & ~0x60u) || (before & changed))
            throw std::invalid_argument("A/D event must only set A and/or D in one entry");
        ++count.observed_ad_updates;
        count.observed_a_sets += (changed & 0x20) != 0;
        count.observed_d_sets += (changed & 0x40) != 0;
        physical_access(physical, 4, true, source::ad_update, type);
    }

    void port(bool write, u32 port_number, u32 size) {
        if (port_number > 65535 || (size != 1 && size != 2 && size != 4))
            throw std::invalid_argument("invalid port transaction");
        if (write) ++count.port_writes; else ++count.port_reads;
    }

    void reload_cr3(u32 value, bool global_enabled) {
        ++count.cr3_reloads;
        // A PGE change flushes everything; same-value CR3 reload is still a flush.
        const bool keep = pge && global_enabled;
        itlb.clear(keep); dtlb.clear(keep); directory.clear();
        cr3 = value; pge = global_enabled;
    }

    u32 current_cr3() const { return cr3; }
    void cold_capture_start() {
        l1i.clear(); l1d.clear(); l2.clear();
        itlb.clear(); dtlb.clear(); directory.clear();
    }

    void flush_translations() {
        ++count.other_tlb_flushes;
        itlb.clear(); dtlb.clear(); directory.clear();
    }

    void invlpg(u32 linear) {
        ++count.invlpgs;
        itlb.erase(linear >> 12); dtlb.erase(linear >> 12); directory.clear();
    }

    void flush_caches(bool writeback) {
        ++count.cache_flushes;
        if (writeback) {
            l1d.for_each([&](auto &l) {
                if (l.dirty) {
                    auto *lower = l2.find(l.number * l1d.line_bytes(), false);
                    if (!lower) throw std::logic_error("inclusive cache invariant violated");
                    lower->dirty = true;
                }
            });
            l2.for_each([&](auto &l) { count.memory_line_writebacks += l.dirty; });
        }
        l1i.clear(); l1d.clear(); l2.clear();
    }
};

} // namespace X86::memory_timing
