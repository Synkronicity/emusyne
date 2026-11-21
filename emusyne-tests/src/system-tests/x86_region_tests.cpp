#include "component/cpu/x86/x86_region.h"
#include "component/cpu/x86/diagnostics/cfg_compile.h"
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <thread>

using namespace X86::region;
static uint64_t checks{}, failures{};
#define CHECK(x) do { ++checks; if (!(x)) { if (failures++ < 20) \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (false)
using program = std::map<uint32_t, instruction>;
static instruction ins(uint32_t pc, flow kind = flow::next, uint32_t target = 0,
                       uint8_t length = 2, uint16_t cycles = 1) {
    return {pc, target, cycles, length, kind};
}

static graph plan(const program &p, uint32_t entry, limits budget = {},
                  uint32_t low = 0, uint32_t high = UINT32_MAX,
                  std::set<uint32_t> *reads = nullptr, uint16_t cycle_ticks = 1) {
    return build(entry, budget, [&](uint32_t pc) -> std::optional<instruction> {
        if (reads) reads->insert(pc);
        const auto it = p.find(pc);
        return it == p.end() ? std::nullopt : std::optional{it->second};
    }, [&](uint32_t pc) { return pc >= low && pc <= high; }, cycle_ticks);
}

static const basic_block &at(const graph &g, uint32_t pc) {
    const auto it = std::find_if(g.blocks.begin(), g.blocks.end(),
                                 [=](const basic_block &b) { return b.pc == pc; });
    if (it == g.blocks.end()) { std::fprintf(stderr, "missing block %x\n", pc); std::abort(); }
    return *it;
}

static void verify(const graph &g, limits budget) {
    CHECK(g.nodes.size() <= budget.instructions);
    CHECK(g.blocks.size() <= budget.blocks);
    if (g.nodes.empty()) { CHECK(g.entry_failure != stop::none); return; }
    CHECK(g.entry_failure == stop::none);
    std::vector<unsigned> owners(g.nodes.size());
    std::set<uint64_t> bytes;
    for (uint32_t b = 0; b < g.blocks.size(); ++b) {
        const auto &block = g.blocks[b];
        CHECK(!block.nodes.empty());
        uint32_t sum = 0;
        for (uint32_t n : block.nodes) {
            CHECK(n < g.nodes.size());
            if (n >= g.nodes.size()) return;
            ++owners[n];
            const auto &node = g.nodes[n];
            CHECK(node.block == b);
            sum += node.insn.cycles;
            for (unsigned i = 0; i < node.insn.length; ++i)
                CHECK(bytes.insert(uint64_t(node.insn.pc) + i).second);
        }
        CHECK(sum == block.raw_cycles && sum >= 1);
        CHECK(sum <= budget.cycles || block.nodes.size() == 1);
        const auto &last = g.nodes[block.nodes.back()];
        CHECK(block.pc == g.nodes[block.nodes.front()].insn.pc);
        CHECK(block.successors.size() == last.successor_count);
        for (const auto &e : block.successors) {
            if (e.block == no_index) { CHECK(e.reason != stop::none); CHECK(e.checkpoint); }
            else {
                CHECK(e.block < g.blocks.size());
                if (e.block >= g.blocks.size()) return;
                CHECK(e.reason == stop::none);
                CHECK(g.blocks[e.block].pc == e.pc);
                if (e.pc <= last.insn.pc) CHECK(e.checkpoint);
                if (budget.cycles == UINT32_MAX)
                    CHECK(e.checkpoint == (e.pc <= last.insn.pc));
            }
        }
    }
    for (unsigned count : owners) CHECK(count == 1);
    std::set<uint64_t> spanned;
    for (const auto &span : g.spans)
        for (uint32_t i = 0; i < span.length; ++i) CHECK(spanned.insert(uint64_t(span.pc) + i).second);
    CHECK(bytes == spanned);
    // Removing checkpoint edges must make the entire region acyclic, not just
    // the hot path. Otherwise some conditional path could starve the scheduler.
    std::vector<uint8_t> colour(g.blocks.size());
    std::function<void(uint32_t)> visit = [&](uint32_t b) {
        CHECK(colour[b] != 1);
        if (colour[b]) return;
        colour[b] = 1;
        for (const auto &e : g.blocks[b].successors)
            if (!e.checkpoint && e.block != no_index) visit(e.block);
        colour[b] = 2;
    };
    for (uint32_t b = 0; b < g.blocks.size(); ++b) visit(b);
    // Independently walk paths backwards from their tails, rather than copying
    // the planner's PC-ordered forward-distance algorithm. Sum instruction
    // charges, not the planner's cached raw_cycles, so the oracle cannot agree
    // merely because it repeats the same bookkeeping mistake.
    std::vector<uint8_t> path_state(g.blocks.size());
    std::vector<uint64_t> longest(g.blocks.size());
    std::function<uint64_t(uint32_t)> longest_path = [&](uint32_t b) -> uint64_t {
        CHECK(path_state[b] != 1);
        if (path_state[b] == 1) return 0; // report a cycle without recursing forever
        if (path_state[b] == 2) return longest[b];
        path_state[b] = 1;
        uint64_t own = 0, tail = 0;
        for (uint32_t n : g.blocks[b].nodes) own += g.nodes[n].insn.cycles;
        for (const auto &e : g.blocks[b].successors)
            if (!e.checkpoint && e.block != no_index)
                tail = std::max(tail, longest_path(e.block));
        longest[b] = own + tail;
        CHECK(longest[b] <= budget.cycles ||
              (g.blocks[b].nodes.size() == 1 && own > budget.cycles && tail == 0));
        path_state[b] = 2;
        return longest[b];
    };
    for (uint32_t b = 0; b < g.blocks.size(); ++b) longest_path(b);
}

static uint32_t random32(uint32_t &s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }

static void compare_paths(const graph &g, const program &p, uint32_t seed) {
    if (g.blocks.empty()) return;
    uint32_t pc = g.blocks.front().pc, block_id = 0;
    uint64_t reference_cycles = 0, graph_cycles = 0;
    for (unsigned step = 0; step < 128; ++step) {
        const auto &b = g.blocks[block_id];
        CHECK(pc == b.pc);
        unsigned successor = 0;
        uint64_t block_cycles = 0;
        for (uint32_t n : b.nodes) {
            const auto &i = g.nodes[n].insn;
            CHECK(pc == i.pc);
            const auto &ref = p.at(pc);
            CHECK(ref.length == i.length && ref.kind == i.kind);
            block_cycles += ref.cycles;
            pc += ref.length;
            if (ref.kind == flow::conditional) {
                successor = random32(seed) & 1;
                if (successor) pc = ref.target;
            } else if (ref.kind == flow::jump) pc = ref.target;
        }
        reference_cycles += std::max<uint64_t>(1, block_cycles);
        graph_cycles += b.raw_cycles;
        CHECK(graph_cycles == reference_cycles);
        if (b.successors.empty()) return;
        const auto &e = b.successors[successor];
        CHECK(e.pc == pc);
        if (e.block == no_index) return;
        block_id = e.block;
    }
}

int main() {
    {
        using namespace X86::cfg_diagnostic;
        const std::array<uint32_t,3> nodes{0x10b00000,0x10b028d0,0x10b04000};
        const auto pc_at = [&](size_t n) { return nodes[n]; };
        config options;
        CHECK(!options.enabled());
        options.pcs = {0x10b028d0};
        CHECK(session(options).matches(0x10b00000, nodes.size(), pc_at));
        // A graph's bounding span is not its set of instruction entry PCs.
        options.pcs = {0x10b028d1};
        CHECK(!session(options).matches(0x10b00000, nodes.size(), pc_at));
        options.pcs = {0};
        CHECK(session(options).matches(0, 0, pc_at));
        options.pcs.clear();
        options.entry_range = {{0x10b00000, 0x10b028d0}};
        CHECK(session(options).matches(0x10b00000, 0, pc_at));
        CHECK(!session(options).matches(0x10b028d0, 0, pc_at));
        options.all_blocks = true;
        options.limit = 31;
        session shared(options), independent(options);
        std::atomic<unsigned> accepted{};
        std::array<std::thread, 4> workers;
        for (auto &worker : workers) worker = std::thread([&] {
            for (unsigned n = 0; n < 1000; ++n)
                if (shared.take(stage::compiled)) ++accepted;
        });
        for (auto &worker : workers) worker.join();
        CHECK(accepted == options.limit);
        CHECK(!shared.take(stage::compiled));
        CHECK(shared.take(stage::installed));
        CHECK(independent.take(stage::compiled));
        options.limit = 0;
        CHECK(!options.enabled());
        CHECK(!session(options).take(stage::compiled));
    }
    // The minimum belongs to the decoded block, not an execution-time clock test.
    // Preserve zero-cost instructions inside it and charge only its retiring tail.
    for (uint16_t head_cost : {uint16_t(0), uint16_t(3)}) {
        program zero_tail{{100, ins(100, flow::next, 0, 2, head_cost)},
                          {102, ins(102, flow::next, 0, 2, 0)},
                          {104, ins(104, flow::jump, 100, 2, 0)}};
        const auto baked = plan(zero_tail, 100);
        CHECK(baked.blocks.size() == 1 && baked.nodes.size() == 3);
        CHECK(baked.nodes[0].insn.cycles == head_cost);
        CHECK(baked.nodes[1].insn.cycles == 0);
        CHECK(baked.nodes[2].insn.cycles == (head_cost ? 0 : 1));
        CHECK(baked.blocks[0].raw_cycles == (head_cost ? head_cost : 1));
        verify(baked, {});
        compare_paths(baked, zero_tail, 1);
    }
    {
        program scaled{{100, ins(100, flow::exit, 0, 2, 0)}};
        const auto baked = plan(scaled, 100, {}, 0, UINT32_MAX, nullptr, 105);
        CHECK(baked.nodes[0].insn.cycles == 105 && baked.blocks[0].raw_cycles == 105);
        verify(baked, {});
    }
    program linear;
    for (uint32_t n = 0; n < 130; ++n) linear.emplace(100 + n * 2, ins(100 + n * 2));
    linear.rbegin()->second.kind = flow::exit;
    auto g = plan(linear, 100);
    CHECK(g.nodes.size() == 130 && g.blocks.size() == 1);
    CHECK(g.blocks[0].raw_cycles == 130);
    verify(g, {});
    g = plan(linear, 100, {64, 8});
    CHECK(g.nodes.size() == 64 && g.blocks.size() == 1);
    CHECK(g.blocks[0].successors[0].reason == stop::instruction_limit);
    verify(g, {64, 8});
    g = plan(linear, 100, {256, 16, 17});
    CHECK(g.nodes.size() == 130 && g.blocks.size() == 8);
    verify(g, {256, 16, 17});
    compare_paths(g, linear, 1);
    g = plan(linear, 100, {256, 1, 17});
    CHECK(g.nodes.size() == 17);
    CHECK(g.blocks[0].successors[0].reason == stop::block_limit);
    verify(g, {256, 1, 17});

    program diamond{{100, ins(100, flow::conditional, 108)}, {102, ins(102)},
                    {104, ins(104, flow::jump, 110)}, {108, ins(108)},
                    {110, ins(110, flow::exit)}};
    g = plan(diamond, 100);
    CHECK(g.blocks.size() == 4 && g.spans.size() == 2);
    CHECK(g.spans[0].pc == 100 && g.spans[0].length == 6); // do not hash the gap
    CHECK(at(g, 102).nodes.size() == 2);
    verify(g, {});
    for (uint32_t seed = 1; seed < 32; ++seed) compare_paths(g, diamond, seed);
    g = plan(diamond, 100, {256, 8, 4});
    CHECK(g.nodes.size() == 5); // sum=5, longest executed path=4: retain BOTH arms
    for (const auto &b : g.blocks)
        for (const auto &e : b.successors) CHECK(!e.checkpoint);
    verify(g, {256, 8, 4});
    g = plan(diamond, 100, {256, 8, 3});
    CHECK(at(g, 102).successors[0].checkpoint);
    CHECK(!at(g, 108).successors[0].checkpoint);
    verify(g, {256, 8, 3});
    for (uint32_t seed = 1; seed < 32; ++seed) compare_paths(g, diamond, seed);
    program indivisible{{100, ins(100, flow::next, 0, 2, 9)},
                        {102, ins(102, flow::exit, 0, 2, 0)}};
    g = plan(indivisible, 100, {256, 8, 3});
    CHECK(g.blocks.size() == 2 && at(g, 100).nodes.size() == 1);
    CHECK(at(g, 100).successors[0].checkpoint);
    verify(g, {256, 8, 3});

    // Production P2-300 / 2200 budget: crossing the limit on one diamond arm
    // must not charge the other arm, truncate a 32-bit path sum, or checkpoint
    // an exactly-at-budget path. Each individual instruction still fits u16.
    constexpr limits production_budget{4096, 64, 300000000u / 2200u};
    for (uint16_t join_cycles : {uint16_t{36363}, uint16_t{36364}, uint16_t{40000}}) {
        program wide_diamond{
            {100, ins(100, flow::conditional, 108, 2, 60000)},
            {102, ins(102, flow::next, 0, 2, 30000)},
            {104, ins(104, flow::jump, 110, 2, 10000)},
            {108, ins(108, flow::next, 0, 2, 20000)},
            {110, ins(110, flow::exit, 0, 2, join_cycles)}};
        g = plan(wide_diamond, 100, production_budget);
        CHECK(g.nodes.size() == 5 && g.blocks.size() == 4);
        CHECK(at(g, 102).successors[0].checkpoint == (join_cycles > 36363));
        CHECK(!at(g, 108).successors[0].checkpoint);
        for (const auto &e : at(g, 100).successors) CHECK(!e.checkpoint);
        verify(g, production_budget);
        for (uint32_t seed = 1; seed < 32; ++seed) compare_paths(g, wide_diamond, seed);
    }

    program loop{{100, ins(100)}, {102, ins(102)},
                 {104, ins(104, flow::conditional, 102)}, {106, ins(106, flow::exit)}};
    g = plan(loop, 100);
    CHECK(g.blocks.size() == 3 && at(g, 100).nodes.size() == 1);
    CHECK(at(g, 102).nodes.size() == 2 && at(g, 102).successors[1].checkpoint);
    verify(g, {});
    for (uint32_t seed = 1; seed < 32; ++seed) compare_paths(g, loop, seed);

    std::set<uint32_t> reads;
    program overlap{{100, ins(100, flow::conditional, 103)},
                    {102, ins(102, flow::exit, 0, 4)}, {103, ins(103, flow::exit)}};
    g = plan(overlap, 100, {}, 0, UINT32_MAX, &reads);
    CHECK(!reads.contains(103));
    CHECK(at(g, 100).successors[1].reason == stop::overlap);
    verify(g, {});
    reads.clear();
    g = plan(diamond, 100, {}, 100, 105, &reads);
    CHECK(!reads.contains(108) && !reads.contains(110));
    CHECK(at(g, 100).successors[1].reason == stop::outside_policy);
    verify(g, {});
    program unavailable{{100, ins(100, flow::conditional, 120)}, {102, ins(102, flow::exit)}};
    g = plan(unavailable, 100);
    CHECK(at(g, 100).successors[1].reason == stop::unavailable);
    verify(g, {});
    CHECK(plan({}, 100).entry_failure == stop::unavailable);
    CHECK(plan(linear, 100, {0, 8}).entry_failure == stop::instruction_limit);
    CHECK(plan(linear, 100, {8, 0}).entry_failure == stop::block_limit);
    program invalid{{100, ins(100, flow::next, 0, 0)}};
    CHECK(plan(invalid, 100).entry_failure == stop::invalid_decode);
    program wrap{{0xfffffffe, ins(0xfffffffe)}, {0, ins(0, flow::exit, 0, 2, 0)}};
    g = plan(wrap, 0xfffffffe);
    CHECK(g.blocks.size() == 2 && g.blocks[0].successors[0].checkpoint);
    verify(g, {});
    compare_paths(g, wrap, 1);

    uint32_t seed = 0x91d1c249;
    for (unsigned trial = 0; trial < 3000; ++trial) {
        program p;
        for (uint32_t pc = 0; pc < 48; ++pc)
            p.emplace(pc, ins(pc, static_cast<flow>(random32(seed) % 4),
                              random32(seed) % 56, 1, random32(seed) % 5));
        const limits budget{random32(seed) % 65, random32(seed) % 17,
                            trial & 1 ? 1 + random32(seed) % 17 : UINT32_MAX};
        g = plan(p, 0, budget, 0, 47);
        verify(g, budget);
        for (unsigned path = 0; path < 8; ++path) compare_paths(g, p, random32(seed));
    }
    std::printf("x86 region planner: %llu checks, %llu failures\n",
                static_cast<unsigned long long>(checks), static_cast<unsigned long long>(failures));
    return failures ? 1 : 0;
}
