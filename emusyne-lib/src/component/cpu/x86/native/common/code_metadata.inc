
    static void note_code(state *st, void *addr, size_t ctx_index, size_t len = 0) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
        if (!a || ctx_index >= state::CTX_MAX) return;
        uintptr_t lo = st->code_lo[ctx_index].load(std::memory_order_relaxed);
        while ((!lo || a < lo) &&
               !st->code_lo[ctx_index].compare_exchange_weak(
                   lo, a, std::memory_order_release, std::memory_order_relaxed)) {}
        const uintptr_t end = a + len;
        uintptr_t hi = st->code_hi[ctx_index].load(std::memory_order_relaxed);
        while (end > hi &&
               !st->code_hi[ctx_index].compare_exchange_weak(
                   hi, end, std::memory_order_release, std::memory_order_relaxed)) {}
    }
    struct machine_marker_sink {
        native_block *fault_block{};
#if defined(PC_CI_RUNTIME_PROFILES)
        std::vector<profile_marker> *profile_markers{};
#endif
    };
    static u16 capture_memory_access(native_block &nb, MIR_insn_t insn) {
        if (!insn) return UINT16_MAX;
        if (insn->nops != 2 ||
            (insn->code != MIR_MOV && insn->code != MIR_FMOV && insn->code != MIR_DMOV &&
             insn->code != MIR_VMOV))
            return UINT16_MAX;
        const bool store = insn->ops[0].mode == MIR_OP_VAR_MEM;
        const MIR_op_t memory = insn->ops[store ? 0 : 1];
        if (memory.mode != MIR_OP_VAR_MEM) return UINT16_MAX;
        const auto &mem = memory.u.var_mem;
        if (mem.base >= 31 || (mem.index != MIR_NON_VAR && mem.index >= 31))
            return UINT16_MAX;
        memory_access_recipe recipe{};
        recipe.displacement = mem.disp;
        recipe.base = static_cast<u16>(mem.base);
        recipe.index = mem.index == MIR_NON_VAR ? UINT16_MAX : static_cast<u16>(mem.index);
        recipe.scale = mem.scale;
        recipe.store = store;
        switch (mem.type) {
            case MIR_T_I8: case MIR_T_U8: recipe.size = 1; break;
            case MIR_T_I16: case MIR_T_U16: recipe.size = 2; break;
            case MIR_T_I32: case MIR_T_U32: case MIR_T_F: recipe.size = 4; break;
            case MIR_T_I64: case MIR_T_U64: case MIR_T_D: recipe.size = 8; break;
            case MIR_T_V128: recipe.size = 16; break;
            default: return UINT16_MAX;
        }
        if (store) {
            const MIR_op_t value = insn->ops[1];
            if (value.mode == MIR_OP_VAR && value.u.var < 64) {
                recipe.value_register = static_cast<u8>(value.u.var);
            } else if (value.mode == MIR_OP_INT || value.mode == MIR_OP_UINT) {
                recipe.constant_value = true;
                recipe.constant = value.mode == MIR_OP_INT
                    ? static_cast<u64>(value.u.i) : value.u.u;
            } else {
                return UINT16_MAX;
            }
        }
        for (size_t n = 0; n < nb.memory_access_recipes.size(); ++n)
            if (nb.memory_access_recipes[n] == recipe) return static_cast<u16>(n);
        if (nb.memory_access_recipes.size() >= UINT16_MAX) return UINT16_MAX;
        const u16 index = static_cast<u16>(nb.memory_access_recipes.size());
        nb.memory_access_recipes.push_back(recipe);
        return index;
    }

    static bool decode_memory_access(const memory_access_recipe &recipe,
                                     const u64 *host_gprs, const u64 *host_vregs,
                                     host_fault::access &out) {
        out = {};
        if (!host_gprs || !recipe.size || (recipe.size > 8 && recipe.size != 16) ||
            recipe.base >= 31 || (recipe.index != UINT16_MAX && recipe.index >= 31))
            return false;
        host_fault::access access{};
        access.address = host_gprs[recipe.base] + static_cast<u64>(recipe.displacement);
        if (recipe.index != UINT16_MAX)
            access.address += host_gprs[recipe.index] * recipe.scale;
        access.size = recipe.size;
        access.store = recipe.store;
        if (access.store && recipe.size == 16 && recipe.value_register >= 32) {
            if (recipe.value_register >= 64 || !host_vregs) return false;
            for (u32 half = 0; half < 2; ++half) {
                const u64 value = host_vregs[recipe.value_register - 32 + half * 32];
                for (u32 n = 0; n < 8; ++n)
                    access.bytes[half * 8 + n] = static_cast<u8>(value >> (n * 8));
            }
        } else if (access.store && recipe.size == 16) {
            // An STP pair: the low eight bytes, then the high eight.
            if (recipe.value_register >= 31 || recipe.value_register2 >= 31) return false;
            for (u32 half = 0; half < 2; ++half) {
                const u64 value =
                    host_gprs[half ? recipe.value_register2 : recipe.value_register];
                for (u32 n = 0; n < 8; ++n)
                    access.bytes[half * 8 + n] = static_cast<u8>(value >> (n * 8));
            }
        } else if (access.store) {
            u64 value{};
            if (recipe.constant_value) value = recipe.constant;
            else if (recipe.value_register < 31) value = host_gprs[recipe.value_register];
            else if (recipe.value_register == 31) value = 0; // AArch64 ZR as a value
            else if (recipe.value_register < 64 && host_vregs)
                value = host_vregs[recipe.value_register - 32];
            else return false;
            for (u32 n = 0; n < access.size; ++n)
                access.bytes[n] = static_cast<u8>(value >> (n * 8));
        }
        out = access;
        return true;
    }

    static void note_machine_marker(void *opaque, uint64_t id, size_t offset,
                                    MIR_reg_t base_reg, MIR_insn_t marker_insn) {
        auto *sink = static_cast<machine_marker_sink *>(opaque);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (id & PROFILE_MARKER_BIT) {
            if (!sink->profile_markers) return;
            const u64 payload = id & ~PROFILE_MARKER_BIT;
            sink->profile_markers->push_back(
                {offset, static_cast<u32>(payload >> 32), static_cast<u32>(payload)});
            return;
        }
#endif
        native_block *nb = sink->fault_block;
        if (!nb || id >= nb->fault_sites.size()) return;
        if (marker_insn && marker_insn->code == MIR_USE && marker_insn->nops >= 2) {
            const MIR_op_t tag = marker_insn->ops[0];
            const bool reconstruction_marker =
                (tag.mode == MIR_OP_UINT && tag.u.u == MIR_USE_CODE_MARKER) ||
                (tag.mode == MIR_OP_INT &&
                 static_cast<u64>(tag.u.i) == MIR_USE_CODE_MARKER);
            if (reconstruction_marker) {
                reconstruction_recipe recipe{};
                const size_t count = marker_insn->nops - 2;
                if (!count || count > RECONSTRUCTION_LOCATION_MAX) return;
                recipe.count = static_cast<u8>(count);
                for (size_t n = 0; n < count; n++) {
                    const MIR_op_t op = marker_insn->ops[n + 2];
                    reconstruction_location &location = recipe.location[n];
                    if (op.mode == MIR_OP_REG || op.mode == MIR_OP_VAR) {
                        const MIR_reg_t hreg = op.mode == MIR_OP_REG ? op.u.reg : op.u.var;
                        if (hreg > UINT8_MAX) return;
                        location.kind = RL_HREG;
                        location.reg = static_cast<u8>(hreg);
                    } else if (op.mode == MIR_OP_VAR_MEM) {
                        if (op.u.var_mem.base > UINT8_MAX ||
                            op.u.var_mem.index != MIR_NON_VAR)
                            return;
                        location.reg = static_cast<u8>(op.u.var_mem.base);
                        location.value = static_cast<u64>(op.u.var_mem.disp);
                        switch (op.u.var_mem.type) {
                            case MIR_T_I8: case MIR_T_U8:
                            case MIR_T_I16: case MIR_T_U16:
                            case MIR_T_I32: case MIR_T_U32:
                            case MIR_T_F:
                                location.kind = RL_STACK32;
                                break;
                            case MIR_T_I64: case MIR_T_D:
                                location.kind = RL_STACK64;
                                break;
                            case MIR_T_V128:
                                location.kind = RL_STACK128;
                                break;
                            default:
                                return;
                        }
                    } else if (op.mode == MIR_OP_INT || op.mode == MIR_OP_UINT) {
                        location.kind = RL_CONSTANT;
                        location.value = op.mode == MIR_OP_INT
                            ? static_cast<u64>(op.u.i) : op.u.u;
                    } else if (op.mode == MIR_OP_FLOAT) {
                        location.kind = RL_CONSTANT;
                        u32 bits{};
                        memcpy(&bits, &op.u.f, sizeof(bits));
                        location.value = bits;
                    } else if (op.mode == MIR_OP_DOUBLE) {
                        location.kind = RL_CONSTANT;
                        memcpy(&location.value, &op.u.d, sizeof(location.value));
                    } else {
                        return;
                    }
                }
                u16 index = UINT16_MAX;
                for (u32 n = 0; n < nb->reconstruction_recipes.size(); n++)
                    if (!memcmp(&nb->reconstruction_recipes[n], &recipe, sizeof(recipe))) {
                        index = static_cast<u16>(n);
                        break;
                    }
                if (index == UINT16_MAX) {
                    if (nb->reconstruction_recipes.size() >= UINT16_MAX) return;
                    index = static_cast<u16>(nb->reconstruction_recipes.size());
                    nb->reconstruction_recipes.push_back(recipe);
                }
                nb->fault_sites[id].recipe = index;
                return;
            }
        }
        nb->fault_markers.push_back({offset, static_cast<u32>(id),
            static_cast<u16>(base_reg), nb->fault_sites[id].recipe,
            capture_memory_access(*nb, marker_insn)});
    }
    struct fault_hit {
        const native_block *block{};
        const fault_marker *marker{};
    };
    static fault_hit find_fault_marker(const state *st, uintptr_t pc) {
        auto &memo = st->fault_memos[(pc >> 2) & (st->fault_memos.size() - 1)];
        if (memo.pc == pc &&
            memo.epoch == (memo.marker ? st->fault_clear_epoch : st->fault_publish_epoch))
            return {memo.block, memo.marker};
        const fault_hit hit = scan_fault_marker(st, pc);
        memo = {pc, hit.marker ? st->fault_clear_epoch : st->fault_publish_epoch,
                hit.block, hit.marker};
        return hit;
    }

    static fault_hit scan_fault_marker(const state *st, uintptr_t pc) {
        for (const auto &ranges : st->fault_ranges) {
            if (ranges.empty() || pc < ranges.front().lo || pc >= ranges.back().hi) continue;
            auto range = std::upper_bound(ranges.begin(), ranges.end(), pc,
                [](uintptr_t value, const fault_range &r) { return value < r.lo; });
            if (range == ranges.begin() || pc >= (--range)->hi) continue;
            const auto &markers = range->block->fault_markers;
            const size_t offset = pc - range->lo;
            auto marker = std::lower_bound(markers.begin(), markers.end(), offset,
                [](const fault_marker &m, size_t value) { return m.code_offset < value; });
            if (marker == markers.end() || marker->code_offset != offset) return {};
            return {range->block, &*marker};
        }
        return {};
    }

    static void note_checkpoint_exit(void *opaque, size_t store, size_t exit, MIR_insn_t) {
        static_cast<native_block *>(opaque)->checkpoint_exits.emplace_back(static_cast<u32>(store), static_cast<u32>(exit));
    }

    static uintptr_t find_checkpoint_exit(const state *st, uintptr_t pc) {
        const native_block *nb = find_code_range(st, pc);
        if (!nb) return 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(nb->machine_code);
        const auto &exits = nb->checkpoint_exits;
        const auto found = std::lower_bound(exits.begin(), exits.end(), static_cast<u32>(pc - base),
            [](const std::pair<u32, u32> &e, u32 offset) { return e.first < offset; });
        return found != exits.end() && found->first == pc - base ? base + found->second : 0;
    }
    // Registers by part: a byte write keeps the rest; INC/DEC keep CF, BT writes only CF.
    // An interrupt window, STI ... CLI, as the kernel's idle loop does.
    struct wait_shape {
        static constexpr u32 cf = 1u << 24, others = 1u << 25, flags = cf | others;
        u32 written = 0, read_first = 0;
        u32 xmm_written = 0, xmm_read_first = 0;
        bool polls = false, window = false;
        void use(u32 reads, u32 writes) {
            read_first |= reads & ~written;
            written |= writes;
        }

        void use_xmm(u32 reads, u32 writes) {
            xmm_read_first |= reads & ~xmm_written;
            xmm_written |= writes;
        }

        // Register r's parts at an operand width: 8 (AL..BL, then AH..BH), 16 or 32.
        static u32 part(u32 r, u32 width) {
            if (width == 8) return r < 4 ? 1u << (3 * r) : 2u << (3 * (r - 4));
            return (width == 16 ? 3u : 7u) << (3 * (r & 7));
        }

        bool cell(const cell_t &c, bool window_ok) {
            const u32 op = c.opcode, modrm = c.modrm, sub = (modrm >> 3) & 7;
            // Scalar SSE: F3/F2 are its mandatory prefixes, not REPs.
            const bool sse_scalar = op == 0x0f && (((c.opcode2 == 0x2a || c.opcode2 == 0x10) &&
                                                     (c.rep == 0xf3 || c.rep == 0xf2)) ||
                                                    ((c.opcode2 == 0x2e || c.opcode2 == 0x2f) && !c.rep));
            if (c.has_lock || (c.rep && !(op == 0x90 && c.rep == 0xf3) && !sse_scalar) ||
                (c.has_modrm && !c.ea.is_reg && !c.asize32))
                return false;
            const u32 w = c.osize32 ? 32 : 16; // the operand size of a word form
            const auto rm_reads = [&](u32 width) {
                if (c.ea.is_reg) return part(modrm & 7, width);
                polls = true;
                return (c.ea.base < 8 ? part(c.ea.base, 32) : 0u) | (c.ea.index < 8 ? part(c.ea.index, 32) : 0u);
            };
            const u32 ow = (op & 1) ? w : 8; // the width of a byte/word pair's operands
            if (op < 0x40 && (op & 7) < 6) { // the eight ALU groups
                const u32 group = op >> 3, form = op & 7; // ADD OR ADC SBB AND SUB XOR CMP
                const u32 carry = group == 2 || group == 3 ? cf : 0;
                const bool compare = group == 7;
                if (form == 4 || form == 5) { // AL/eAX, imm
                    const u32 a = part(0, form == 4 ? 8 : w);
                    use(a | carry, (compare ? 0u : a) | flags);
                } else {
                    // XOR or SUB of a register with itself only writes it.
                    const bool zeroing = c.ea.is_reg && (modrm & 7) == sub && (group == 5 || group == 6);
                    const bool to_reg = form == 2 || form == 3;
                    const u32 width = form == 0 || form == 2 ? 8 : w;
                    if (!to_reg && !c.ea.is_reg && !compare) return false; // r/m, reg: a store
                    const u32 target = to_reg ? part(sub, width) : part(modrm & 7, width);
                    use(zeroing ? 0u : part(sub, width) | rm_reads(width) | carry, (compare ? 0u : target) | flags);
                }
            } else if (op == 0x84 || op == 0x85) { // TEST r/m, reg
                use(part(sub, ow) | rm_reads(ow), flags);
            } else if (op == 0xa8 || op == 0xa9) { // TEST AL/eAX, imm
                use(part(0, ow), flags);
            } else if (op == 0x80 || op == 0x81 || op == 0x83) { // group 1, imm
                const u32 width = op == 0x80 ? 8 : w;
                const u32 carry = sub == 2 || sub == 3 ? cf : 0;
                if (sub == 7) use(rm_reads(width), flags);
                else if (c.ea.is_reg) use(part(modrm & 7, width) | carry, part(modrm & 7, width) | flags);
                else return false;
            } else if (op == 0x88 || op == 0x89) { // MOV r/m, reg
                if (!c.ea.is_reg) return false;
                use(part(sub, ow), part(modrm & 7, ow));
            } else if (op == 0x8a || op == 0x8b) { // MOV reg, r/m
                use(rm_reads(ow), part(sub, ow));
            } else if (op == 0x8d) { // LEA: no access
                if (c.ea.is_reg) return false;
                use((c.ea.base < 8 ? part(c.ea.base, 32) : 0u) | (c.ea.index < 8 ? part(c.ea.index, 32) : 0u),
                    part(sub, w));
            } else if (op >= 0xb0 && op <= 0xbf) { // MOV reg, imm
                use(0, part(op & 7, op < 0xb8 ? 8 : w));
            } else if (op == 0xa0 || op == 0xa1) { // MOV AL/eAX, moffs
                if (!c.asize32) return false;
                polls = true;
                use(0, part(0, ow));
            } else if (op >= 0x40 && op <= 0x4f) { // INC/DEC reg: CF kept
                use(part(op & 7, w), part(op & 7, w) | others);
            } else if (op == 0x90) { // NOP, PAUSE
            } else if (op == 0xf6 || op == 0xf7) { // TEST r/m, imm
                if (sub > 1) return false;
                use(rm_reads(ow), flags);
            } else if (op == 0x0f && (c.opcode2 == 0xb6 || c.opcode2 == 0xb7 || c.opcode2 == 0xbe || c.opcode2 == 0xbf)) {
                const bool from_byte = c.opcode2 == 0xb6 || c.opcode2 == 0xbe;
                use(rm_reads(from_byte ? 8 : 16), part(sub, w)); // MOVZX/MOVSX
            } else if (op == 0x0f && c.opcode2 == 0xa3) { // BT r/m, reg: CF only
                use(part(sub, w) | rm_reads(w), cf);
            } else if (op == 0x0f && c.opcode2 == 0xba && sub == 4) { // BT r/m, imm8: CF only
                use(rm_reads(w), cf);
            } else if (op == 0xfb || op == 0xfa) { // STI, CLI: an interrupt window
                if (!window_ok) return false;
                window |= op == 0xfb;
            } else if (sse_scalar && (c.opcode2 == 0x2e || c.opcode2 == 0x2f)) { // [U]COMISS/SD: flags
                const u32 rm_xmm = c.ea.is_reg ? 1u << (modrm & 7) : 0u;
                use(c.ea.is_reg ? 0u : rm_reads(32), flags);
                use_xmm((1u << sub) | rm_xmm, 0);
            } else if (sse_scalar && c.opcode2 == 0x2a) { // CVTSI2SS/SD xmm, r/m32
                if (!c.osize32) return false;
                // Its upper lanes merge unchanged.
                use(rm_reads(32), 0);
                use_xmm(0, 1u << sub);
            } else if (sse_scalar && c.opcode2 == 0x10) { // MOVSS/MOVSD xmm, m: a load
                if (c.ea.is_reg) return false;
                use(rm_reads(32), 0);
                use_xmm(0, 1u << sub);
            } else {
                return false;
            }
            return true;
        }

        bool branch(const cell_t &c, i64 &taken) {
            const u32 op = c.opcode;
            const bool jcc8 = op >= 0x70 && op <= 0x7f, jcc32 = op == 0x0f && c.opcode2 >= 0x80 && c.opcode2 <= 0x8f;
            if ((!jcc8 && !jcc32) || c.immediate_count != 1 || c.has_modrm || c.has_lock || c.rep) return false;
            const i32 displacement = jcc8 ? static_cast<i8>(c.immediate0)
                                   : c.osize32               ? static_cast<i32>(c.immediate0) : static_cast<i16>(c.immediate0);
            u32 target = c.pc_offset + c.length + static_cast<u32>(displacement);
            if (!c.osize32) target &= 0xffffu;
            taken = static_cast<i32>(target);
            use(flags, 0);
            return true;
        }

        bool walk(const cell_t *cells, u32 count, bool window_ok, i64 &taken) {
            if (!count || count > 16) return false;
            for (u32 n = 0; n + 1 < count; ++n)
                if (!cell(cells[n], window_ok)) return false;
            return branch(cells[count - 1], taken);
        }

        [[nodiscard]] bool waits() const {
            return polls && !(read_first & written) && !(xmm_read_first & xmm_written);
        }
    };
    using wait_loop = typename C::region_wait_loop;
    template<class Region>
    static std::vector<u32> region_wait_heads(const Region &region, C *cpu = nullptr, u32 physical_page = 0,
                                              u8 mode = 0, std::vector<wait_loop> *loops = nullptr) {
        std::vector<u32> heads;
        const auto &graph = region.graph;
        const auto block_cells = [&](const region::basic_block &block, std::vector<cell_t> &cells) {
            cells.clear();
            if (block.nodes.empty() || block.nodes.size() > 16) return false;
            for (u32 node : block.nodes) {
                if (node >= region.instructions.size()) return false;
                cell_t cell = region.instructions[node].cell;
                cell.pc_offset = static_cast<u16>(graph.nodes[node].insn.pc - block.pc);
                cells.push_back(cell);
            }
            return true;
        };
        std::vector<cell_t> own, partner;
        for (const auto &block : graph.blocks) {
            if (!block_cells(block, own)) continue;
            wait_shape shape;
            i64 taken = -1;
            if (shape.walk(own.data(), static_cast<u32>(own.size()), false, taken) && taken == 0 &&
                shape.waits()) {
                heads.push_back(block.pc);
                if (loops) loops->push_back({{block.pc}, false});
                continue;
            }
            wait_shape probe;
            if (!probe.branch(own.back(), taken) || !taken) continue;
            const u32 target = block.pc + static_cast<u32>(taken);
            for (const auto &other : graph.blocks) {
                bool window = false;
                if (other.pc != target || !block_cells(other, partner) ||
                    !wait_cycle_shape(own.data(), static_cast<u32>(own.size()), partner.data(),
                                      static_cast<u32>(partner.size()), taken, window))
                    continue;
                heads.push_back(block.pc);
                heads.push_back(other.pc);
                if (loops) loops->push_back({{block.pc, other.pc}, window});
            }
        }
        for (const auto &close : graph.blocks) {
            if (!cpu) break;
            if (!block_cells(close, own)) continue;
            wait_shape probe;
            i64 taken = 0;
            if (!probe.branch(own.back(), taken) || taken >= 0) continue;
            const u32 head = close.pc + static_cast<u32>(taken);
            if (head >= close.pc || (head >> 12) != (close.pc >> 12)) continue;
            wait_shape shape;
            std::array<u32, wait_chain_max_links> links{};
            u32 count = 0;
            bool ok = true;
            for (u32 at = head; ok;) {
                if (count == wait_chain_max_links) { ok = false; break; }
                const region::basic_block *link = nullptr;
                for (const auto &other : graph.blocks)
                    if (other.pc == at) { link = &other; break; }
                if (!link || !block_cells(*link, partner)) { ok = false; break; }
                u32 cost = 0;
                for (const auto &c : partner) cost += c.modeled_cycles;
                if (!cost) { ok = false; break; }
                links[count++] = at;
                const u32 n = static_cast<u32>(partner.size());
                if (at == close.pc) {
                    i64 back = -1;
                    ok = shape.walk(partner.data(), n, true, back) && at + static_cast<u32>(back) == head;
                    break;
                }
                for (u32 i = 0; i + 1 < n && ok; ++i) ok = shape.cell(partner[i], true);
                if (!ok) break;
                wait_shape terminal;
                i64 ignored = 0;
                if (terminal.branch(partner[n - 1], ignored)) shape.use(wait_shape::flags, 0);
                else if (!shape.cell(partner[n - 1], true)) { ok = false; break; }
                const u32 next = at + partner[n - 1].pc_offset + partner[n - 1].length;
                if (next > close.pc || (next >> 12) != (head >> 12)) { ok = false; break; }
                at = next;
            }
            if (ok && count >= 2 && shape.waits()) {
                heads.insert(heads.end(), links.begin(), links.begin() + count);
                if (loops) loops->push_back({std::vector<u32>(links.begin(), links.begin() + count), shape.window});
            }
        }
        if (loops) {
            std::vector<u32> into(graph.blocks.size());
            for (const auto &block : graph.blocks)
                for (const auto &edge : block.successors)
                    if (edge.block != region::no_index) ++into[edge.block];
            std::array<u32, wait_chain_max_links> path{};
            const auto step = [&](auto &&self, u32 head, u32 at, u32 depth, wait_shape shape) -> void {
                std::vector<cell_t> cells;
                if (!block_cells(graph.blocks[at], cells)) return;
                path[depth] = at;
                for (size_t n = 0; n + 1 < cells.size(); ++n)
                    if (!shape.cell(cells[n], true)) return;
                wait_shape terminal;
                i64 ignored = 0;
                if (terminal.branch(cells.back(), ignored)) shape.use(wait_shape::flags, 0);
                else if (!shape.cell(cells.back(), true)) return;
                for (const auto &edge : graph.blocks[at].successors) {
                    if (edge.block == region::no_index) continue;
                    if (edge.block != head) {
                        if (depth + 1 < wait_chain_max_links && edge.block && into[edge.block] == 1)
                            self(self, head, edge.block, depth + 1, shape);
                        continue;
                    }
                    if (!depth || !shape.waits()) continue;
                    std::vector<u32> pcs;
                    for (u32 link = 0; link <= depth; ++link) pcs.push_back(graph.blocks[path[link]].pc);
                    bool found = false;
                    for (const auto &loop : *loops) found |= loop.pcs == pcs;
                    if (!found) loops->push_back({std::move(pcs), shape.window});
                }
            };
            for (u32 head = 0; head < graph.blocks.size(); ++head) step(step, head, head, 0, wait_shape{});
        }
        if (cpu && !graph.blocks.empty()) {
            const u32 entry = graph.blocks.front().pc;
            u32 head = 0;
            for (u32 at = entry, n = 0; n < wait_chain_max_links; ++n) {
                const region::basic_block *link = nullptr;
                for (const auto &other : graph.blocks)
                    if (other.pc == at) { link = &other; break; }
                if (!link || !block_cells(*link, partner)) break;
                wait_shape terminal;
                i64 taken = 0;
                if (!terminal.branch(partner.back(), taken)) break;
                if (taken < 0 && at + static_cast<u32>(taken) < entry) { head = at + static_cast<u32>(taken); break; }
                at += partner.back().pc_offset + partner.back().length;
            }
            if (head && entry - head <= 64 && (head >> 12) == (entry >> 12)) {
                wait_shape shape;
                std::array<u32, wait_chain_max_links> tail{};
                u32 count = 0, tails = 0;
                bool ok = true;
                const auto charges = [](const cell_t *cells, u32 n) {
                    u32 cost = 0;
                    for (u32 i = 0; i < n; ++i) cost += cells[i].modeled_cycles;
                    return cost != 0;
                };
                const auto forward = [&](const cell_t *cells, u32 n) {
                    for (u32 i = 0; i + 1 < n; ++i)
                        if (!shape.cell(cells[i], true)) return false;
                    wait_shape terminal;
                    i64 ignored = 0;
                    if (terminal.branch(cells[n - 1], ignored)) { shape.use(wait_shape::flags, 0); return true; }
                    return shape.cell(cells[n - 1], true);
                };
                u32 at = head;
                while (ok && at < entry) {
                    const block_t *owner = wait_chain_owner(cpu, at, physical_page, mode);
                    ok = owner && count < wait_chain_max_links &&
                         !wait_cycle_member(cpu, *owner, physical_page, mode) &&
                         charges(owner->cells.data(), owner->instruction_count) &&
                         forward(owner->cells.data(), owner->instruction_count);
                    if (!ok) break;
                    ++count;
                    at += wait_chain_span(*owner);
                }
                for (ok = ok && at == entry; ok;) {
                    const region::basic_block *link = nullptr;
                    for (const auto &other : graph.blocks)
                        if (other.pc == at) { link = &other; break; }
                    if (!link || !block_cells(*link, partner) || count == wait_chain_max_links ||
                        !charges(partner.data(), static_cast<u32>(partner.size()))) { ok = false; break; }
                    ++count;
                    tail[tails++] = at;
                    const u32 n = static_cast<u32>(partner.size());
                    wait_shape terminal;
                    i64 taken = 0;
                    if (terminal.branch(partner.back(), taken) && taken < 0 && at + static_cast<u32>(taken) == head) {
                        i64 back = -1;
                        ok = shape.walk(partner.data(), n, true, back) && at + static_cast<u32>(back) == head;
                        break;
                    }
                    if (!forward(partner.data(), n)) { ok = false; break; }
                    at += partner.back().pc_offset + partner.back().length;
                }
                if (ok && count >= 2 && shape.waits()) heads.insert(heads.end(), tail.begin(), tail.begin() + tails);
            }
        }
        std::sort(heads.begin(), heads.end());
        heads.erase(std::unique(heads.begin(), heads.end()), heads.end());
        return heads;
    }

    static std::vector<wait_loop> region_wait_laps(region::graph &graph, const std::vector<wait_loop> &loops,
                                                   bool mark) {
        std::vector<wait_loop> laps;
        std::vector<u32> into(graph.blocks.size());
        for (const auto &block : graph.blocks)
            for (const auto &edge : block.successors)
                if (edge.block != region::no_index) ++into[edge.block];
        const auto closing = [&](const std::vector<u32> &lap) -> region::block_edge * {
            for (auto &edge : graph.blocks[lap.back()].successors)
                if (edge.block == lap.front()) return &edge;
            return nullptr;
        };
        const auto whole = [&](const std::vector<u32> &lap) {
            for (u32 i = 1; i < lap.size(); ++i) {
                if (!lap[i] || into[lap[i]] != 1) return false;
                bool from_previous = false;
                for (const auto &edge : graph.blocks[lap[i - 1]].successors) from_previous |= edge.block == lap[i];
                if (!from_previous) return false;
            }
            return closing(lap) != nullptr;
        };
        for (const auto &loop : loops) {
            std::vector<u32> lap;
            for (u32 pc : loop.pcs) {
                u32 index = region::no_index;
                for (u32 b = 0; b < graph.blocks.size(); ++b)
                    if (graph.blocks[b].pc == pc) { index = b; break; }
                if (index == region::no_index) { lap.clear(); break; }
                lap.push_back(index);
            }
            // In the order the wait was found in: its first block takes in what the rest test. Turned the other way
            // round, a lap begins at a block whose state need not have come from that first block (a switch that leaves
            // on its second pass: F1 2001's race), and its closing edge would park after one pass.
            if (lap.empty() || !whole(lap)) continue;
            wait_loop found{{}, loop.window};
            for (u32 b : lap) found.pcs.push_back(graph.blocks[b].pc);
            bool again = false;
            for (const auto &other : laps) again |= other.pcs == found.pcs;
            if (again) continue;
            if (mark) {
                region::block_edge *edge = closing(lap);
                if (edge->park || graph.wait_laps.size() > 255) continue;
                edge->park = loop.window ? 2 : 1;
                edge->lap = static_cast<uint8_t>(graph.wait_laps.size());
                graph.wait_laps.push_back(lap);
            }
            laps.push_back(std::move(found));
        }
        return laps;
    }

    static bool wait_loop_shape(const native_block &nb) {
        if (nb.region || !nb.icount || nb.icount > 16 || nb.cells.size() < nb.icount) return false;
        wait_shape shape;
        i64 taken = -1;
        return shape.walk(nb.cells.data(), nb.icount, false, taken) && taken == 0 && shape.waits();
    }

    static bool wait_cycle_shape(const cell_t *own, u32 own_count, const cell_t *partner, u32 partner_count,
                                 i64 delta, bool &window) {
        wait_shape shape;
        i64 to_partner = -1, back = -1;
        if (!delta || !shape.walk(own, own_count, true, to_partner) || to_partner != delta ||
            !shape.walk(partner, partner_count, true, back) || back != -delta || !shape.waits())
            return false;
        window = shape.window;
        return true;
    }

    static void note_wait_cycle(C *cpu, u32 start_linear, u32 physical_start, u8 mode, bool one_page,
                                native_block &nb, block_t **partner_out = nullptr) {
        if (partner_out) *partner_out = nullptr;
        nb.wait_cycle_delta = 0;
        nb.wait_cycle_cost = 0;
        nb.wait_cycle_icount = 0;
        nb.wait_cycle_window = false;
        if (nb.region || !nb.icount || nb.icount > 16 || nb.cells.size() < nb.icount || !one_page) return;
        wait_shape probe;
        i64 taken = 0;
        if (!probe.branch(nb.cells[nb.icount - 1], taken) || !taken) return;
        const u32 linear = start_linear + static_cast<u32>(taken);
        if ((linear >> 12) != (start_linear >> 12)) return;
        const u32 physical = (physical_start & ~0xfffu) | (linear & 0xfffu);
        const auto found = cpu->persistent_current.find(C::persistent_block_key(physical, linear, mode, 0));
        if (found == cpu->persistent_current.end()) return;
        block_t *partner = found->second;
        if (!partner || !partner->valid || partner->start_linear != linear || partner->page_count != 1 ||
            partner->region_data() || !partner->instruction_count || partner->instruction_count > 16 ||
            partner->cells.size() < partner->instruction_count ||
            cpu->cached_block_current(*partner, physical, mode) == C::cached_block_stale)
            return;
        bool window = false;
        if (!wait_cycle_shape(nb.cells.data(), nb.icount, partner->cells.data(), partner->instruction_count, taken,
                              window))
            return;
        u32 cost = 0;
        for (u32 n = 0; n < partner->instruction_count; ++n) cost += partner->cells[n].modeled_cycles;
        if (!cost) return;
        nb.wait_cycle_delta = static_cast<i32>(taken);
        nb.wait_cycle_cost = cost;
        nb.wait_cycle_icount = partner->instruction_count;
        nb.wait_cycle_window = window;
        if (partner_out) *partner_out = partner;
    }

    static void note_wait_cycle(C *cpu, block_t &block, native_block &nb, block_t **partner_out = nullptr) {
        note_wait_cycle(cpu, block.start_linear, block.physical_start, block.mode, block.page_count == 1, nb,
                        partner_out);
    }

    static void renote_wait_cycle(C *cpu, native_block &nb) {
        const bool one_page = nb.source_count == 1 && nb.source_span_end[0] > nb.source_span_start[0] &&
                              (nb.source_span_start[0] >> 12) == ((nb.source_span_end[0] - 1) >> 12);
        note_wait_cycle(cpu, nb.dbg_eip, nb.key.physical_start, nb.key.mode, one_page, nb);
    }
    static constexpr u32 wait_chain_max_links = 4;
    static bool wait_chain_report() {
        static const bool on = [] { const char *v = getenv("PC_CI_WAIT_CHAIN_REPORT"); return v && *v == '1'; }();
        return on;
    }
    struct wait_chain {
        std::array<block_t *, wait_chain_max_links> links{};
        std::array<u32, wait_chain_max_links> cost{};
        u32 count = 0, icount = 0;
        bool window = false;
    };
    static block_t *wait_chain_owner(C *cpu, u32 linear, u32 physical_start, u8 mode) {
        const u32 physical = (physical_start & ~0xfffu) | (linear & 0xfffu);
        const auto found = cpu->persistent_current.find(C::persistent_block_key(physical, linear, mode, 0));
        if (found == cpu->persistent_current.end()) return nullptr;
        block_t *owner = found->second;
        if (!owner || !owner->valid || owner->start_linear != linear || owner->page_count != 1 ||
            owner->region_data() || !owner->instruction_count || owner->instruction_count > 16 ||
            owner->cells.size() < owner->instruction_count ||
            cpu->cached_block_current(*owner, physical, mode) == C::cached_block_stale)
            return nullptr;
        return owner;
    }

    static bool wait_cycle_member(C *cpu, const block_t &owner, u32 physical_start, u8 mode) {
        const u32 n = owner.instruction_count;
        wait_shape probe;
        i64 taken = 0;
        if (!probe.branch(owner.cells[n - 1], taken) || !taken) return false;
        const u32 linear = owner.start_linear + static_cast<u32>(taken);
        if ((linear >> 12) != (owner.start_linear >> 12)) return false;
        const block_t *partner = wait_chain_owner(cpu, linear, physical_start, mode);
        bool window = false;
        return partner && wait_cycle_shape(owner.cells.data(), n, partner->cells.data(),
                                           partner->instruction_count, taken, window);
    }

    static u32 wait_chain_span(const block_t &owner) {
        const auto &last = owner.cells[owner.instruction_count - 1];
        return static_cast<u32>(last.pc_offset) + last.length;
    }

    static bool wait_chain_walk(C *cpu, u32 head, u32 close, u32 physical_start, u8 mode, wait_chain &chain) {
        const char *why = nullptr;
        const bool ok = wait_chain_walk_why(cpu, head, close, physical_start, mode, chain, why);
        if (!ok && why && wait_chain_report() && close - head <= 64)
            fprintf(stderr, "[x86-wait-chain] no chain %08x..%08x: %s (link %u)\n", head, close, why, chain.count);
        return ok;
    }

    static bool wait_chain_walk_why(C *cpu, u32 head, u32 close, u32 physical_start, u8 mode, wait_chain &chain,
                                    const char *&why) {
        if (head >= close || (head >> 12) != (close >> 12)) { why = "range"; return false; }
        wait_shape shape;
        chain = {};
        for (u32 at = head;;) {
            if (chain.count == wait_chain_max_links) { why = "too many links"; return false; }
            block_t *owner = wait_chain_owner(cpu, at, physical_start, mode);
            if (!owner) { why = "no current owner"; return false; }
            if (wait_cycle_member(cpu, *owner, physical_start, mode)) { why = "a two-block cycle member"; return false; }
            const u32 n = owner->instruction_count;
            u32 cost = 0;
            for (u32 i = 0; i < n; ++i) cost += owner->cells[i].modeled_cycles;
            if (!cost) { why = "free link"; return false; }
            chain.links[chain.count] = owner;
            chain.cost[chain.count] = cost;
            chain.icount += n;
            ++chain.count;
            if (at == close) {
                i64 taken = -1;
                if (!shape.walk(owner->cells.data(), n, true, taken) || at + taken != head) { why = "close shape"; return false; }
                break;
            }
            for (u32 i = 0; i + 1 < n; ++i)
                if (!shape.cell(owner->cells[i], true)) { why = "link cell"; return false; }
            wait_shape probe;
            i64 ignored = 0;
            if (probe.branch(owner->cells[n - 1], ignored)) shape.use(wait_shape::flags, 0);
            else if (!shape.cell(owner->cells[n - 1], true)) { why = "link terminal"; return false; }
            const u32 next = at + wait_chain_span(*owner);
            if (next > close || (next >> 12) != (head >> 12)) { why = "not contiguous"; return false; }
            at = next;
        }
        if (chain.count < 2 || !shape.waits()) { why = chain.count < 2 ? "one link" : "not a wait (carries or writes)"; return false; }
        chain.window = shape.window;
        return true;
    }
    static void note_wait_chain(C *cpu, u32 start_linear, u32 physical_start, u8 mode, bool one_page,
                                native_block &nb, wait_chain *found = nullptr) {
        nb.wait_chain_role = 0;
        nb.wait_chain_pred = nb.wait_chain_head = 0;
        nb.wait_chain_cost = 0;
        nb.wait_chain_icount = 0;
        nb.wait_chain_window = false;
        if (nb.region || !one_page || nb.wait_cycle_delta || !nb.icount || nb.icount > 16 ||
            nb.cells.size() < nb.icount) {
            if (wait_chain_report() && nb.icount && nb.icount <= 16 && nb.cells.size() >= nb.icount) {
                wait_shape p;
                i64 t = 0;
                if (p.branch(nb.cells[nb.icount - 1], t) && t < 0 && t >= -64)
                    fprintf(stderr, "[x86-wait-chain] %08x not a candidate: region=%d one_page=%d cycle=%d\n",
                            start_linear, nb.region != nullptr, static_cast<i32>(one_page), (i32)nb.wait_cycle_delta);
            }
            return;
        }
        wait_chain chain;
        wait_shape probe;
        i64 taken = 0;
        if (probe.branch(nb.cells[nb.icount - 1], taken) && taken < 0) {
            const u32 head = start_linear + static_cast<u32>(taken);
            if (wait_chain_walk(cpu, head, start_linear, physical_start, mode, chain)) {
                u32 total = 0;
                for (u32 i = 0; i < chain.count; ++i) total += chain.cost[i];
                nb.wait_chain_role = 2;
                nb.wait_chain_pred = static_cast<i32>(chain.links[chain.count - 2]->start_linear - start_linear);
                nb.wait_chain_head = static_cast<i32>(taken);
                nb.wait_chain_cost = total;
                nb.wait_chain_icount = static_cast<u16>(chain.icount);
                nb.wait_chain_window = chain.window;
                if (found) *found = chain;
                if (wait_chain_report())
                    fprintf(stderr, "[x86-wait-chain] close %08x: %u links from %08x, cycle %u cycles\n",
                            start_linear, chain.count, head, total);
                return;
            }
        }
        u32 at = start_linear;
        for (u32 step = 0; step < wait_chain_max_links; ++step) {
            block_t *owner = wait_chain_owner(cpu, at, physical_start, mode);
            if (!owner) return;
            wait_shape terminal;
            i64 back = 0;
            if (at != start_linear && terminal.branch(owner->cells[owner->instruction_count - 1], back) && back < 0) {
                const u32 head = at + static_cast<u32>(back);
                if (head <= start_linear && wait_chain_walk(cpu, head, at, physical_start, mode, chain)) {
                    u32 cost = 0;
                    for (u32 i = 0; i < chain.count; ++i) {
                        cost += chain.cost[i];
                        if (chain.links[i]->start_linear != start_linear) continue;
                        if (i + 1 == chain.count) return;
                        const block_t *pred = chain.links[i ? i - 1 : chain.count - 1];
                        nb.wait_chain_role = 1;
                        nb.wait_chain_pred = static_cast<i32>(pred->start_linear - start_linear);
                        nb.wait_chain_cost = cost;
                        if (found) *found = chain;
                        if (wait_chain_report())
                            fprintf(stderr, "[x86-wait-chain] link %08x: relays after %08x, %u cycles from the mark\n",
                                    start_linear, pred->start_linear, cost);
                        return;
                    }
                    return;
                }
            }
            at += wait_chain_span(*owner);
            if ((at >> 12) != (start_linear >> 12)) return;
        }
    }

    static void note_wait_chain(C *cpu, block_t &block, native_block &nb, wait_chain *found = nullptr) {
        note_wait_chain(cpu, block.start_linear, block.physical_start, block.mode, block.page_count == 1, nb, found);
    }

    static void renote_wait_chain_links(C *cpu, const wait_chain &chain, u32 self) {
        for (u32 i = 0; i < chain.count; ++i)
            if (chain.links[i]->start_linear != self)
                cpu->native_renote_wait_link(*chain.links[i], i + 1 == chain.count ? C::renote_chain_close
                                                                                    : C::renote_chain_link);
    }

    static void note_wait_roles(C *cpu, block_t &block, native_block &nb) {
        block_t *partner = nullptr;
        note_wait_cycle(cpu, block, nb, &partner);
        wait_chain chain;
        note_wait_chain(cpu, block, nb, &chain);
#if X86_JIT_X64_PIN
        if (nb.wait_chain_role) renote_wait_chain_links(cpu, chain, block.start_linear);
        if (nb.wait_cycle_delta && partner) cpu->native_renote_wait_link(*partner, C::renote_cycle_partner);
#else
#endif
    }

    static bool wait_chain_idles(const state *st, const native_block &nb) {
        return st->wait_loops_idle && nb.wait_chain_role && nb.wait_chain_cost && nb.modeled_sum &&
               !nb.checked_memory && !nb.checked_write && !any_checked_cell(nb.checked_memory_cells) &&
               !any_checked_cell(nb.checked_write_cells);
    }

    static bool wait_loop_idles(const state *st, const native_block &nb) {
        return st->wait_loops_idle && nb.wait_loop && nb.modeled_sum && !nb.checked_memory &&
               !nb.checked_write && !any_checked_cell(nb.checked_memory_cells) &&
               !any_checked_cell(nb.checked_write_cells);
    }

    static bool wait_cycle_idles(const state *st, const native_block &nb) {
        return st->wait_loops_idle && nb.wait_cycle_delta && nb.wait_cycle_cost && nb.modeled_sum &&
               !nb.checked_memory && !nb.checked_write && !any_checked_cell(nb.checked_memory_cells) &&
               !any_checked_cell(nb.checked_write_cells);
    }

    // A wait a tier compiles into a block, for region::note_wait_site: loop, cycle or chain.
    static void note_block_wait(const native_block &nb, const char *kind, const char *tier) {
        const u32 at = nb.dbg_eip, last = nb.icount ? at + nb.cells[nb.icount - 1].pc_offset : at;
        if (kind[1] == 'o')
            region::note_wait_site(kind, at, last, nb.modeled_sum, 0, tier);
        else if (kind[1] == 'y')
            region::note_wait_site(kind, at, at + static_cast<u32>(nb.wait_cycle_delta),
                                   nb.modeled_sum + nb.wait_cycle_cost, 0, tier);
        else
            region::note_wait_site(kind, nb.wait_chain_role == 2 ? at + static_cast<u32>(nb.wait_chain_head) : at,
                                   last, nb.wait_chain_cost, 0, tier);
    }

    // An edge (or a block's closing call) that closes a loop around a call that waits (decode/wait_calls.inc): after
    // two laps of its cycles it passes to the next event on a fixed clock, or parks under dynamic timing, where it needs
    // the cycles counted to know its laps. A lap that reached a device or a page the GPU has work on lost its mark.
    static bool wait_call_idles(const state *st, const region::wait_costs &cost) {
        return cost[0] && st->wait_loops_idle && (!st->dynamic_timing || st->dynamic_charges);
    }
    // The mark after one lap of the wait's cycles: inside the conditional jump that closes it, as the first mark is,
    // which no block's start is.
    static u32 wait_call_second_mark(u32 mark) { return mark ^ 0x8000'0000u; }

    static const native_block *find_code_range(const state *st, uintptr_t pc) {
        for (const auto &ranges : st->fault_ranges) {
            if (ranges.empty() || pc < ranges.front().lo || pc >= ranges.back().hi) continue;
            auto range = std::upper_bound(ranges.begin(), ranges.end(), pc,
                [](uintptr_t value, const fault_range &r) { return value < r.lo; });
            if (range != ranges.begin() && pc < (--range)->hi) return range->block;
        }
        return nullptr;
    }

    static bool same_fault_marker(const fault_marker &a, const fault_marker &b) {
        return a.code_offset == b.code_offset && a.site == b.site && a.base_reg == b.base_reg &&
               a.recipe == b.recipe && a.access == b.access;
    }

    static bool publish_fault_sites(state *st, native_block *nb) {
        if (!st->fault_site_meta) return true;
        if (!nb->machine_code || nb->code_context >= state::CTX_MAX) return false;
        for (const fault_marker &marker : nb->fault_markers) {
            if (marker.site >= nb->fault_sites.size() || marker.code_offset >= nb->machine_code_len)
                return false;
            const fault_site &site = nb->fault_sites[marker.site];
            if (site.kind != FSK_HELPER_RETURN && site.kind != FSK_SERVICE_THUNK &&
                (marker.recipe == UINT16_MAX ||
                 marker.recipe >= nb->recipe_table().size()))
                return false;
        }
        const auto before = [](const fault_marker &a, const fault_marker &b) {
            return a.code_offset < b.code_offset;
        };
        auto &markers = nb->fault_markers;
        bool strictly_ordered = true;
        for (size_t n = 1; n < markers.size() && strictly_ordered; ++n)
            strictly_ordered = markers[n - 1].code_offset < markers[n].code_offset;
        if (!strictly_ordered) {
            std::vector<fault_marker> sorted = markers;
            std::stable_sort(sorted.begin(), sorted.end(), before);
            size_t kept = 0;
            for (size_t n = 0; n < sorted.size(); ++n) {
                if (kept && sorted[kept - 1].code_offset == sorted[n].code_offset) {
                    if (!same_fault_marker(sorted[kept - 1], sorted[n])) return false;
                    continue;
                }
                sorted[kept++] = sorted[n];
            }
            sorted.resize(kept);
            markers = std::move(sorted);
        }
        auto &ranges = st->fault_ranges[nb->code_context];
        const uintptr_t lo = reinterpret_cast<uintptr_t>(nb->machine_code);
        const uintptr_t hi = lo + nb->machine_code_len;
        auto next = std::upper_bound(ranges.begin(), ranges.end(), lo,
            [](uintptr_t value, const fault_range &r) { return value < r.lo; });
        if (next != ranges.begin() && std::prev(next)->lo == lo)
            return std::prev(next)->block == nb && std::prev(next)->hi == hi;
        if ((next != ranges.begin() && std::prev(next)->hi > lo) ||
            (next != ranges.end() && next->lo < hi))
            return false;
        ranges.insert(next, fault_range{lo, hi, nb});
        ++st->fault_publish_epoch;
        st->fault_sites_published += markers.size();
        return true;
    }

    static size_t code_bytes(state *st) {
        size_t total = 0;
        for (size_t n = 0; n < state::CTX_MAX; n++) {
            const uintptr_t lo = st->code_lo[n].load(std::memory_order_acquire);
            const uintptr_t hi = st->code_hi[n].load(std::memory_order_acquire);
            if (lo && hi > lo) total += static_cast<size_t>(hi - lo);
        }
        return total;
    }
