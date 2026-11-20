#include "../emusyne-lib/src/component/cpu/x86/diagnostics/memory_timing.h"
#include <charconv>
#include <iostream>
#include <sstream>
#include <string>

using namespace X86::memory_timing;
static constexpr const char *help = R"(Usage: x86-memory-timing [--model p2|p3-katmai|p3-coppermine|all]
Reads versioned events on stdin; writes NDJSON frame counts and a final summary.
This is an uncalibrated diagnostic model, NOT a guest execution/timing engine.
Use --model all to compare all three models in one pass without storing the trace.

First non-comment line: memory-timing-v1
Then one event per line (numbers decimal or 0xHEX; booleans 0/1):
  access I|R|W linear physical size wb|uc ram|mmio pde pte global pde_type pte_type
    pde/pte are aligned physical paging-entry addresses, or both '-' for nonpaged.
    pde_type and pte_type are wb|uc. Each span must fit one translated 4-KiB page.
    Supply only executed demand accesses, NOT compile/hash/host-mapping accesses.
  ad physical_entry before after wb|uc
    One architectural 32-bit A/D update, including simultaneous A+D, exactly once.
  cr3 value pge
  invlpg linear
  cache writeback|discard
  port R|W port_number size
  frame increasing_frame_id
    Emits interval counters; does NOT flush caches or translations.
  end
    Required: missing 'end' means truncated input, not a successful profile.
Lines starting with '#' and blank lines are ignored. Extra fields are errors.

Example:
  memory-timing-v1
  cr3 0x1000 0
  access R 0x100000 0x400000 4 wb ram 0x1000 0x2000 0 wb wb
  frame 0
  end
)";

static u64 integer(const std::string &s, u64 maximum = UINT32_MAX) {
    const char *first = s.data(), *last = first + s.size();
    int base = 10;
    if (s.starts_with("0x")) { first += 2; base = 16; }
    u64 n{};
    auto [ptr, error] = std::from_chars(first, last, n, base);
    if (error != std::errc{} || ptr != last || n > maximum)
        throw std::invalid_argument("invalid integer: " + s);
    return n;
}

static memory_type type(const std::string &s) {
    if (s == "wb") return memory_type::write_back;
    if (s == "uc") return memory_type::uncacheable;
    throw std::invalid_argument("unsupported memory type: " + s);
}

static void fields(const std::vector<std::string> &v, std::size_t count) {
    if (v.size() != count) throw std::invalid_argument("wrong field count for " + v.front());
}

static void print_counts(const counters &c) {
    bool first = true; std::cout << "{";
    c.visit([&](const char *name, u64 value) {
        if (!first) std::cout << ",";
        first = false; std::cout << "\"" << name << "\":" << value;
    });
    std::cout << "}";
}

int main(int argc, char **argv) {
    std::size_t line_number{};
    try {
        std::vector<configuration> configs{configuration::pentium2()};
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << help; return 0;
        }
        if (argc != 1) {
            if (argc != 3 || std::string_view(argv[1]) != "--model")
                throw std::invalid_argument("expected --model MODEL or --help");
            const std::string_view name = argv[2];
            if (name == "p2") configs = {configuration::pentium2()};
            else if (name == "p3-katmai") configs = {configuration::katmai()};
            else if (name == "p3-coppermine") configs = {configuration::coppermine()};
            else if (name == "all") configs = {configuration::pentium2(),
                configuration::katmai(), configuration::coppermine()};
            else throw std::invalid_argument("unknown CPU model");
        }
        std::vector<model> models;
        for (const auto &config : configs) models.emplace_back(config);
        bool header = false, ended = false, have_frame = false;
        u64 last_frame{}, events{};
        for (std::string line; std::getline(std::cin, line);) {
            ++line_number;
            if (line.size() > 4096) throw std::invalid_argument("oversized event line");
            std::istringstream input(line);
            std::vector<std::string> v;
            for (std::string item; input >> item;) v.push_back(item);
            if (v.empty() || v.front().starts_with('#')) continue;
            if (ended) throw std::invalid_argument("event after end");
            if (!header) {
                if (v.size() != 1 || v.front() != "memory-timing-v1")
                    throw std::invalid_argument("missing memory-timing-v1 header");
                header = true;
                for (const auto &config : configs) std::cout << "{\"event\":\"configuration\",\"version\":1,\"model\":\""
                    << config.name << "\",\"calibrated_cycles\":false,\"replacement\":\"LRU\","
                    "\"l2_inclusive_assumption\":true,\"page_bytes\":4096,"
                    "\"physical_address_bits\":32,\"timing_feedback\":false,\"ad_events\":\"observed_only\","
                    "\"l1i_bytes\":" << config.l1i.entries * config.l1i.line_bytes
                    << ",\"l1d_bytes\":" << config.l1d.entries * config.l1d.line_bytes
                    << ",\"l2_bytes\":" << config.l2.entries * config.l2.line_bytes
                    << ",\"l2_ways\":" << config.l2.ways
                    << ",\"itlb_entries\":" << config.itlb.entries
                    << ",\"dtlb_entries\":" << config.dtlb.entries
                    << ",\"directory_entries\":" << config.directory_entries << "}\n";
                continue;
            }
            const auto &op = v[0];
            if (op == "access") {
                fields(v, 12); demand d;
                if (v[1] == "I") d.kind = access_kind::fetch;
                else if (v[1] == "R") d.kind = access_kind::load;
                else if (v[1] == "W") d.kind = access_kind::store;
                else throw std::invalid_argument("invalid access kind");
                d.linear = u32(integer(v[2])); d.physical = u32(integer(v[3]));
                d.size = u32(integer(v[4])); d.type = type(v[5]);
                if (v[6] != "ram" && v[6] != "mmio") throw std::invalid_argument("invalid region");
                d.mmio = v[6] == "mmio";
                d.paging = v[7] != "-";
                if (d.paging) {
                    d.pde_address = u32(integer(v[7])); d.pte_address = u32(integer(v[8]));
                } else if (v[8] != "-") throw std::invalid_argument("mixed paged/nonpaged metadata");
                d.global = integer(v[9], 1) != 0;
                d.pde_type = type(v[10]); d.pte_type = type(v[11]);
                for (auto &m : models) m.access(d);
            } else if (op == "ad") {
                fields(v, 5);
                for (auto &m : models) m.ad_update(u32(integer(v[1])), u32(integer(v[2])),
                    u32(integer(v[3])), type(v[4]));
            } else if (op == "cr3") {
                fields(v, 3);
                for (auto &m : models) m.reload_cr3(u32(integer(v[1])), integer(v[2], 1) != 0);
            } else if (op == "invlpg") {
                fields(v, 2); for (auto &m : models) m.invlpg(u32(integer(v[1])));
            } else if (op == "cache") {
                fields(v, 2);
                if (v[1] != "writeback" && v[1] != "discard") throw std::invalid_argument("invalid flush");
                for (auto &m : models) m.flush_caches(v[1] == "writeback");
            } else if (op == "port") {
                fields(v, 4);
                if (v[1] != "R" && v[1] != "W") throw std::invalid_argument("invalid port direction");
                for (auto &m : models) m.port(v[1] == "W", u32(integer(v[2])), u32(integer(v[3])));
            } else if (op == "frame") {
                fields(v, 2); const auto frame = integer(v[1], UINT64_MAX);
                if (have_frame && frame <= last_frame) throw std::invalid_argument("non-increasing frame");
                have_frame = true; last_frame = frame;
                for (auto &m : models) {
                    std::cout << "{\"event\":\"frame\",\"model\":\"" << m.config().name
                        << "\",\"frame\":" << frame << ",\"counts\":";
                    print_counts(m.frame()); std::cout << "}\n";
                }
            } else if (op == "end") {
                fields(v, 1); ended = true;
            } else throw std::invalid_argument("unknown event: " + op);
            ++events;
        }
        if (std::cin.bad() || !header || !ended) throw std::invalid_argument("incomplete input stream");
        for (const auto &m : models) {
            std::cout << "{\"event\":\"end\",\"model\":\"" << m.config().name
                << "\",\"complete\":true,\"events\":" << events << ",\"counts\":";
            print_counts(m.total()); std::cout << "}\n";
        }
        std::cout.flush();
        if (!std::cout) throw std::runtime_error("output write failed");
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "memory timing: line " << line_number << ": " << e.what() << "\n";
        return 1;
    }
}
