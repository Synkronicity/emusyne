#ifndef EMUSYNE_X86_REGION_H
#define EMUSYNE_X86_REGION_H

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "helpers/test_env.h"

namespace X86::region {

// Every wait a compiler finds, and every loop around a call the follower turns down, once per site, at compile time, on
// stderr; a script compares the sorted lines of two builds, so the wording stays. kind: loop (one block), cycle (two
// blocks), chain, lap (a CFG unit's own), call (around a call, decode/wait_calls.inc). A reason marks one turned down.
// The cycles of each lap a wait around a call may take (decode/wait_calls.inc), cheapest first, up to four; a lap of
// any of them is one of its pure paths. None: all 0.
using wait_costs = std::array<uint32_t, 4>;
// The sites told so far. Their nodes are made on a machine's compile threads, so the core forgets them when it goes
// (forget_wait_sites): kept, a few in each heap segment those threads left would keep it from the next machine.
struct wait_sites_told {
    std::mutex lock;
    std::set<std::tuple<std::string, uint32_t, uint32_t, std::string>> seen;
};
inline wait_sites_told &wait_sites() {
    static wait_sites_told told;
    return told;
}
inline void forget_wait_sites() {
    decltype(wait_sites_told::seen) gone;
    wait_sites_told &told = wait_sites();
    const std::lock_guard held(told.lock);
    gone.swap(told.seen);
}
inline void note_wait_site(const char *kind, uint32_t head, uint32_t close, uint64_t cost, uint32_t calls,
                           const char *tier, const char *reason = nullptr, const wait_costs *costs = nullptr) {
    // A development note: test builds print it when X86_WAIT_LOG is set. Released builds never do, since a busy
    // game finds new sites for as long as it compiles code and each line costs a console write.
    static const bool wanted = test_env("X86_WAIT_LOG") != nullptr;
    if (!wanted) return;
    wait_sites_told &told = wait_sites();
    const std::lock_guard held(told.lock);
    if (!told.seen.emplace(reason ? std::string(kind) + "-rejected" : kind, head, close, tier).second) return;
    if (reason)
        std::fprintf(stderr, "[x86-wait] %s-rejected head=%08x close=%08x reason=%s tier=%s\n", kind, head, close,
                     reason, tier);
    else if (costs && (*costs)[1]) {
        std::string all = std::to_string((*costs)[0]);
        for (size_t n = 1; n < costs->size() && (*costs)[n]; ++n) all += "/" + std::to_string((*costs)[n]);
        std::fprintf(stderr, "[x86-wait] %s head=%08x close=%08x laps-cost=%llu calls=%u tier=%s costs=%s\n", kind, head,
                     close, static_cast<unsigned long long>(cost), calls, tier, all.c_str());
    } else
        std::fprintf(stderr, "[x86-wait] %s head=%08x close=%08x laps-cost=%llu calls=%u tier=%s\n", kind, head, close,
                     static_cast<unsigned long long>(cost), calls, tier);
}

struct snapshot_page {
    uint32_t linear{}, physical{};
    std::array<uint8_t, 4096> bytes{};
};
class snapshot {
    std::span<const snapshot_page> pages_;
public:
    explicit snapshot(std::span<const snapshot_page> pages) : pages_(pages) {}
    [[nodiscard]] bool valid() const {
        if (pages_.empty() || pages_.size() > 2) return false;
        for (size_t i = 0; i < pages_.size(); ++i) {
            if ((pages_[i].linear | pages_[i].physical) & 4095u) return false;
            for (size_t j = 0; j < i; ++j)
                if (pages_[i].linear == pages_[j].linear) return false;
        }
        return true;
    }

    [[nodiscard]] bool read(uint32_t linear, uint8_t &value, uint32_t &physical) const {
        for (const auto &page : pages_) {
            if ((linear & ~4095u) != page.linear) continue;
            value = page.bytes[linear & 4095u];
            physical = page.physical | (linear & 4095u);
            return true;
        }
        return false;
    }
};

inline constexpr uint32_t no_index = std::numeric_limits<uint32_t>::max();
enum class flow : uint8_t { next, conditional, jump, exit };
enum class stop : uint8_t {
    none, outside_policy, instruction_limit, block_limit, unavailable, overlap, invalid_decode
};
struct instruction {
    uint32_t pc{};
    uint32_t target{};
    uint16_t cycles{};
    uint8_t length{};
    flow kind{flow::next};
};
struct edge {
    uint32_t pc{};
    uint32_t node{no_index};
    stop reason{stop::none};
};
struct node {
    instruction insn;
    std::array<edge, 2> successors{};
    uint32_t block{no_index};
    uint8_t successor_count{};
};
struct block_edge {
    uint32_t pc{};
    uint32_t block{no_index};
    stop reason{stop::none};
    bool checkpoint{};
    uint8_t park{}, lap{};
    // Closes a loop around a call that waits: the cycles of its laps, and the mark of the edge (decode/wait_calls.inc).
    wait_costs wait_cost{};
    uint32_t wait_mark{};
};
struct basic_block {
    uint32_t pc{};
    std::vector<uint32_t> nodes;
    std::vector<block_edge> successors;
    uint32_t raw_cycles{};
    // Its last instruction is a call that closes such a loop, as an edge does: its laps' cycles and mark.
    wait_costs wait_cost{};
    uint32_t wait_mark{};
};
struct source_span { uint32_t pc{}, length{}; };
struct graph {
    std::vector<node> nodes;
    std::vector<basic_block> blocks;
    std::vector<source_span> spans;
    stop entry_failure{stop::none};
    std::vector<std::vector<uint32_t>> wait_laps;
};
struct limits {
    uint32_t instructions{256}, blocks{8};
    uint32_t cycles{std::numeric_limits<uint32_t>::max()};
};

template<class Decode, class Admit>
graph build(uint32_t entry, limits budget, Decode &&decode, Admit &&admit, uint16_t cycle_ticks = 1) {
    graph out;
    std::map<uint32_t, uint32_t> decoded;
    std::map<uint32_t, stop> failures;
    std::set<uint32_t> leaders;
    std::set<uint32_t> cycle_leaders;
    std::deque<uint32_t> work;
    auto inside_instruction = [&](uint32_t pc) {
        auto it = decoded.upper_bound(pc);
        if (it == decoded.begin()) return false;
        --it;
        return it->first != pc && static_cast<uint64_t>(it->first) + out.nodes[it->second].insn.length > pc;
    };
    auto schedule = [&](uint32_t pc) {
        if (!admit(pc)) return stop::outside_policy;
        if (inside_instruction(pc)) return stop::overlap;
        if (leaders.contains(pc)) return stop::none;
        if (leaders.size() >= budget.blocks) return stop::block_limit;
        leaders.insert(pc);
        work.push_back(pc);
        return stop::none;
    };
    out.entry_failure = schedule(entry);
    if (out.entry_failure != stop::none) return out;
    while (!work.empty()) {
        uint32_t pc = work.front();
        work.pop_front();
        uint64_t linear_cycles = 0;
        uint32_t linear_instructions = 0;
        for (;;) {
            if (decoded.contains(pc)) break;
            stop why = stop::none;
            if (!admit(pc)) why = stop::outside_policy;
            else if (inside_instruction(pc)) why = stop::overlap;
            else if (out.nodes.size() >= budget.instructions) why = stop::instruction_limit;
            if (why != stop::none) { failures[pc] = why; break; }
            std::optional<instruction> insn = decode(pc);
            if (!insn) { failures[pc] = stop::unavailable; break; }
            const uint64_t end = static_cast<uint64_t>(pc) + insn->length;
            if (insn->pc != pc || !insn->length || insn->length > 15 || end > (uint64_t{1} << 32)) {
                failures[pc] = stop::invalid_decode;
                break;
            }
            auto following = decoded.lower_bound(pc);
            if (following != decoded.end() && following->first < end) {
                failures[pc] = stop::overlap;
                break;
            }
            if (linear_instructions && linear_cycles + insn->cycles > budget.cycles) {
                const stop reason = schedule(pc);
                if (reason != stop::none) failures[pc] = reason;
                else cycle_leaders.insert(pc);
                break;
            }
            const uint32_t index = static_cast<uint32_t>(out.nodes.size());
            decoded.emplace(pc, index);
            out.nodes.push_back(node{.insn = *insn});
            linear_cycles += insn->cycles;
            ++linear_instructions;
            node &n = out.nodes.back();
            const uint32_t next = static_cast<uint32_t>(end);
            switch (insn->kind) {
                case flow::next: n.successors[0].pc = next; n.successor_count = 1; break;
                case flow::conditional:
                    n.successors[0].pc = next;
                    n.successors[1].pc = insn->target;
                    n.successor_count = 2;
                    break;
                case flow::jump: n.successors[0].pc = insn->target; n.successor_count = 1; break;
                case flow::exit: break;
            }
            if (insn->kind != flow::next) {
                for (uint8_t i = 0; i < n.successor_count; ++i)
                    n.successors[i].reason = schedule(n.successors[i].pc);
                break;
            }
            if (decoded.contains(next) || next <= pc) {
                n.successors[0].reason = schedule(next);
                break;
            }
            if (leaders.contains(next)) break;
            pc = next;
        }
    }
    if (!decoded.contains(entry)) {
        out.entry_failure = failures.at(entry);
        return out;
    }
    for (node &n : out.nodes) {
        for (uint8_t i = 0; i < n.successor_count; ++i) {
            edge &e = n.successors[i];
            if (e.reason != stop::none) continue;
            if (auto it = decoded.find(e.pc); it != decoded.end()) e.node = it->second;
            else if (auto failure = failures.find(e.pc); failure != failures.end()) e.reason = failure->second;
            else e.reason = stop::unavailable;
        }
    }
    std::vector<uint32_t> ordered_leaders{entry};
    for (uint32_t pc : leaders)
        if (pc != entry && decoded.contains(pc)) ordered_leaders.push_back(pc);
    for (uint32_t pc : ordered_leaders) {
        basic_block b{.pc = pc};
        uint32_t index = decoded.at(pc);
        for (;;) {
            node &n = out.nodes[index];
            n.block = static_cast<uint32_t>(out.blocks.size());
            b.nodes.push_back(index);
            b.raw_cycles += n.insn.cycles;
            if (n.insn.kind != flow::next || n.successors[0].node == no_index ||
                leaders.contains(n.successors[0].pc)) break;
            index = n.successors[0].node;
        }
        if (!b.raw_cycles) {
            out.nodes[b.nodes.back()].insn.cycles = cycle_ticks;
            b.raw_cycles = cycle_ticks;
        }
        out.blocks.push_back(std::move(b));
    }
    for (basic_block &b : out.blocks) {
        const node &last = out.nodes[b.nodes.back()];
        for (uint8_t i = 0; i < last.successor_count; ++i) {
            const edge &e = last.successors[i];
            const uint32_t target = e.node == no_index ? no_index : out.nodes[e.node].block;
            b.successors.push_back({e.pc, target, e.reason,
                                    target == no_index || e.pc <= last.insn.pc ||
                                        cycle_leaders.contains(e.pc)});
        }
    }
    std::map<uint32_t, uint32_t> ordered_blocks;
    std::vector<uint64_t> distance;
    for (uint32_t b = 0; b < out.blocks.size(); ++b) {
        ordered_blocks.emplace(out.blocks[b].pc, b);
        distance.push_back(out.blocks[b].raw_cycles);
    }
    for (const auto &[pc, b] : ordered_blocks) {
        for (auto &e : out.blocks[b].successors) {
            if (e.block == no_index || e.checkpoint) continue;
            const uint64_t path = distance[b] + out.blocks[e.block].raw_cycles;
            if (path > budget.cycles) e.checkpoint = true;
            else distance[e.block] = std::max(distance[e.block], path);
        }
    }
    for (const auto &[pc, index] : decoded) {
        const uint32_t length = out.nodes[index].insn.length;
        if (!out.spans.empty() && static_cast<uint64_t>(out.spans.back().pc) + out.spans.back().length == pc)
            out.spans.back().length += length;
        else out.spans.push_back({pc, length});
    }
    return out;
}

} // namespace X86::region
#endif
