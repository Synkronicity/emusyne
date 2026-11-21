#pragma once
#include "memory_timing.h"
#include "memory_pressure.h"
#include <cstdio>
#include <cstdlib>
#include <charconv>
#include <string_view>

namespace X86::memory_timing {

struct observer {
    std::array<model, 3> models{model(configuration::pentium2()),
        model(configuration::katmai()), model(configuration::coppermine())};
    FILE *output{};
    u64 begin_frame{}, end_frame{UINT64_MAX}, current_frame{};
    u64 generation{1}, unsupported{}, faulted_scopes{}, instructions{}, raw_accesses{};
    u64 ad_outside_execution{}, lazy_walks{}, lazy_walks_pending{}, frame_rows{};
    u32 depth{};
    u32 fetch_pc{};
    bool fetch_unretired{};
    bool active{}, finished{};
    struct interval { u64 begin{}, end{}; };
    std::array<interval, 16> intervals{};
    unsigned interval_count{1}, interval_index{};
    struct port_site { u64 key{}, count{}; u32 cr3{}; };
    std::array<port_site, 32768> ports{};
    u64 port_overflow{}, frame_port_overflow{};

    void parse_intervals(std::string_view text) {
        interval_count = 0;
        while (!text.empty()) {
            interval v;
            auto number = [&](u64 &value, char delimiter) {
                const char *last = text.data() + text.size();
                auto result = std::from_chars(text.data(), last, value);
                if (result.ec != std::errc{} || (result.ptr != last && *result.ptr != delimiter))
                    throw std::invalid_argument("invalid memory timing intervals");
                const bool has_delimiter = result.ptr != last;
                text.remove_prefix(result.ptr - text.data() + has_delimiter);
                return has_delimiter;
            };
            if (!number(v.begin, ':')) throw std::invalid_argument("missing interval end");
            const bool more = number(v.end, ',');
            if (v.end <= v.begin || interval_count == intervals.size() ||
                (interval_count && v.begin < intervals[interval_count - 1].end) ||
                (more && text.empty())) throw std::invalid_argument("invalid memory timing intervals");
            intervals[interval_count++] = v;
        }
        if (!interval_count) throw std::invalid_argument("empty memory timing intervals");
        begin_frame = intervals[0].begin;
        end_frame = intervals[interval_count - 1].end;
    }

    explicit observer(const char *path, std::string_view capture_intervals = {}) {
        intervals[0] = {begin_frame, end_frame};
        if (!capture_intervals.empty()) parse_intervals(capture_intervals);
        output = std::fopen(path, "wx");
        if (!output) throw std::runtime_error("cannot create memory timing output");
        active = begin_frame == 0;
        std::fprintf(output, "{\"type\":\"configuration\",\"version\":2,"
            "\"producer\":\"ci-observer\",\"from_frame\":%llu,\"to_frame\":%llu,"
            "\"timing_feedback\":false,\"calibrated_cycles\":false,"
            "\"replacement\":\"true-lru-approximation\",\"l2_inclusive_assumed\":true,"
            "\"cold_at_interval_start\":true,\"cacheability\":\"PTE-PCD-and-RAM-classification\","
            "\"non_ram_includes_rom\":true,"
            "\"mtrr_pat_write_through_modelled\":false,\"dma_snoops_modelled\":false,"
            "\"speculation_modelled\":false,\"faulting_demands_modelled\":false,"
            "\"access_order\":\"completed-accesses-with-observed-AD-updates\","
            "\"port_site_capacity\":32768,\"port_pc_kind\":\"linear-instruction-entry\","
            "\"pressure_snapshots\":true,"
            "\"capture_intervals\":[",
            (unsigned long long)begin_frame, (unsigned long long)end_frame);
        for (unsigned i = 0; i < interval_count; ++i)
            std::fprintf(output, "%s[%llu,%llu]", i ? "," : "",
                (unsigned long long)intervals[i].begin, (unsigned long long)intervals[i].end);
        std::fputs("]}\n", output);
        std::fflush(output);
    }

    ~observer() {
        if (!finished) finish(false);
        if (output) std::fclose(output);
    }

    void access(const demand &d) { for (auto &m : models) m.access(d); }
    void pressure(const page_table_pressure &tables, const projection_pressure &host,
                  bool after_cr3, u64 frame) {
        std::fprintf(output, "{\"type\":\"pressure\",\"frame\":%llu,\"after_cr3\":%s,\"tables\":{",
            (unsigned long long)frame, after_cr3 ? "true" : "false");
        auto print_fields = [&](const auto &s) {
            bool first = true;
            s.visit([&](const char *key, u64 value) {
                std::fprintf(output, "%s\"%s\":%llu", first ? "" : ",", key, (unsigned long long)value);
                first = false;
            });
        };
        print_fields(tables);
        std::fputs("},\"projection\":{", output); print_fields(host);
        const auto c = models[0].total();
        std::fprintf(output, "},\"reference\":{\"fetches\":%llu,\"loads\":%llu,\"stores\":%llu,"
            "\"itlb_misses\":%llu,\"dtlb_misses\":%llu,\"cr3_reloads\":%llu}}\n",
            (unsigned long long)c.fetches, (unsigned long long)c.loads, (unsigned long long)c.stores,
            (unsigned long long)c.itlb_misses, (unsigned long long)c.dtlb_misses,
            (unsigned long long)c.cr3_reloads);
    }

    void port(bool write, u32 number, u32 width, u32 cr3) {
        for (auto &m : models) m.port(write, number, width);
        const u64 key = (u64(fetch_pc) << 24) | (u64(number) << 8) | (width << 1) | write;
        u64 hash = key ^ (u64(cr3) * 0x9e3779b97f4a7c15ull);
        hash ^= hash >> 33; hash *= 0xff51afd7ed558ccdull; hash ^= hash >> 33;
        for (unsigned probe = 0; probe < ports.size(); ++probe) {
            auto &site = ports[(hash + probe) & (ports.size() - 1)];
            if (!site.count || (site.key == key && site.cr3 == cr3)) {
                site.key = key; site.cr3 = cr3; ++site.count;
                return;
            }
        }
        ++port_overflow; ++frame_port_overflow;
    }

    void print_ports(u64 frame) {
        for (const auto &site : ports) if (site.count)
            std::fprintf(output, "{\"type\":\"port_site\",\"frame\":%llu,\"linear_pc\":%u,"
                "\"cr3\":%u,\"port\":%u,\"width\":%u,\"write\":%s,\"count\":%llu}\n",
                (unsigned long long)frame, u32(site.key >> 24), site.cr3,
                u32((site.key >> 8) & 65535), u32((site.key >> 1) & 7),
                site.key & 1 ? "true" : "false", (unsigned long long)site.count);
        if (frame_port_overflow)
            std::fprintf(output, "{\"type\":\"port_overflow\",\"frame\":%llu,\"count\":%llu}\n",
                (unsigned long long)frame, (unsigned long long)frame_port_overflow);
        ports.fill({}); frame_port_overflow = 0;
    }

    void fault() {
        if (active && depth) ++faulted_scopes;
        depth = 0;
        fetch_unretired = false;
        ++generation;
    }

    void print(const char *kind, const model &m, const counters &c, u64 frame, u64 cycles) {
        std::fprintf(output, "{\"type\":\"%s\",\"model\":\"%.*s\",\"frame\":%llu,"
            "\"guest_cycles\":%llu,\"counts\":{", kind, (int)m.config().name.size(),
            m.config().name.data(), (unsigned long long)frame, (unsigned long long)cycles);
        bool first = true;
        c.visit([&](const char *name, u64 value) {
            std::fprintf(output, "%s\"%s\":%llu", first ? "" : ",", name,
                (unsigned long long)value);
            first = false;
        });
        std::fputs("}}\n", output);
    }

    void frame(u64 frame, u64 cycles) {
        if (finished) return;
        if (active) {
            for (auto &m : models) print("frame", m, m.frame(), frame, cycles);
            print_ports(frame);
            ++frame_rows;
            std::fflush(output);
        }
        current_frame = frame;
        if (frame >= end_frame) { finish(true); active = false; return; }
        while (frame >= intervals[interval_index].end) ++interval_index;
        const bool next_active = frame >= intervals[interval_index].begin;
        if (next_active && !active) {
            for (auto &m : models) m.cold_capture_start();
            depth = 0; ++generation; fetch_unretired = false;
        }
        active = next_active;
    }

    void finish(bool interval_complete) {
        if (finished) return;
        finished = true;
        for (auto &m : models) print("total", m, m.total(), current_frame, 0);
        std::fprintf(output, "{\"type\":\"coverage\",\"interval_complete\":%s,"
            "\"unsupported_descriptions\":%llu,\"faulted_scopes\":%llu,"
            "\"instruction_entries\":%llu,\"raw_accesses\":%llu,"
            "\"ad_outside_execution\":%llu,\"lazy_walks\":%llu,\"frames\":%llu,"
            "\"port_site_overflow\":%llu}\n",
            interval_complete ? "true" : "false", (unsigned long long)unsupported,
            (unsigned long long)faulted_scopes, (unsigned long long)instructions,
            (unsigned long long)raw_accesses, (unsigned long long)ad_outside_execution,
            (unsigned long long)lazy_walks, (unsigned long long)frame_rows,
            (unsigned long long)port_overflow);
        std::fflush(output);
    }
};
} // namespace X86::memory_timing
