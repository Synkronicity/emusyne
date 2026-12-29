template<class Cell>
constexpr bool ci_limited_relative_branch(const Cell &cell) {
    const u8 op = cell.opcode;
    return (op >= 0x70 && op <= 0x7F) ||
           (op >= 0xE0 && op <= 0xE3) || op == 0xE9 || op == 0xEB ||
           (op == 0x0F && cell.opcode2 >= 0x80 && cell.opcode2 <= 0x8F);
}

template<variants V>
bool core<V>::compile_cached_region_cells(decoded_block &block, decoded_region &&region) {
    if constexpr (!traits::timing_p5 && !traits::timing_p6) return false;
    if (region.graph.entry_failure != region::stop::none || region.graph.blocks.empty() ||
        region.graph.nodes.empty() || region.graph.nodes.size() > 4096 ||
        region.instructions.size() != region.graph.nodes.size()) return false;
    auto data = std::make_unique<decoded_region>(std::move(region));
    const auto &graph = data->graph;
    const u32 entry_pc = graph.blocks.front().pc;
    std::vector<u32> by_address(graph.nodes.size()); // the instructions in their addresses' order
    std::map<u32, u32> source_pages;
    u64 hash = code_hashing::seed;
    u32 extent = 0;
    for (u32 n = 0; n < graph.nodes.size(); ++n) {
        const auto &node = graph.nodes[n].insn;
        if (node.pc < entry_pc || static_cast<u64>(node.pc) + node.length - entry_pc > UINT16_MAX)
            return false;
        extent = std::max(extent, node.pc + node.length - entry_pc);
        u32 last_page = ~0u;
        for (u32 b = 0; b < node.length; ++b) {
            const u32 linear = segd[SEG_CS].base + node.pc + b;
            const u32 physical = data->instructions[n].physical_bytes[b];
            if ((linear & 4095u) != (physical & 4095u)) return false;
            if (last_page == physical >> 12 && (linear & 4095u)) continue; // the byte before's page
            const auto [page, added] = source_pages.emplace(linear & ~4095u, physical >> 12);
            if (!added && page->second != physical >> 12) return false;
            last_page = physical >> 12;
        }
        by_address[n] = n;
    }
    std::sort(by_address.begin(), by_address.end(), [&](u32 a, u32 b) { return graph.nodes[a].insn.pc < graph.nodes[b].insn.pc; });
    for (size_t n = 1; n < by_address.size(); ++n) { // no byte in two instructions
        const auto &before = graph.nodes[by_address[n - 1]].insn;
        if (graph.nodes[by_address[n]].insn.pc < before.pc + before.length) return false;
    }
    const auto own_byte = [&](u32 pc) {
        const auto after = std::upper_bound(by_address.begin(), by_address.end(), pc,
                                            [&](u32 at, u32 n) { return at < graph.nodes[n].insn.pc; });
        if (after == by_address.begin()) return false;
        const auto &node = graph.nodes[*std::prev(after)].insn;
        return pc < node.pc + node.length;
    };
    // What a wait's closing edge depends on follows the unit's own code.
    std::map<u32, std::pair<u32, u8>> wait_bytes;
    std::map<u32, u32> wait_pages;
    for (const auto &byte : data->wait_bytes) {
        const u32 linear = segd[SEG_CS].base + byte.pc;
        if (own_byte(byte.pc)) continue;
        if ((linear & 4095u) != (byte.physical & 4095u)) return false;
        if (const auto own = source_pages.find(linear & ~4095u); own != source_pages.end()) {
            if (own->second != byte.physical >> 12) return false;
        } else if (!wait_pages.emplace(linear & ~4095u, byte.physical >> 12).second &&
                   wait_pages[linear & ~4095u] != byte.physical >> 12) {
            return false;
        }
        wait_bytes.emplace(byte.pc, std::pair{byte.physical, byte.value});
    }
    if (source_pages.size() + wait_pages.size() > decoded_block::max_source_pages) return false;
    data->sources.clear();
    data->page_offsets.clear();
    std::vector<u8> identity_bytes;
    identity_bytes.reserve(extent + wait_bytes.size());
    const auto append_source = [&](u32 pc, u32 physical, u8 value) {
        const u32 offset = pc - entry_pc;
        auto *last = data->sources.empty() ? nullptr : &data->sources.back();
        if (last && last->offset + last->length == offset &&
            last->physical + last->length == physical &&
            (last->physical >> 12) == (physical >> 12)) ++last->length;
        else data->sources.push_back({offset, physical, 1});
        identity_bytes.push_back(value);
    };
    for (const u32 n : by_address) {
        const auto &instruction = data->instructions[n];
        for (u32 b = 0; b < graph.nodes[n].insn.length; ++b)
            append_source(graph.nodes[n].insn.pc + b, instruction.physical_bytes[b], instruction.code_bytes[b]);
    }
    for (const auto &[pc, byte] : wait_bytes) append_source(pc, byte.first, byte.second);
    hash = code_hashing::append(hash, identity_bytes.data(), identity_bytes.size());
    const u32 terminal = static_cast<u32>(graph.nodes.size() + graph.blocks.size());
    block.cells.assign(terminal + 2, {});
    data->sites.resize(block.cells.size());
    data->edges.resize(graph.blocks.size());
    data->block_cells.resize(graph.blocks.size());
    data->node_cells.resize(graph.nodes.size());
    u32 slot = 0;
    for (u32 b = 0; b < graph.blocks.size(); ++b) {
        data->block_cells[b] = slot;
        u32 cycles = 0, retired = 0;
        for (u32 n : graph.blocks[b].nodes) {
            data->node_cells[n] = slot;
            data->sites[slot] = {graph.nodes[n].insn.pc, cycles, retired, n};
            block.cells[slot++] = static_cast<const decoded_cell &>(data->instructions[n].cell);
            block.cells[slot - 1].pc_offset = graph.nodes[n].insn.pc - entry_pc;
            cycles += graph.nodes[n].insn.cycles;
            ++retired;
        }
        auto &edge = block.cells[slot++];
        const auto &last_node = graph.nodes[graph.blocks[b].nodes.back()].insn;
        edge.pc_offset = last_node.pc + last_node.length - entry_pc;
        edge.immediate0 = cycles;
        edge.modeled_cycles = static_cast<u16>(retired);
        assert(cycles != 0);
        edge.exec = graph.blocks[b].successors.size() == 2
            ? &core::template cached_region_edge<true>
            : &core::template cached_region_edge<false>;
        if (block.cells[slot - 2].deferred_eip) {
            assert(graph.blocks[b].successors.size() <= 1);
            edge.exec = &core::template cached_region_edge<false, true>;
        }
        auto *targets = &data->edges[b];
        static_assert(sizeof(edge.ea) == sizeof(targets));
        memcpy(&edge.ea, &targets, sizeof(targets));
    }
    assert(slot == terminal);
    block.cells[terminal].exec = &core::template cached_block_end<hot_slow, false>;
    block.cells[terminal + 1].exec = &core::template cached_block_end<hot_slow, true>;
    for (u32 b = 0; b < graph.blocks.size(); ++b) {
        const auto &bb = graph.blocks[b];
        auto &edge = data->edges[b];
        const auto &last = data->instructions[bb.nodes.back()].cell;
        const bool sync_exit = decoded_cell_may_set_synchronous_exit(last,
            (last.immediate0 & decoded_native_hypercall_interior) != 0);
        edge.target[0] = &block.cells[terminal + sync_exit];
        edge.checkpoints = edge.external = 1;
        for (u32 n = 0; n < bb.successors.size(); ++n) {
            const auto &successor = bb.successors[n];
            const u8 bit = static_cast<u8>(1u << n);
            const bool external = successor.block == region::no_index;
            edge.target[n] = external ? &block.cells[terminal + sync_exit]
                                     : &block.cells[data->block_cells[successor.block]];
            edge.checkpoints = (edge.checkpoints & ~bit) | (successor.checkpoint ? bit : 0);
            edge.external = (edge.external & ~bit) | (external ? bit : 0);
            if (n == 1) edge.taken_eip = successor.pc;
        }
    }
    block.instruction_count = static_cast<u16>(graph.nodes.size());
    if (!block.extra_sources)
        block.extra_sources = std::make_unique<typename decoded_block::cold_owner_data>();
    block.start_linear = segd[SEG_CS].base + entry_pc;
    block.physical_start = data->instructions[by_address.front()].physical_bytes[0];
    block.byte_span = static_cast<u16>(extent);
    block.code_hash = hash;
    block.page_count = 0;
    block.ci_required_mask = 0;
    for (const auto &instruction : data->instructions)
        block.ci_required_mask |= instruction.cell.ci_required_mask;
    for (const auto *pages : {&source_pages, &wait_pages})
        for (const auto &[linear, page] : *pages) {
            data->page_offsets.push_back(linear - (block.start_linear & ~4095u));
            block.append_source_page(page, code_page_version ? code_page_version[page] : 0);
        }
    block.wait_page_count = static_cast<u8>(wait_pages.size());
    data->validation = {data->sources.data(), data->page_offsets.data(),
                        static_cast<u32>(data->sources.size())};
    block.extra_sources->region = std::move(data);
    return true;
}

template<variants V>
template<bool Conditional, bool PublishEip>
X86_PRESERVE_NONE void core<V>::cached_region_edge(core *cpu, decoded_cell *cell) {
    if constexpr (PublishEip) cpu->regs.EIP = cpu->decoded_cell_eip(*cell);
    typename decoded_region::edge_targets *edge;
    memcpy(&edge, &cell->ea, sizeof(edge));
    *cpu->cached_chain_master_cycles += cell->immediate0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    assert(cell->modeled_cycles >= cpu->cached_chain_settled_cells);
    cpu->cached_chain_retired += cell->modeled_cycles - cpu->cached_chain_settled_cells;
    cpu->cached_chain_settled_cells = 0;
#endif
    const u32 selected = Conditional && cpu->regs.EIP == edge->taken_eip ? 1u : 0u;
    const u8 bit = static_cast<u8>(1u << selected);
    if (edge->checkpoints & bit) {
        cpu->cached_region_checkpoint_cycles = *cpu->cached_chain_master_cycles;
        if (!(edge->external & bit) &&
            *cpu->cached_chain_master_cycles >= cpu->cached_chain_deadline) {
            cpu->virtual_end() = true;
            return;
        }
    }
    decoded_cell *next = edge->target[selected];
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
bool core<V>::configure_cached_block_clock(u64 hz) {
    if (!cached_decode_cycle_divisor) return true;
    if (!hz || hz > 1'000'000'000ull * timestamp_tick_divisor || !persistent_current.empty())
        return false;
    if constexpr (!traits::timing_p5 && !traits::timing_p6) {
        if (cached_decode_duration_explicit) return false;
        cached_decode_clock_hz = cached_decode_cycle_limit = 0;
        if (!cached_decode_instruction_explicit) cached_decode_instruction_limit = 64;
        return true;
    }
    cached_decode_clock_hz = hz;
    cached_decode_cycle_limit = static_cast<u32>(std::max<u64>(1, hz / cached_decode_cycle_divisor));
    if (!cached_decode_instruction_explicit)
        cached_decode_instruction_limit = configured_block_instruction_limit;
    return true;
}

template<variants V>
bool core<V>::compile_cached_block(
    decoded_block &block, u32 start_eip,
    u32 validated_linear_page, u32 validated_physical_page,
    const decoded_cell_build *resolved_tail) {
    assert(cached_decode_instruction_limit && cached_decode_instruction_limit <= 4096);
    assert(cached_decode_source_limit &&
           cached_decode_source_limit <= decoded_block::max_source_pages);
    const bool cfg_active = cached_decode_cycle_divisor && cached_decode_cycle_limit;
    u32 decode_cap = cached_decode_instruction_limit;
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const u32 start_linear =
        segd[SEG_CS].base + (cs32 ? start_eip : static_cast<u16>(start_eip));
    const bool region_refused = !para_region_refused.empty() &&
        para_region_refused.count(persistent_block_key(block.physical_start, start_linear, block.mode,
                                                       physical_block_cache_enabled ? 0u : block.mapping_epoch));
    if (cfg_active && cached_decode_cfg_enabled && cs32 && !region_refused &&
        !resolved_tail && block.cells.empty()) {
        const auto pages = snapshot_cached_region(validated_linear_page, validated_physical_page);
        const bool para_regions = native_para_regions();
        auto graph = discover_cached_region(start_eip, region::snapshot(pages),
            {para_regions ? para_region_instruction_limit : decode_cap,
             para_regions ? para_region_block_limit : 64u, cached_decode_cycle_limit});
        bool deferred_source = false;
        for (const auto &bb : graph.graph.blocks)
            for (const auto &edge : bb.successors)
                deferred_source |= edge.reason == region::stop::unavailable;
        const bool covered = !deferred_source && graph.graph.blocks.size() > 1 &&
            native_region_supported(graph);
        if (covered) note_wait_calls(graph, para_regions); // (what it notes is the unit's alone)
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (compile_diagnostics && compile_diagnostics->matches(start_linear,
                graph.graph.nodes.size(), [&](size_t n) {
                    return segd[SEG_CS].base + graph.graph.nodes[n].insn.pc;
                }) && compile_diagnostics->take(cfg_diagnostic::stage::construction)) {
            fprintf(stderr, "[x86-cfg-construct] entry=%08x nodes=%zu blocks=%zu mode=%02x "
                "source_pages=%zu instruction_limit=%u cycle_limit=%u reason=%s\n",
                start_linear, graph.graph.nodes.size(), graph.graph.blocks.size(), cached_block_mode(),
                pages.size(), decode_cap, cached_decode_cycle_limit,
                graph.graph.entry_failure != region::stop::none ? "entry-policy" :
                deferred_source ? "deferred-source" : graph.graph.blocks.size() <= 1                                               ?
                "single-block" : !covered                                                                     ? "native-coverage" : "selected");
            for (u32 n = 0; n < graph.graph.nodes.size(); ++n) {
                const auto &node = graph.graph.nodes[n];
                if (n >= graph.instructions.size()) {
                    fprintf(stderr, "[x86-cfg-cell] n=%u pc=%08x bb=%u unavailable=1\n",
                        n, segd[SEG_CS].base + node.insn.pc, node.block);
                    continue;
                }
                cfg_diagnostic::cell(n, segd[SEG_CS].base + node.insn.pc, node.block,
                                      graph.instructions[n].cell);
                cfg_diagnostic::source(n, segd[SEG_CS].base + node.insn.pc,
                                        graph.instructions[n]);
            }
            for (u32 n = 0; n < graph.graph.blocks.size(); ++n)
                for (const auto &edge : graph.graph.blocks[n].successors)
                    fprintf(stderr, "[x86-cfg-edge] bb=%u pc=%08x target=%u stop=%u check=%u\n",
                        n, segd[SEG_CS].base + edge.pc, edge.block,
                        u32(edge.reason), edge.checkpoint);
        }
#endif
        if (covered &&
            compile_cached_region_cells(block, std::move(graph))) {
            for (const auto &source : block.region_data()->sources) {
                for (u32 b = 0; b < source.length; ++b) {
                    code_page_spans[(source.physical + b) >> 12] |=
                        1ull << (((source.physical + b) & 4095u) >> 6);
                    mark_code_byte(source.physical + b);
                }
            }
            for (u32 n = 0; n < block.page_count; ++n) {
                mark_code_page(block.source_page(n));
                block.source_version(n) = code_page_version[block.source_page(n)];
            }
            block.direct_linkable = false;
            finalize_cached_block(block, true);
            return true;
        }
    }
    u32 eip = cs32 ? start_eip + block.byte_span
                  : static_cast<u16>(start_eip + block.byte_span);
    bool shadow_successor_pending = resolved_tail &&
        decoded_cell_starts_interrupt_shadow(*resolved_tail);
    const bool continue_decode = !resolved_tail || !decoded_cell_ends_block(
        *resolved_tail, (resolved_tail->immediate0 & decoded_native_hypercall_interior) != 0);
    u32 modeled_cycles = 0;
    if (cached_decode_cycle_limit)
        for (const auto &cell : block.cells) modeled_cycles += cell.modeled_cycles;
    auto stop = continue_decode ? cached_decode_stop::instructions : cached_decode_stop::natural;
    for (u32 n = static_cast<u32>(block.cells.size()); n < decode_cap && continue_decode; n++) {
        if (cached_decode_cycle_limit && modeled_cycles >= cached_decode_cycle_limit &&
            !shadow_successor_pending) {
            stop = cached_decode_stop::cycles;
            break;
        }
        decoded_cell_build build{};
        std::array<u32, 15> physical_bytes{};
        std::array<u8, 15> code_bytes{};
        if (!decode_cached_instruction(
                eip, build, validated_linear_page, validated_physical_page,
                physical_bytes, code_bytes, !block.cells.empty())) {
            if (build.deferred_fetch) {
                block.cells.reserve(decode_cap + 1);
                decoded_cell deferred{};
                deferred.pc_offset = block.byte_span;
                deferred.exec = &core::cached_deferred_fetch;
                if (shadow_successor_pending)
                    deferred.prefix_cycles = decoded_cell_shadow_successor;
                block.cells.push_back(deferred);
            }
            stop = cached_decode_stop::deferred;
            if (block.cells.empty()) {
                fprintf(stderr,
                        "[x86] CI decode failed at CS:EIP=%04x:%08x linear=%08x "
                        "len=%u op=%02x/%02x modrm=%02x imm=%u ea=%u bytes=",
                        regs.CS, eip, segd[SEG_CS].base + eip, build.length,
                        build.opcode, build.opcode2, build.modrm,
                        build.immediate_count, build.has_ea ? 1u : 0u);
                for (u32 byte = 0; byte < build.length; byte++)
                    fprintf(stderr, "%s%02x", byte ? " " : "", code_bytes[byte]);
                fputc('\n', stderr);
            }
            break;
        }

        if (cached_decode_cycle_limit && !block.cells.empty() && !shadow_successor_pending &&
            modeled_cycles + build.modeled_cycles > cached_decode_cycle_limit) {
            stop = cached_decode_stop::cycles;
            break;
        }

        const bool shadow_successor = shadow_successor_pending;
        if (shadow_successor) {
            build.prefix_cycles |= decoded_cell_shadow_successor;
            build.exec = resolve_cell_exec(build);
        }
        const bool starts_interrupt_shadow =
            decoded_cell_starts_interrupt_shadow(build);
        shadow_successor_pending = starts_interrupt_shadow;

        for (u32 byte = 0; byte < build.length; byte++) {
            const u32 page = physical_bytes[byte] >> 12;
            code_page_spans[page] |= 1ull << ((physical_bytes[byte] & 0xFFFu) >> 6);
            mark_code_byte(physical_bytes[byte]);
            const u32 page_index = ((start_linear & 0xFFFu) + block.byte_span) >> 12;
            if (page_index == block.page_count) {
                if (block.page_count == cached_decode_source_limit) return false;
                mark_code_page(page);
                block.append_source_page(page, code_page_version[page]);
            }
            block.byte_span++;
        }
        block.code_hash = code_hashing::append(block.code_hash, code_bytes.data(), build.length);
        note_native_hypercall(segd[SEG_CS].base + eip, build);
        build.pc_offset = block.byte_span - build.length;
        const bool native_hypercall_interior =
            (build.immediate0 & decoded_native_hypercall_interior) != 0;
        block.ci_required_mask |= build.ci_required_mask;
        block.cells.push_back(static_cast<const decoded_cell &>(build));
        modeled_cycles += build.modeled_cycles;
        eip = cs32 ? eip + build.length : static_cast<u16>(eip + build.length);
        if (decoded_cell_ends_block(build, native_hypercall_interior)) {
            stop = cached_decode_stop::natural;
            break;
        }
        const u32 next_linear = segd[SEG_CS].base + eip;
        if ((((next_linear & ~0xFFFu) - validated_linear_page) >> 12) >=
            cached_decode_source_limit) {
            stop = cached_decode_stop::source_pages;
            break;
        }
    }

    block.instruction_count = static_cast<u16>(block.cells.size());
    if (!block.instruction_count) return false;
    block.start_linear = start_linear;
    const u32 final_linear_page =
        (block.start_linear + block.byte_span - 1) & 0xFFFFF000u;
    const bool valid_fetch_span =
        block.byte_span && block.page_count >= 1 && block.page_count <= cached_decode_source_limit &&
        (block.start_linear & 0xFFFFF000u) == validated_linear_page &&
        ((final_linear_page - validated_linear_page) >> 12) < cached_decode_source_limit;
    assert(valid_fetch_span);
    if (!valid_fetch_span) return false;
    const decoded_cell &last = block.cells.back();
    const u8 op = last.opcode;
    block.direct_linkable =
        (op >= 0x70 && op <= 0x7F) ||
        (op >= 0xE0 && op <= 0xE3) ||
        op == 0xE8 || op == 0xE9 || op == 0xEB ||
        (op == 0x0F && last.opcode2 >= 0x80 && last.opcode2 <= 0x8F);

    decoded_cell terminal{};
    terminal.pc_offset = block.byte_span;
    bool check_synchronous_exit = false;
    for (u32 n = 0; n < block.instruction_count; n++)
        check_synchronous_exit |=
            decoded_cell_may_set_synchronous_exit(
                block.cells[n],
                (block.cells[n].immediate0 & decoded_native_hypercall_interior) != 0);
    check_synchronous_exit |= shadow_successor_pending ||
        last.exec == &core::cached_deferred_fetch;
    terminal.exec = check_synchronous_exit
                        ? &core::template cached_block_end<hot_slow, true>
                        : &core::template cached_block_end<hot_slow, false>;
    if (last.deferred_eip) {
        terminal.exec = check_synchronous_exit
            ? &core::template cached_block_end<hot_slow, true, true>
            : &core::template cached_block_end<hot_slow, false, true>;
    }
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        u32 modeled_sum = 0;
        for (const decoded_cell &cell : block.cells)
            modeled_sum += cell.modeled_cycles;
        if (!modeled_sum) {
            block.cells.back().modeled_cycles = instruction_ticks(1);
            modeled_sum = instruction_ticks(1);
        }
        terminal.immediate0 = modeled_sum;
    }
    terminal.modeled_cycles = block.instruction_count;
    block.cells.push_back(terminal);
    ++cached_decode_stops[static_cast<size_t>(stop)];
#if defined(PC_CI_RUNTIME_PROFILES)
    static const std::vector<u32> dump_owner_cycles = [] {
        std::vector<u32> starts;
        if (const char *text = getenv("PC_DUMP_OWNER_CYCLES"))
            for (const char *at = text; *at;) {
                char *end{};
                starts.push_back(static_cast<u32>(strtoul(at, &end, 16)));
                at = *end == ',' ? end + 1 : end;
                if (end == at && !*end) break;
            }
        return starts;
    }();
    if (!dump_owner_cycles.empty() &&
        std::find(dump_owner_cycles.begin(), dump_owner_cycles.end(), block.start_linear) !=
            dump_owner_cycles.end()) {
        fprintf(stderr, "[owner-cycles] %08x mode=%02x cells=%u terminal-sum=%u:", block.start_linear,
                block.mode, block.instruction_count, terminal.immediate0);
        for (u32 n = 0; n < block.instruction_count; ++n) {
            const auto &cell = block.instruction(n);
            fprintf(stderr, " +%u:%02x%s%02x/c%u/p%u", cell.pc_offset, cell.opcode,
                    cell.opcode == 0x0F ? "." : "", cell.opcode == 0x0F ? cell.opcode2 : cell.modrm,
                    cell.modeled_cycles, decoded_prefix_cycles(cell));
        }
        fprintf(stderr, "\n");
    }
#endif
    finalize_cached_block(block, !resolved_tail);
    return true;
}

template<variants V>
typename core<V>::cached_insfunc core<V>::checked_ci_cell_exec(const decoded_cell &cell,
                                                              u8 owner_mode) {
    u64 required = 0;
    return reselect_ci_cell_exec(cell, owner_mode, true, required);
}

template<variants V>
typename core<V>::cached_insfunc core<V>::reselect_ci_cell_exec(
    const decoded_cell &cell, u8 owner_mode, bool checked, u64 &required) {
    decoded_cell_build build{};
    static_cast<decoded_cell &>(build) = cell;
    build.owner_cs_limited = (owner_mode & 0x80u) ? 1 : 0;
    build.subop = (cell.modrm >> 3) & 7;
    build.force_checked = checked || (cell.prefix_cycles & decoded_cell_checked_memory);
    const auto exec = resolve_cell_exec(build);
    if (cell.deferred_eip && !build.deferred_eip) build.deferred_eip = true;
    if (!exec || memcmp(static_cast<const decoded_cell *>(&build), &cell, sizeof(cell))) {
        fprintf(stderr, "[x86] fatal: CI policy selection changed cell shape at +%u (%02x %02x) "
                "checked=%u prefix=%08x bytes:", cell.pc_offset, cell.opcode, cell.opcode2,
                checked ? 1u : 0u, u32(cell.prefix_cycles));
        const auto *was = reinterpret_cast<const u8 *>(&cell);
        const auto *now = reinterpret_cast<const u8 *>(static_cast<const decoded_cell *>(&build));
        for (size_t n = 0; exec && n < sizeof(cell); ++n)
            if (was[n] != now[n]) fprintf(stderr, " %zu:%02x>%02x", n, was[n], now[n]);
        fprintf(stderr, "%s\n", exec ? "" : " no-exec");
        abort();
    }
    required |= build.ci_required_mask;
    return exec;
}

template<variants V>
void core<V>::qualify_ci_hot_policy(decoded_block &block) {
    if (block.ci_hot_qualified) return;
    set_limited_cs_policy(block, false);
    const bool checked = block.ci_checked_bound() || block.no_host_mmu;
    set_ci_checked_policy(block, false);
    u64 required = block.no_host_mmu ? NSM_UNADOPTED : 0;
    for (u32 index = 0; index < block.cells.size(); ++index) {
        if (!block.instruction_slot(index)) continue;
        auto &cell = block.cells[index];
        if (cell.exec == &core::cached_deferred_fetch) continue;
        cell.exec = reselect_ci_cell_exec(cell, block.mode, false, required);
    }
    collect_limited_cs_cells(block);
    block.ci_required_mask = required;
    block.ci_hot_qualified = true;
    set_ci_checked_policy(block, checked);
    refresh_ci_dispatch_entries(block);
}

template<variants V>
void core<V>::collect_limited_cs_cells(decoded_block &block) {
    if (!(block.mode & 0x80u)) return;
    if (!block.extra_sources)
        block.extra_sources = std::make_unique<typename decoded_block::cold_owner_data>();
    auto &binding = *block.extra_sources;
    binding.limited_cs_cells.clear();
    binding.limited_cs_eligible = false;
    binding.limited_cs_branch_delta = 0;
    binding.limited_cs_branch_mask = 0;
    for (u32 index = 0; index < block.cells.size(); ++index) {
        if (!block.instruction_slot(index)) continue;
        const auto &cell = block.cells[index];
        if (cell.exec == &core::cached_deferred_fetch ||
            (cell.prefix_cycles & decoded_cell_shadow_successor) ||
            decoded_cell_starts_interrupt_shadow(cell) ||
            (cell.opcode == 0x0F && cell.opcode2 == 0xB2) || // LSS
            (cell.opcode == 0x0F && cell.opcode2 == 0xFF &&
             (cell.immediate0 & (decoded_native_hypercall_interior |
                                 decoded_native_hypercall_service |
                                 decoded_native_hypercall_terminal)))) return;
    }
    for (u32 index = 0; index < block.cells.size(); ++index) {
        if (!block.instruction_slot(index)) continue;
        const auto &cell = block.cells[index];
        if (ci_limited_relative_branch(cell) &&
            (block.region_data() || index + 1 != block.instruction_count ||
             (!(block.mode & 1u) && cell.osize32))) continue;
        decoded_cell_build build{};
        static_cast<decoded_cell &>(build) = cell;
        build.subop = (cell.modrm >> 3) & 7;
        build.force_checked = false;
        const auto direct = resolve_limited_cs_interior_exec(build);
        if (!direct) continue;
        if (memcmp(static_cast<const decoded_cell *>(&build), &cell, sizeof(cell))) {
            fprintf(stderr, "[x86] fatal: limited-CS fast selection changed cell shape at +%u\n",
                    cell.pc_offset);
            abort();
        }
        binding.limited_cs_cells.push_back({index, cell.exec, direct});
    }
    binding.limited_cs_eligible = !binding.limited_cs_cells.empty();
    if (!binding.limited_cs_eligible || block.region_data() || !block.instruction_count)
        return;
    const auto &tail = block.cells[block.instruction_count - 1];
    if (!ci_limited_relative_branch(tail) || tail.has_lock ||
        (!(block.mode & 1u) && tail.osize32)) return;
    const bool short_disp = (tail.opcode >= 0x70 && tail.opcode <= 0x7F) ||
                            (tail.opcode >= 0xE0 && tail.opcode <= 0xE3) ||
                            tail.opcode == 0xEB;
    const i32 displacement = short_disp ? static_cast<i8>(tail.immediate0) :
                             tail.osize32 ? static_cast<i32>(tail.immediate0) :
                                             static_cast<i16>(tail.immediate0);
    binding.limited_cs_branch_delta = u32(tail.pc_offset) + u32(tail.length) +
                                      static_cast<u32>(displacement);
    binding.limited_cs_branch_mask = tail.osize32 ? UINT32_MAX : UINT16_MAX;
}

template<variants V>
void core<V>::set_limited_cs_policy(decoded_block &block, bool interior) {
    if (!(block.mode & 0x80u) || !block.extra_sources) return;
    auto &binding = *block.extra_sources;
    interior &= binding.limited_cs_eligible;
    if (binding.limited_cs_bound == interior) return;
    const bool checked = binding.ci_checked_bound;
    if (checked) set_ci_checked_policy(block, false);
    for (const auto &candidate : binding.limited_cs_cells) {
        auto &cell = block.cells[candidate.index];
        if (cell.prefix_cycles & (decoded_cell_checked_write | decoded_cell_checked_memory))
            cell.exec = checked_ci_cell_exec(cell, block.mode);
        else cell.exec = interior ? candidate.direct : candidate.generic;
    }
    binding.limited_cs_bound = interior;
    if (checked) set_ci_checked_policy(block, true);
    else refresh_ci_dispatch_entries(block);
}

template<variants V>
bool core<V>::limited_cs_interior_proven(const decoded_block &block) const {
    if (!(block.mode & 0x80u) || !block.extra_sources ||
        !block.extra_sources->limited_cs_eligible || !block.byte_span ||
        !block.instruction_count) return false;
    const u64 ip = segd[SEG_CS].db ? regs.EIP : regs.IP;
    if (block.start_linear != segd[SEG_CS].base + static_cast<u32>(ip)) return false;
    const u64 end = ip + block.byte_span;
    if (end > segd[SEG_CS].limit || (!segd[SEG_CS].db && end > UINT16_MAX))
        return false;
    const auto &binding = *block.extra_sources;
    if (!binding.limited_cs_branch_mask) return true;
    const u32 target = (static_cast<u32>(ip) + binding.limited_cs_branch_delta) &
                       binding.limited_cs_branch_mask;
    return target <= segd[SEG_CS].limit;
}

template<variants V>
void core<V>::promote_ci_checked_memory(decoded_block &block, u32 index) {
    assert(block.instruction_slot(index));
    auto &cell = block.cells[index];
    cell.prefix_cycles |= decoded_cell_checked_memory;
    cell.exec = checked_ci_cell_exec(cell, block.mode);
}

template<variants V>
void core<V>::promote_ci_checked_write(decoded_block &block, u32 index) {
    assert(block.instruction_slot(index));
    auto &cell = block.cells[index];
    if (cell.prefix_cycles & decoded_cell_checked_write) return;
    cell.prefix_cycles |= decoded_cell_checked_write;
    cell.exec = checked_ci_cell_exec(cell, block.mode);
}

template<variants V>
void core<V>::demote_ci_checked(decoded_block &block, u32 index) {
    assert(block.instruction_slot(index));
    auto &cell = block.cells[index];
    constexpr u32 learned = decoded_cell_checked_memory | decoded_cell_checked_write;
    if (!(cell.prefix_cycles & learned) || cell.exec == &core::cached_deferred_fetch) return;
    cell.prefix_cycles &= ~learned;
    u64 required = 0;
    cached_insfunc raw = reselect_ci_cell_exec(cell, block.mode, false, required);
    if (block.extra_sources)
        for (const auto &candidate : block.extra_sources->limited_cs_cells)
            if (candidate.index == index)
                raw = block.extra_sources->limited_cs_bound ? candidate.direct : candidate.generic;
    block.ci_required_mask |= required;
    if (block.ci_checked_bound()) block.extra_sources->ci_raw_exec.emplace_back(index, raw);
    else cell.exec = raw;
}

template<variants V>
void core<V>::set_ci_checked_policy(decoded_block &block, bool checked) {
    if (block.ci_checked_bound() == checked) return;
    if (!block.extra_sources)
        block.extra_sources = std::make_unique<typename decoded_block::cold_owner_data>();
    auto &binding = *block.extra_sources;
    if (checked) {
        for (u32 index = 0; index < block.cells.size(); ++index) {
            if (!block.instruction_slot(index)) continue;
            auto &cell = block.cells[index];
            if (cell.exec == &core::cached_deferred_fetch) continue;
            const auto exec = checked_ci_cell_exec(cell, block.mode);
            if (exec == cell.exec) continue;
            binding.ci_raw_exec.emplace_back(index, cell.exec);
            cell.exec = exec;
        }
    } else {
        for (const auto &[index, exec] : binding.ci_raw_exec) {
            auto &cell = block.cells[index];
            cell.exec = (cell.prefix_cycles & (decoded_cell_checked_write | decoded_cell_checked_memory))
                ? checked_ci_cell_exec(cell, block.mode) : exec;
        }
        binding.ci_raw_exec.clear();
    }
    binding.ci_checked_bound = checked;
    refresh_ci_dispatch_entries(block);
}

template<variants V>
template<bool Prefix, bool PreferNative>
typename core<V>::cached_insfunc core<V>::select_ci_block_entry(const decoded_block &block) const {
#if defined(EMUSYNE_X64_PARA)
    if constexpr (!PreferNative)
        if (native_para_first_execution && native_state && block.native_family &&
            !block.native_live)
            return select_ci_block_entry<Prefix, true>(block);
#endif
    if constexpr (Prefix)
        if (!cached_block_fetch_proven(block) ||
            (((block.mode >> 3) & 3u) != 3 &&
             !(host_mmu_supervisor_windows() && ((block.mode >> 3) & 3u) == 0)))
            return &core::template cached_block_fetch_prefix_entry<PreferNative>;
    const auto select = [&]<bool LimitedCs, bool Checked, bool Guard,
                            bool Region>() -> cached_insfunc {
        if constexpr (Prefix) {
            if (native_state && block.native_family && !block.native_live)
                return &core::template cached_block_prefix_entry<PreferNative, Guard,
                    Region, Checked, true, LimitedCs>;
            return &core::template cached_block_prefix_entry<PreferNative, Guard,
                Region, Checked, false, LimitedCs>;
        }
        return &core::template cached_block_tier_entry<PreferNative, Guard,
            Region, Checked, LimitedCs>;
    };
    const auto policy = [&]<bool LimitedCs, bool Checked>() {
        if (block.region_data())
            return block.ci_required_mask ? select.template operator()<LimitedCs, Checked, true, true>()
                                          : select.template operator()<LimitedCs, Checked, false, true>();
        return block.ci_required_mask ? select.template operator()<LimitedCs, Checked, true, false>()
                                      : select.template operator()<LimitedCs, Checked, false, false>();
    };
    if constexpr (!PreferNative) {
        if ((block.mode & 0x80u) && block.extra_sources &&
            block.extra_sources->limited_cs_eligible)
            return block.ci_checked_bound() ? policy.template operator()<true, true>()
                                            : policy.template operator()<true, false>();
    }
    return block.ci_checked_bound() ? policy.template operator()<false, true>()
                                    : policy.template operator()<false, false>();
}

template<variants V>
void core<V>::refresh_ci_dispatch_entries(decoded_block &block) {
    block.ci_dispatch.exec = select_ci_block_entry<false, false>(block);
    block.ci_dispatch.owner = &block;
    block.jit_dispatch.exec = select_ci_block_entry<false, true>(block);
    block.jit_dispatch.owner = &block;
    native_refresh_ci_callable(block);
}

template<variants V>
void core<V>::finalize_cached_block(decoded_block &block, bool first_build) {
    block.ci_hot_qualified = false;
    set_ci_checked_policy(block, false);
    set_limited_cs_policy(block, false);
    collect_limited_cs_cells(block);
    block.valid = true;
    if (block.no_host_mmu) {
        mark_ci_checked_memory(block);
        set_ci_checked_policy(block, true);
    }
    refresh_ci_dispatch_entries(block);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (first_build && block_hotness_enabled) block.hotness = 1;

#endif
    if (first_build && native_state) native_attach(block);
    refresh_ci_dispatch_entries(block);
}

template<variants V>
void core<V>::compile_pending_cached_block() {
    decoded_block *block = pending_decode_block;
    if (!block) return;
    pending_decode_block = nullptr;
    const host_work_scope work(*this);
    const auto drop_pending = [this]() { discard_pending_persistent_block(); };
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile) [[unlikely]] ci_profile->pending_block_builds++;
#endif


    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const u32 offset = cs32 ? regs.EIP : regs.IP;
    span_chk(SEG_CS, offset, 1);
    const u32 linear = phys(SEG_CS, offset);
    const u32 physical = xlate(linear, false);

    d.fetch_linear_page = linear & 0xFFFFF000u;
    d.fetch_physical_page = physical & 0xFFFFF000u;
    d.fetch_phys_valid = true;

    if (physical != block->physical_start) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->pending_block_physical_misses++;
#endif

        drop_pending();
        return;
    }
    if (compile_cached_block(
            *block, regs.EIP, d.fetch_linear_page, d.fetch_physical_page)) {
        const u64 key = persistent_block_key(
            block->physical_start, block->start_linear, block->mode,
            physical_block_cache_enabled ? 0u : block->mapping_epoch);
        decoded_block *published = pending_persistent_block;
        persistent_index.emplace(key, published);
        persistent_current[key] = published;
        ++persistent_block_count;
        pending_persistent_block = nullptr;
        persistent_front_cache[
            cached_block_slot_hash(published->physical_start, published->mode) &
            (persistent_front_cache_size - 1)] = published;
        active_cached_block = published;
        native_publish_dispatch(*published);
        if (ahead.noting && !ahead.making && (published->mode & 0x1fu) == 3)
            ahead.met_in_play({published->start_linear, code_check_at(published->physical_start), ahead.frame});
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->pending_block_successes++;
#endif

    } else {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->pending_block_compile_failures++;
            const u32 page_tail = 0xFFFu - (block->physical_start & 0xFFFu);
            ci_profile->pending_block_failure_page_tail[std::min(page_tail, 15u)]++;
        }
#endif

        drop_pending();
    }
}
