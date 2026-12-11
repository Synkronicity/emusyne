#pragma once

#include "x86_region.h"

namespace X86 {

struct native_region_layout {
    struct site {
        uint32_t guest_offset{}, next_offset{}, ci_cell{};
        uint32_t local_cycles{}, local_retired{}, block{};
        bool operator==(const site &) const = default;
    };
    struct edge {
        uint32_t guest_offset{}, block{region::no_index};
        region::stop reason{};
        bool checkpoint{};
        uint8_t park{}, lap{};
        region::wait_costs wait_cost{};
        uint32_t wait_mark{};
        bool operator==(const edge &) const = default;
    };
    struct block {
        uint32_t first{}, count{}, raw_cycles{};
        region::flow terminal{};
        std::vector<edge> successors;
        region::wait_costs wait_cost{}; // a call that closes a wait around it (x86_region.h)
        uint32_t wait_mark{};
        bool operator==(const block &) const = default;
    };
    std::vector<site> sites;
    std::vector<block> blocks;
    std::vector<std::vector<uint32_t>> wait_laps;
    bool operator==(const native_region_layout &) const = default;
    bool has_ci_cell(uint32_t cell) const {
        const auto it = std::lower_bound(sites.begin(), sites.end(), cell,
            [](const site &s, uint32_t n) { return s.ci_cell < n; });
        return it != sites.end() && it->ci_cell == cell;
    }
};

template<class Owner, class Cell>
bool snapshot_native_region(const Owner &owner, std::vector<Cell> &cells,
                            native_region_layout &layout) {
    const auto *data = owner.region_data();
    if (!data || data->graph.blocks.empty() || data->graph.nodes.empty() ||
        data->graph.entry_failure != region::stop::none ||
        data->graph.nodes.size() != owner.instruction_count ||
        data->node_cells.size() != data->graph.nodes.size() ||
        data->block_cells.size() != data->graph.blocks.size() ||
        data->sites.size() != owner.cells.size()) return false;
    const uint32_t entry = data->graph.blocks.front().pc;
    native_region_layout result;
    std::vector<Cell> instructions;
    std::vector<bool> seen(data->graph.nodes.size());
    instructions.reserve(owner.instruction_count);
    result.sites.reserve(owner.instruction_count);
    result.blocks.reserve(data->graph.blocks.size());
    for (uint32_t b = 0; b < data->graph.blocks.size(); ++b) {
        const auto &source = data->graph.blocks[b];
        if (source.nodes.empty() || source.successors.size() > 2) return false;
        native_region_layout::block block;
        block.first = static_cast<uint32_t>(instructions.size());
        block.count = static_cast<uint32_t>(source.nodes.size());
        uint32_t cycles = 0, retired = 0;
        for (uint32_t node : source.nodes) {
            if (node >= seen.size() || seen[node]) return false;
            seen[node] = true;
            const auto &instruction = data->graph.nodes[node];
            const uint32_t ci = data->node_cells[node];
            if (ci >= owner.cells.size() || ci > UINT16_MAX ||
                (!result.sites.empty() && result.sites.back().ci_cell >= ci) ||
                instruction.block != b || !owner.instruction_slot(ci)) return false;
            const auto &site = data->sites[ci];
            const auto &cell = owner.cells[ci];
            if (site.node != node || site.eip != instruction.insn.pc ||
                site.local_cycles != cycles || site.local_retired != retired ||
                cell.length != instruction.insn.length ||
                cell.modeled_cycles != instruction.insn.cycles ||
                (!retired && (ci != data->block_cells[b] || site.eip != source.pc))) return false;
            result.sites.push_back({site.eip - entry, site.eip + cell.length - entry,
                                    ci, cycles, retired, b});
            instructions.push_back(cell);
            cycles += cell.modeled_cycles;
            ++retired;
        }
        if (cycles != source.raw_cycles) return false;
        block.raw_cycles = cycles;
        block.terminal = data->graph.nodes[source.nodes.back()].insn.kind;
        block.wait_cost = source.wait_cost;
        block.wait_mark = source.wait_mark;
        for (const auto &edge : source.successors) {
            if (edge.block != region::no_index &&
                (edge.block >= data->graph.blocks.size() ||
                 data->graph.blocks[edge.block].pc != edge.pc)) return false;
            if (edge.park && (edge.lap >= data->graph.wait_laps.size() ||
                              edge.block != data->graph.wait_laps[edge.lap].front())) return false;
            block.successors.push_back({edge.pc - entry, edge.block, edge.reason, edge.checkpoint,
                                        edge.park, edge.lap, edge.wait_cost, edge.wait_mark});
        }
        result.blocks.push_back(std::move(block));
    }
    if (instructions.size() != owner.instruction_count) return false;
    for (const auto &lap : data->graph.wait_laps)
        for (uint32_t b : lap)
            if (b >= data->graph.blocks.size()) return false;
    result.wait_laps = data->graph.wait_laps;
    cells = std::move(instructions);
    layout = std::move(result);
    return true;
}

} // namespace X86
