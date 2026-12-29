template<variants V>
bool core<V>::decode_cached_instruction(
    u32 instruction_eip, decoded_cell_build &cell,
    u32 validated_linear_page, u32 validated_physical_page,
    std::array<u32, 15> &physical_bytes, std::array<u8, 15> &code_bytes,
    bool speculative) {
    cell = {};
    cell.seg_override = -1;
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    cell.osize32 = cs32;
    cell.asize32 = cs32;
    const u32 instruction_linear =
        segd[SEG_CS].base + (cs32 ? instruction_eip : static_cast<u16>(instruction_eip));
    const u32 instruction_page = instruction_linear & 0xFFFFF000u;
    if (((instruction_page - validated_linear_page) >> 12) >= cached_decode_source_limit)
        return false;
    const u32 max_length = traits::isa386 ? 15u : traits::isa286 ? 10u : 15u;
    u32 fetched_page = validated_linear_page;
    u32 fetched_physical_page = validated_physical_page;

    const auto read_code = [&](u8 &value) -> bool {
        if (cell.length >= max_length || cell.length >= physical_bytes.size()) {
            cell.deferred_fetch = speculative;
            if constexpr (traits::isa286) { if (!speculative) fault(13); }
            return false;
        }
        const u32 offset =
            cs32 ? instruction_eip + cell.length
                 : static_cast<u16>(instruction_eip + cell.length);
        if (!cs32 && cell.length && offset == 0) {
            cell.deferred_fetch = speculative;
            if constexpr (traits::isa286) { if (!speculative) fault(13); }
            return false;
        }
        if (traits::isa286 && offset > segd[SEG_CS].limit) {
            if (speculative) { cell.deferred_fetch = true; return false; }
            fault(13);
        }
        const u32 linear = segd[SEG_CS].base + offset;
        const u32 linear_page = linear & 0xFFFFF000u;
        if (linear_page != fetched_page) {
            if (((linear_page - validated_linear_page) >> 12) >= cached_decode_source_limit)
                return false;
            if (speculative && !can_translate_fetch(linear)) {
                cell.deferred_fetch = true;
                return false;
            }
            fetched_physical_page = translate_fetch(linear) & ~0xFFFu;
            fetched_page = linear_page;
        }
        const u32 physical = fetched_physical_page | (linear & 0xFFFu);
        const u8 *ram = ram_at(physical, 1);
        physical_bytes[cell.length] = physical;
        code_bytes[cell.length] = value = ram ? *ram : read8(bus_ptr, physical);
        cell.length++;
        return true;
    };

    return decode_cached_instruction_bytes(instruction_linear, cell, read_code);
}

template<variants V>
bool core<V>::decode_region_instruction(
    u32 instruction_eip, decoded_cell_build &cell, const region::snapshot &source,
    std::array<u32, 15> &physical_bytes, std::array<u8, 15> &code_bytes) {
    cell = {};
    cell.seg_override = -1;
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    cell.osize32 = cell.asize32 = cs32;
    if (!source.valid()) return false;
    const u32 max_length = traits::isa286 && !traits::isa386 ? 10u : 15u;
    const auto read_code = [&](u8 &value) -> bool {
        const u32 offset = cs32 ? instruction_eip + cell.length
                               : static_cast<u16>(instruction_eip + cell.length);
        if (cell.length >= max_length ||
            (!cs32 && cell.length && !offset) ||
            (traits::isa286 && offset > segd[SEG_CS].limit) ||
            !source.read(segd[SEG_CS].base + offset, value, physical_bytes[cell.length])) {
            cell.deferred_fetch = true;
            return false;
        }
        code_bytes[cell.length++] = value;
        return true;
    };
    return decode_cached_instruction_bytes(
        segd[SEG_CS].base + (cs32 ? instruction_eip : static_cast<u16>(instruction_eip)),
        cell, read_code);
}

template<variants V>
template<class ReadCode>
bool core<V>::decode_cached_instruction_bytes(u32 instruction_linear, decoded_cell_build &cell,
                                               ReadCode &&read_code) {
    const bool cs32 = traits::isa386 && segd[SEG_CS].db;
    const auto read_value = [&](u32 width, u32 &value) -> bool {
        value = 0;
        for (u32 n = 0; n < width; n++) {
            u8 byte;
            if (!read_code(byte)) return false;
            value |= static_cast<u32>(byte) << (n * 8);
        }
        return true;
    };

    const auto append_immediate = [&](u32 width) -> bool {
        u32 value;
        if (!read_value(width, value)) return false;
        const u32 index = cell.immediate_count++;
        if (index == 0) {
            cell.immediate0 = value;
            return true;
        }
        if (index != 1 || cell.has_ea) return false;
        cell.ea.displacement = static_cast<i32>(value);
        return true;
    };

    const auto decode_modrm = [&](bool decode_ea) -> bool {
        u8 modrm;
        if (!read_code(modrm)) return false;
        cell.has_modrm = true;
        cell.modrm = modrm;
        cell.subop = (modrm >> 3) & 7;
        if (!decode_ea) return true;

        cell.has_ea = true;
        const u32 mod = modrm >> 6;
        const u32 rm = modrm & 7;
        cell.ea.address32 = cell.asize32;
        cell.ea.is_reg = mod == 3;
        if (mod == 3) return true;

        u32 displacement;
        if (cell.asize32) {
            u32 base = rm;
            bool has_base = true;
            if (rm == 4) {
                u8 sib;
                if (!read_code(sib)) return false;
                const u32 scale = sib >> 6;
                const u32 index = (sib >> 3) & 7;
                base = sib & 7;
                cell.ea.index = index == 4 ? 0xFF : static_cast<u8>(index);
                cell.ea.scale = static_cast<u8>(scale);
                cell.ea.undefined_sib = index == 4 && scale;
                if (base == 5 && mod == 0) {
                    if (!read_value(4, displacement)) return false;
                    cell.ea.displacement = static_cast<i32>(displacement);
                    has_base = false;
                }
            } else if (rm == 5 && mod == 0) {
                if (!read_value(4, displacement)) return false;
                cell.ea.displacement = static_cast<i32>(displacement);
                has_base = false;
            }
            if (has_base) {
                cell.ea.base = static_cast<u8>(base);
                if (base == 4 || base == 5) cell.ea.default_seg = SEG_SS;
            }
            if (mod == 1) {
                if (!read_value(1, displacement)) return false;
                cell.ea.displacement = sign_extend<8>(displacement);
            } else if (mod == 2) {
                if (!read_value(4, displacement)) return false;
                cell.ea.displacement = static_cast<i32>(displacement);
            }
            return true;
        }

        switch (rm) {
            case 0: cell.ea.base = 3; cell.ea.index = 6; break; // BX+SI
            case 1: cell.ea.base = 3; cell.ea.index = 7; break; // BX+DI
            case 2: cell.ea.base = 5; cell.ea.index = 6; cell.ea.default_seg = SEG_SS; break;
            case 3: cell.ea.base = 5; cell.ea.index = 7; cell.ea.default_seg = SEG_SS; break;
            case 4: cell.ea.base = 6; break;
            case 5: cell.ea.base = 7; break;
            case 6:
                if (mod == 0) {
                    if (!read_value(2, displacement)) return false;
                    cell.ea.displacement = static_cast<i16>(displacement);
                } else {
                    cell.ea.base = 5;
                    cell.ea.default_seg = SEG_SS;
                }
                break;
            case 7: cell.ea.base = 3; break;
        }
        if (mod == 1) {
            if (!read_value(1, displacement)) return false;
            cell.ea.displacement = sign_extend<8>(displacement);
        } else if (mod == 2) {
            if (!read_value(2, displacement)) return false;
            cell.ea.displacement = static_cast<i16>(displacement);
        }
        return true;
    };

    for (;;) {
        u8 opcode;
        if (!read_code(opcode)) return false;
        if (opcode == 0x26) { cell.seg_override = SEG_ES; cell.prefix_cycles += 2; continue; }
        if (opcode == 0x2E) { cell.seg_override = SEG_CS; cell.prefix_cycles += 2; continue; }
        if (opcode == 0x36) { cell.seg_override = SEG_SS; cell.prefix_cycles += 2; continue; }
        if (opcode == 0x3E) { cell.seg_override = SEG_DS; cell.prefix_cycles += 2; continue; }
        if (opcode == 0xF0 || (opcode == 0xF1 && !traits::isa386)) { // F1 is INT1 on 386+
            cell.has_lock = true;
            cell.prefix_cycles += 2;
            continue;
        }
        if constexpr (traits::isa386) {
            if (opcode == 0x66) { cell.osize32 = !cs32; cell.prefix_cycles += 2; continue; }
            if (opcode == 0x67) { cell.asize32 = !cs32; cell.prefix_cycles += 2; continue; }
            if (opcode == 0x64) { cell.seg_override = SEG_FS; cell.prefix_cycles += 2; continue; }
            if (opcode == 0x65) { cell.seg_override = SEG_GS; cell.prefix_cycles += 2; continue; }
        }
        if (opcode == 0xF2 || opcode == 0xF3) {
            cell.rep = opcode;
            cell.prefix_cycles += 2;
            continue;
        }
        cell.opcode = opcode;
        break;
    }

    if (cell.opcode == 0x0F && traits::isa286) {
        if (!read_code(cell.opcode2)) return false;
        const u8 op2 = cell.opcode2;
        bool full_modrm =
            op2 <= 0x03 || (op2 >= 0x90 && op2 <= 0x9F) ||
            op2 == 0xA3 || op2 == 0xA4 || op2 == 0xA5 ||
            op2 == 0xAB || op2 == 0xAC || op2 == 0xAD || op2 == 0xAF ||
            op2 == 0xB0 || op2 == 0xB1 || op2 == 0xB2 || op2 == 0xB3 ||
            op2 == 0xB4 || op2 == 0xB5 || op2 == 0xB6 || op2 == 0xB7 ||
            op2 == 0xBA || op2 == 0xBB || op2 == 0xBC || op2 == 0xBD ||
            op2 == 0xBE || op2 == 0xBF || op2 == 0xC0 || op2 == 0xC1 ||
            op2 == 0xC7;
        if constexpr (traits::isa686)
            full_modrm |= (op2 >= 0x40 && op2 <= 0x4F) || p6_hint_nop_0f(op2);
        if constexpr (traits::isa_mmx) {
            full_modrm |= original_mmx_modrm_0f(op2);
            // The P6 takes no notice of 66 before an MMX instruction: Dr. Muto adds colors with such a MOVD, PADDUSB
            // and MOVD, then EMMS.
            if (original_mmx_0f(op2)) cell.osize32 = cs32;
        }
        if constexpr (traits::isa_fxsr)
            full_modrm |= op2 == 0xAE;
        if constexpr (traits::isa_sse) {
            full_modrm |= katmai_simd_0f(op2);
        }
        const bool raw_modrm = op2 >= 0x20 && op2 <= 0x23;
        if (full_modrm && !decode_modrm(true)) return false;
        if (raw_modrm && !decode_modrm(false)) return false;
        if (op2 >= 0x80 && op2 <= 0x8F) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (op2 == 0xFF) {
            // 0F FF is architecturally #UD.
            const u32 opcode2_linear = instruction_linear + cell.length - 1;
            const u32 third_linear = opcode2_linear + 1;
            native_hypercall_header header{};
            memcpy(&header, hypercall_acceleration.bytes.data(), sizeof(header));
            const u32 callsite = opcode2_linear - 1;
            const bool registered_callsite =
                header.registered && callsite >= header.image_base &&
                callsite - header.image_base < header.image_size;
            if ((opcode2_linear >> 12) == (third_linear >> 12) || registered_callsite) {
                if (!append_immediate(1)) return false;
            } else {
                cell.immediate0 |= decoded_hypercall_two_byte_ud;
            }
        } else if (op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA ||
                   (traits::isa_mmx && op2 >= 0x71 && op2 <= 0x73) ||
                   (traits::isa_sse && (op2 == 0x70 || op2 == 0xC2 ||
                                        op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6))) {
            if (!append_immediate(1)) return false;
        }
    } else {
        const u8 op = cell.opcode;
        const bool aliased_jcc = !traits::isa186 && op >= 0x60 && op <= 0x6F;
        const bool aliased_ret = !traits::isa186 && (op == 0xC0 || op == 0xC1);
        if (takes_modrm[op] && !aliased_jcc && !aliased_ret && !decode_modrm(true))
            return false;
        if (op < 0x40) {
            const u32 form = op & 7;
            if (form == 4 && !append_immediate(1)) return false;
            if (form == 5 && !append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (!traits::isa186 && op >= 0x60 && op <= 0x7F) {
            if (!append_immediate(1)) return false;
        } else if (traits::isa186 && (op == 0x68 || op == 0x69)) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (traits::isa186 && (op == 0x6A || op == 0x6B)) {
            if (!append_immediate(1)) return false;
        } else if (op >= 0x70 && op <= 0x7F) {
            if (!append_immediate(1)) return false;
        } else if (op == 0x80 || op == 0x82 || op == 0x83) {
            if (!append_immediate(1)) return false;
        } else if (op == 0x81) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (op == 0x9A || op == 0xEA) {
            if (!append_immediate(cell.osize32 ? 4 : 2) || !append_immediate(2)) return false;
        } else if (op >= 0xA0 && op <= 0xA3) {
            if (!append_immediate(cell.asize32 ? 4 : 2)) return false;
        } else if (op == 0xA8) {
            if (!append_immediate(1)) return false;
        } else if (op == 0xA9) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (op >= 0xB0 && op <= 0xB7) {
            if (!append_immediate(1)) return false;
        } else if (op >= 0xB8 && op <= 0xBF) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if ((op == 0xC0 || op == 0xC1) && traits::isa186) {
            if (!append_immediate(1)) return false;
        } else if ((op == 0xC0 && !traits::isa186) || op == 0xC2 || op == 0xCA) {
            if (!append_immediate(2)) return false;
        } else if (op == 0xC6) {
            if (!append_immediate(1)) return false;
        } else if (op == 0xC7) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if (op == 0xC8) {
            if constexpr (traits::isa186) {
                if (!append_immediate(2) || !append_immediate(1)) return false;
            } else if (!append_immediate(2)) {
                return false;
            }
        } else if (op == 0xCD || op == 0xD4 || op == 0xD5 ||
                   (op >= 0xE0 && op <= 0xE7) || op == 0xEB) {
            if (!append_immediate(1)) return false;
        } else if (op == 0xE8 || op == 0xE9) {
            if (!append_immediate(cell.osize32 ? 4 : 2)) return false;
        } else if ((op == 0xF6 || op == 0xF7) && cell.subop <= 1) {
            // subop 0 and 1 are both TEST r/m, imm: the /1 encoding is the undocumented
            // duplicate that real hardware decodes identically to /0.
            if (!append_immediate(op == 0xF6 ? 1 : cell.osize32 ? 4 : 2)) return false;
        }
    }

    const auto saved_decode = d;
    d.opcode = cell.opcode;
    d.opcode2 = cell.opcode2;
    d.modrm = cell.modrm;
    d.osize32 = cell.osize32;
    d.asize32 = cell.asize32;
    d.rep = cell.rep;
    d.ea_is_reg = cell.ea.is_reg;
    u32 modeled = modeled_instruction_cycles(0);
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        // ENTER's second immediate is a five-bit nesting level.
        if (cell.opcode == 0xC8) modeled += 3 * (u32(cell.ea.displacement) & 31);
    }
    cell.modeled_cycles = static_cast<u16>(instruction_ticks(modeled));
    d = saved_decode;
    cell.exec = resolve_cell_exec(cell);
    return true;
}

template<variants V>
typename core<V>::decoded_region core<V>::discover_cached_region(
    u32 start_eip, const region::snapshot &source, region::limits budget,
    const std::vector<u32> &excluded) {
    decoded_region result;
    if (!source.valid() || !traits::isa386 || !segd[SEG_CS].db) {
        result.graph.entry_failure = region::stop::outside_policy;
        return result;
    }
    // The instructions as they are decoded, each once, and where the one at an address is.
    std::vector<decoded_region_instruction> decoded;
    struct place { u32 index{}; bool noted{}; };
    region::by_pc<place> decoded_at(64);
    decoded.reserve(std::min(budget.instructions, 32u));
    bool needs_shadow_pair = false;
    const bool para_owner = native_para_regions();
    region::by_pc<bool> lowerable(para_owner ? 64 : 0);
    const auto admit = [&](u32 pc) {
        u8 byte; u32 physical;
        if (pc < start_eip || pc > segd[SEG_CS].limit ||
            !source.read(segd[SEG_CS].base + pc, byte, physical) ||
            std::binary_search(excluded.begin(), excluded.end(), pc))
            return false;
        if (!para_owner) return true;
        const auto [admits, fresh] = lowerable.add(pc, true);
        if (fresh) {
            decoded_region_instruction probe;
            if (decode_region_instruction(pc, probe.cell, source, probe.physical_bytes, probe.code_bytes)) {
                *admits = native_region_admits_cell(probe.cell);
                decoded_at.add(pc, {static_cast<u32>(decoded.size())});
                decoded.push_back(std::move(probe)); // (for the build, which asks for it next)
            }
        }
        return *admits;
    };
    result.graph = region::build(start_eip, budget,
        [&](u32 pc) -> std::optional<region::instruction> {
            place *at = decoded_at.find(pc);
            if (!at) {
                decoded_region_instruction instruction;
                if (!decode_region_instruction(pc, instruction.cell, source,
                        instruction.physical_bytes, instruction.code_bytes)) return std::nullopt;
                at = decoded_at.add(pc, {static_cast<u32>(decoded.size())}).first;
                decoded.push_back(std::move(instruction));
            }
            auto &cell = decoded[at->index].cell;
            needs_shadow_pair |= decoded_cell_starts_interrupt_shadow(cell);
            if (!std::exchange(at->noted, true)) note_native_hypercall(segd[SEG_CS].base + pc, cell); // (it adds the call's cycles)
            const u8 op = cell.opcode, op2 = cell.opcode2;
            region::instruction node{pc, 0, cell.modeled_cycles, cell.length};
            const bool short_conditional = (op >= 0x70 && op <= 0x7F) ||
                (op >= 0xE0 && op <= 0xE3);
            const bool near_conditional = op == 0x0F && op2 >= 0x80 && op2 <= 0x8F;
            const bool jump = op == 0xE9 || op == 0xEB;
            if (cell.osize32 && !cell.has_lock &&
                (short_conditional || near_conditional || jump)) {
                const u32 displacement = short_conditional || op == 0xEB
                    ? static_cast<u32>(static_cast<i32>(static_cast<i8>(cell.immediate0)))
                    : cell.immediate0;
                node.target = pc + cell.length + displacement;
                node.kind = jump ? region::flow::jump : region::flow::conditional;
            } else if (decoded_cell_ends_block(cell,
                           (cell.immediate0 & decoded_native_hypercall_interior) != 0)) {
                node.kind = region::flow::exit;
            }
            return node;
        }, admit, instruction_ticks(1));
    if (needs_shadow_pair) {
        result.graph.entry_failure = region::stop::outside_policy;
        return result;
    }
    result.instructions.reserve(result.graph.nodes.size());
    for (const auto &node : result.graph.nodes) {
        auto &instruction = result.instructions.emplace_back(std::move(decoded[decoded_at.find(node.insn.pc)->index]));
        instruction.cell.modeled_cycles = node.insn.cycles;
    }
    if (excluded.empty() && result.graph.entry_failure == region::stop::none) {
        std::vector<region_wait_loop> loops, kept;
        const bool laps = para_owner && dynamic_timing;
        auto heads = native_region_wait_heads(result, para_owner, laps ? &loops : nullptr);
        if (!loops.empty()) {
            kept = native_region_wait_laps(result, loops, false);
            std::vector<u32> leaving;
            for (u32 pc : heads) {
                bool in_loop = false;
                for (const auto &loop : loops) in_loop |= std::find(loop.pcs.begin(), loop.pcs.end(), pc) != loop.pcs.end();
                if (!in_loop) leaving.push_back(pc);
            }
            for (const auto &loop : loops) {
                bool stays = false;
                for (const auto &lap : kept) {
                    auto a = lap.pcs, b = loop.pcs;
                    std::sort(a.begin(), a.end());
                    std::sort(b.begin(), b.end());
                    stays |= a == b;
                }
                if (!stays) leaving.insert(leaving.end(), loop.pcs.begin(), loop.pcs.end());
            }
            std::sort(leaving.begin(), leaving.end());
            leaving.erase(std::unique(leaving.begin(), leaving.end()), leaving.end());
            heads = std::move(leaving);
        }
        if (!heads.empty()) {
            auto again = discover_cached_region(start_eip, source, budget, heads);
            if (!kept.empty() && again.graph.entry_failure == region::stop::none)
                (void)native_region_wait_laps(again, kept, true);
            return again;
        }
        if (!kept.empty()) (void)native_region_wait_laps(result, kept, true);
    }
    return result;
}

template<variants V>
std::vector<region::snapshot_page> core<V>::snapshot_cached_region(
    u32 validated_linear_page, u32 validated_physical_page) const {
    assert(!((validated_linear_page | validated_physical_page) & 4095u));
    std::vector<region::snapshot_page> pages;
    const u32 limit = std::min(cached_decode_source_limit, 2u);
    pages.reserve(limit);
    for (u32 n = 0; n < limit; ++n) {
        const u64 linear = static_cast<u64>(validated_linear_page) + n * 4096u;
        if (linear > UINT32_MAX) break;
        u32 physical = validated_physical_page;
        if (n && !probe_translate_fetch<true>(static_cast<u32>(linear), physical)) break;
        const u8 *ram = ram_at(physical, 4096);
        if (!ram) break;
        auto &page = pages.emplace_back();
        page.linear = static_cast<u32>(linear);
        page.physical = physical;
        memcpy(page.bytes.data(), ram, page.bytes.size());
    }
    return pages;
}

template<variants V>
u32 core<V>::native_hypercall_flags_at(
    u32 instruction_linear, const decoded_cell &cell, u32 *cycles) const {
    if (!native_hypercall_planner || cell.opcode != 0x0F || cell.opcode2 != 0xFF ||
        cell.length < 3)
        return false;
    native_hypercall_header header{};
    memcpy(&header, hypercall_acceleration.bytes.data(), sizeof(header));
    const u32 callsite = instruction_linear + cell.length - 3;
    if (!header.registered || callsite - header.image_base >= header.image_size) return false;
    native_hypercall_plan plan{};
    if (!native_hypercall_planner(static_cast<u8>(cell.immediate0), plan)) return 0;
    if (cycles) *cycles = plan.cycles;
    if (plan.host_service) return decoded_native_hypercall_service;
    return plan.terminal ? decoded_native_hypercall_terminal : decoded_native_hypercall_interior;
}

template<variants V>
bool core<V>::decoded_cell_ends_block(const decoded_cell_build &cell,
                                      bool native_hypercall_interior) {
    const u8 op = cell.opcode;

    if (op >= 0x70 && op <= 0x7F) return true; // Jcc
    if (op >= 0xE0 && op <= 0xE3) return true; // LOOP/JCXZ
    if (op >= 0xE8 && op <= 0xEB) return true; // CALL/JMP
    switch (op) {
        case 0x07: case 0x1F: // POP Sreg
        case 0x9A: // far CALL
        case 0x9D: // POPF: may open the IRQ window or enable TF
        case 0xC2: case 0xC3: // near RET
        case 0xCA: case 0xCB: // far RET
        case 0xCC: case 0xCD: // INT3/INT
        case 0xF1: // INT1 (386+; earlier models consume F1 as a prefix)
        case 0xCE: case 0xCF: // INTO/IRET
        case 0xC4: case 0xC5: // LES/LDS
        case 0xF4: // HLT
            return true;
        case 0x17: // POP SS
        case 0xFB: // STI
            return false;
        case 0x8E: { // MOV Sreg
            const u8 segment = (cell.modrm >> 3) & 7;
            return (traits::isa386 ? segment : segment & 3) != SEG_SS;
        }
        case 0xFF:
            return cell.subop >= 2 && cell.subop <= 5; // indirect CALL/JMP
        default:
            break;
    }

    if constexpr (!traits::isa286) {
        // Encodings which became different instructions on the 186/286.
        if ((op >= 0x60 && op <= 0x6F) || op == 0x0F ||
            op == 0xC0 || op == 0xC1 || op == 0xC8 || op == 0xC9)
            return true;
    }

    if (op != 0x0F) return false;
    const u8 op2 = cell.opcode2;
    if (op2 >= 0x80 && op2 <= 0x8F) return true; // near Jcc
    switch (op2) {
        case 0x00: // descriptor/task-register operations
        case 0x05: // LOADALL on the 286 / reserved system operation
        case 0x06: // CLTS changes CR0
        case 0x07: // LOADALL on the 386 / reserved system operation
        case 0x22: // MOV to CR
        case 0xA1: case 0xA9: // POP FS/GS
        case 0x34: // SYSENTER changes privilege, segments, stack and PC
        case 0x35: // SYSEXIT changes privilege, segments, stack and PC
        case 0xAA: // RSM
        case 0xB2: case 0xB4: case 0xB5: // LSS/LFS/LGS
            return true;
        case 0xFF:
            return !native_hypercall_interior;
        case 0x01:
            // LMSW changes CR0; INVLPG changes the translation regime.
            return cell.subop == 6 || cell.subop == 7;
        default:
            return false;
    }
}

template<variants V>
bool core<V>::decoded_block_self_loop(const decoded_cell *cells, u32 count) {
    if (!count) return false;
    const decoded_cell &last = cells[count - 1];
    const u8 op = last.opcode;
    i64 relative;
    if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || (op >= 0xE0 && op <= 0xE3))
        relative = static_cast<i8>(last.immediate0);
    else if (op == 0xE9 || (op == 0x0F && last.opcode2 >= 0x80 && last.opcode2 <= 0x8F))
        relative = last.osize32 ? static_cast<i64>(static_cast<i32>(last.immediate0))
                                : static_cast<i64>(static_cast<i16>(last.immediate0));
    else return false;
    i64 length = 0;
    for (u32 n = 0; n < count; n++) {
        const decoded_cell &cell = cells[n];
        const u8 o = cell.opcode;
        const bool string = (o >= 0x6C && o <= 0x6F) || (o >= 0xA4 && o <= 0xA7) ||
                            (o >= 0xAA && o <= 0xAF);
        if ((cell.rep && string) || (o >= 0xD8 && o <= 0xDF) || o == 0x9B ||
            (o == 0x0F && (cell.opcode2 == 0xAE || cell.opcode2 == 0x77 || cell.opcode2 == 0xFF)) ||
            decoded_cell_may_set_synchronous_exit(cell) ||
            decoded_cell_starts_interrupt_shadow(cell) ||
            (cell.prefix_cycles & decoded_cell_shadow_successor))
            return false;
        length += cell.length;
    }
    return length + relative == 0;
}

template<variants V>
bool core<V>::decoded_cell_starts_interrupt_shadow(const decoded_cell &cell) {
    if (cell.opcode == 0x17 || cell.opcode == 0xFB) return true;
    if (cell.opcode != 0x8E) return false;
    const u8 segment = (cell.modrm >> 3) & 7;
    return (traits::isa386 ? segment : segment & 3) == SEG_SS;
}

template<variants V>
bool core<V>::decoded_cell_para_state_terminal(const decoded_cell &cell) {
    // Data/stack segment loads and POPF never change CS, CPL, paging or the fetch stream.
    switch (cell.opcode) {
        case 0x07: case 0x1F: // POP ES/DS
        case 0x9D: // POPF
        case 0xC4: case 0xC5: // LES/LDS
            return true;
        case 0x8E: { // MOV Sreg: never CS
            const u8 segment = (cell.modrm >> 3) & 7;
            return segment < 6 && segment != SEG_CS;
        }
        case 0x0F:
            return cell.opcode2 == 0xA1 || cell.opcode2 == 0xA9 || // POP FS/GS
                   cell.opcode2 == 0xB2 || cell.opcode2 == 0xB4 || cell.opcode2 == 0xB5; // LSS/LFS/LGS
        default:
            return false;
    }
}

template<variants V>
bool core<V>::decoded_cell_may_set_synchronous_exit(
    const decoded_cell &cell, bool native_hypercall_interior) {
    const u8 op = cell.opcode;
    switch (op) {
        case 0x9A: // far CALL may task-switch and restore flags
        case 0x9D: // POPF may enable TF
        case 0xCC: case 0xCD: case 0xCE: // software interrupt / INTO
        case 0xF1: // INT1
        case 0xCF: // IRET may task-switch or restore TF
        case 0xEA: // far JMP may task-switch and restore flags
        case 0xF4: // HLT
            return true;
        case 0xFF:
            // Indirect far CALL/JMP may task-switch; near transfers cannot change these states.
            return ((cell.modrm >> 3) & 7) == 3 || ((cell.modrm >> 3) & 7) == 5;
        default:
            break;
    }

    if (op != 0x0F) return false;
    switch (cell.opcode2) {
        case 0x05: // LOADALL on the 286 / reserved system operation
        case 0x07: // LOADALL on the 386 / reserved system operation
        case 0x34: // SYSENTER changes privilege, segments, stack and PC
        case 0x35: // SYSEXIT changes privilege, segments, stack and PC
        case 0xAA: // RSM
            return true;
        case 0xFF:
            return !native_hypercall_interior &&
                   !(cell.immediate0 & decoded_native_hypercall_terminal);
        default:
            // LSS creates no interrupt shadow, unlike MOV/POP SS.
            return false;
    }
}
