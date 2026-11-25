    static bool mutates_x87_control(const cell_t &c) {
        const u8 op = c.opcode;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        const bool mem = !c.ea.is_reg;
        return (op == 0xD9 && mem && (rf == 4 || rf == 5 || rf == 6)) || // ENV/CW
               (op == 0xDD && mem && (rf == 4 || rf == 6)) || // FRSTOR/FNSAVE
               (op == 0xDB && c.modrm == 0xE3); // FNINIT
    }

    static bool creates_x87_wide(const cell_t &c) {
        if (c.ea.is_reg) return false;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        return (c.opcode == 0xDD && rf == 0) || // FLD m64real
               (c.opcode == 0xDB && rf == 0) || // FILD m32int
               (c.opcode == 0xDF && rf == 5) || // FILD m64int
               (c.opcode == 0xDC && rf != X87::OP_cmp && rf != X87::OP_cmpp);
    }

    static void track_x87_wide_helper(const cell_t &c, u8 &mask, bool &unknown,
                                      bool preserve_m64_arithmetic) {
        if (unknown) return;
        const u8 op = c.opcode;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        if (c.ea.is_reg) {
            if ((op == 0xD8 || op == 0xDC) &&
                (rf == X87::OP_cmp || rf == X87::OP_cmpp)) {
                if (rf == X87::OP_cmpp) mask >>= 1;
                return;
            }
            if (op == 0xDE && c.modrm == 0xD9) { // FCOMPP
                mask >>= 2;
                return;
            }
            if (op == 0xD9 && c.modrm == 0xD0) return; // FNOP
            if (op == 0xD9 && c.modrm >= 0xE8 && c.modrm <= 0xEE) {
                mask = static_cast<u8>(mask << 1);
                return;
            }
            if (op == 0xD9 && rf == 1) { // FXCH ST(i)
                const u8 sti = static_cast<u8>(c.modrm & 7);
                const u8 b0 = mask & 1;
                const u8 bi = static_cast<u8>((mask >> sti) & 1);
                if (b0 != bi) mask ^= static_cast<u8>(1u | (1u << sti));
                return;
            }
            if (op == 0xD9 && rf == 0) { // FLD ST(i)
                const u8 sti = static_cast<u8>(c.modrm & 7);
                mask = static_cast<u8>((mask << 1) | ((mask >> sti) & 1));
                return;
            }
            if (op == 0xDD && (rf == 2 || rf == 3)) { // FST/FSTP ST(i)
                const u8 sti = static_cast<u8>(c.modrm & 7);
                const u8 source = mask & 1;
                mask = static_cast<u8>((mask & ~(1u << sti)) | (source << sti));
                if (rf == 3) mask >>= 1;
                return;
            }
            // Sign manipulation changes neither TOP
            if (op == 0xD9 && (c.modrm == 0xE0 || c.modrm == 0xE1)) return;
            if (op == 0xD9) {
                switch (c.modrm) {
                    case 0xF0: // F2XM1
                    case 0xF5: // FPREM1
                    case 0xF8: // FPREM
                    case 0xFA: // FSQRT
                    case 0xFC: // FRNDINT
                    case 0xFD: // FSCALE
                        mask &= static_cast<u8>(~1u);
                        return;
                    // Both forms consume ST0, write the result to the old ST1, and then make it
                    // the new ST0.
                    case 0xF1: // FYL2X
                    case 0xF3: // FPATAN
                    case 0xF9: // FYL2XP1
                        mask >>= 1;
                        mask &= static_cast<u8>(~1u);
                        return;
                    // FXTRACT replaces the input and pushes a second result.
                    case 0xF4:
                        mask = static_cast<u8>((mask & ~1u) << 1);
                        return;
                    // TOP-only operations rotate the logical view over unchanged physical slots.
                    case 0xF6: // FDECSTP
                        mask = static_cast<u8>((mask << 1) | (mask >> 7));
                        return;
                    case 0xF7: // FINCSTP
                        mask = static_cast<u8>((mask >> 1) | (mask << 7));
                        return;
                    case 0xFE: // FSIN: an out-of-range source is retained
                    case 0xFF: // FCOS
                        if (mask & 1) unknown = true;
                        return;
                    case 0xF2: // FPTAN: an in-range source pushes, out-of-range does not
                    case 0xFB: // FSINCOS
                        if (mask) unknown = true;
                        return;
                    default:
                        break;
                }
            }
            // Register arithmetic result: D8 ST0, DC ST(i), DE ST(i) and pops; old ST(i) is logical ST(i-1).
            if (op == 0xD8 && (rf == 0 || rf == 1 || rf >= 4)) {
                if (preserve_m64_arithmetic) mask &= static_cast<u8>(~1u);
                return;
            }
            if (op == 0xDC && (rf == 0 || rf == 1 || rf >= 4)) {
                if (!preserve_m64_arithmetic) {
                    if (mask) unknown = true;
                    return;
                }
                mask &= static_cast<u8>(~(1u << (c.modrm & 7)));
                return;
            }
            if (op == 0xDE && (rf == 0 || rf == 1 || rf >= 4)) {
                const u8 sti = static_cast<u8>(c.modrm & 7);
                mask >>= 1;
                if (sti) mask &= static_cast<u8>(~(1u << (sti - 1)));
                return;
            }
            if (mask) unknown = true;
            return;
        }

        if (op == 0xDC) { // m64 arithmetic/compare
            if (rf == X87::OP_cmp) return;
            if (rf == X87::OP_cmpp) {
                mask >>= 1;
                return;
            }
            if (preserve_m64_arithmetic)
                mask |= 1;
            else
                mask &= static_cast<u8>(~1u);
            return;
        }
        if (op == 0xD8 || op == 0xDA || op == 0xDE) { // m32, m32int and m16int arithmetic/compare
            if (rf == X87::OP_cmp) return;
            if (rf == X87::OP_cmpp) {
                mask >>= 1;
                return;
            }
            if (preserve_m64_arithmetic) mask &= static_cast<u8>(~1u);
            else if (op != 0xD8 && mask) unknown = true;
            return;
        }
        if (op == 0xDD) {
            if (rf == 0) { // FLD m64
                mask = static_cast<u8>((mask << 1) | 1);
                return;
            }
            if (rf == 3) { // FSTP m64
                mask >>= 1;
                return;
            }
            if (rf == 4 || rf == 6) { // FRSTOR/FNSAVE rebuild or reset
                mask = 0;
                return;
            }
            if (rf == 2 || rf == 7) return; // FST m64 / FSTSW m16
        }

        if ((op == 0xDB && rf == 0) || (op == 0xDF && rf == 5)) {
            // FILD m32/m64 converts exactly; precision control applies to arithmetic results,
            // not loads.
            mask = static_cast<u8>((mask << 1) | 1);
            return;
        }

        if ((op == 0xD9 && rf == 0) || (op == 0xDB && rf == 5) ||
            (op == 0xDF && (rf == 0 || rf == 4))) {
            mask = static_cast<u8>(mask << 1);
            return;
        }
        if ((op == 0xD9 && rf == 3) || (op == 0xDB && (rf == 1 || rf == 3 || rf == 7)) ||
            (op == 0xDF && (rf == 1 || rf == 3 || rf == 6 || rf == 7))) {
            mask >>= 1;
            return;
        }
        if (!mask) return;
        unknown = true;
    }

    static void snapshot(state *st, native_block *nb, block_t &block, C *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto ts0 = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        st->snapshot_count++;
        st->snapshot_bytes += block.cells.size() * sizeof(cell_t);
        st->snapshot_repeats += !nb->cells.empty();
#endif
        if (!st->catalog_path.empty() && nb->catalog_current_order == UINT64_MAX)
            nb->catalog_current_order = st->catalog_current_seq.fetch_add(1, std::memory_order_relaxed);
        nb->region.reset();
        if (block.region_data()) {
            nb->region = std::make_unique<native_region_layout>();
            if (!snapshot_native_region(block, nb->cells, *nb->region)) abort();
            nb->cells.emplace_back();
        } else {
            assert(block.cells.size() == static_cast<size_t>(block.instruction_count) + 1);
            nb->cells.assign(block.cells.begin(), block.cells.end());
        }
        nb->icount = block.instruction_count;
        assert(nb->cells.size() == static_cast<size_t>(nb->icount) + 1);
        nb->source_count = 0;
        nb->extra_source_spans.clear();
        if (block.dispatch_source_count() > 2)
            nb->extra_source_spans.reserve(block.dispatch_source_count() - 2);
        nb->source_span_start[1] = UINT32_MAX;
        nb->source_span_end[1] = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        u32 source_bytes = 0;
#endif
        block.visit_source_spans([&](u32, u32 begin, u32 length) {
            const u32 n = nb->source_count++;
            const u32 end = begin + length;
#if defined(PC_CI_RUNTIME_PROFILES)
            source_bytes += length;
#endif
            if (n < 2) {
                nb->source_span_start[n] = begin;
                nb->source_span_end[n] = end;
            } else nb->extra_source_spans.push_back({begin, end});
        });
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->profile_map && st->profile_map_code) {
            typename state::profile_guest_snapshot saved;
            u64 hash = code_hashing::seed;
            for (u32 span = 0; span < nb->source_count; ++span) {
                const auto source = nb->source(span);
                const u32 start = source.begin, end = source.end;
                if (start == UINT32_MAX || end <= start) continue;
                const u8 *data = cpu->ram_at(start, end - start);
                if (!data) { saved.bytes.clear(); break; }
                saved.bytes.insert(saved.bytes.end(), data, data + end - start);
                hash = code_hashing::append(hash, data, end - start);
            }
            if (saved.bytes.size() == source_bytes && hash == block.code_hash) {
                saved.hash = hash;
                std::lock_guard<std::mutex> lock(st->profile_map_m);
                auto &slot = st->profile_guest_snapshots;
                if (auto it = slot.find(nb); it != slot.end()) {
                    if (it->second.bytes.empty()) it->second = std::move(saved);
                } else if (slot.size() < state::profile_capacity) {
                    slot.emplace(nb, std::move(saved));
                }
            }
        }
#endif
        u64 msum = 0;
        nb->mutates_mask = false;
        nb->synchronous_exit = false;
        bool shadow_successor_pending = false;
        for (u32 n = 0; n < nb->icount; n++) {
            msum += nb->cells[n].modeled_cycles;
            nb->mutates_mask |= mutates_dispatch_state(nb->cells[n]) ||
                                mutates_x87_control(nb->cells[n]) ||
                                (st->x87precision != X87::core::NATIVE_FP64 &&
                                 creates_x87_wide(nb->cells[n]));
            const bool native_hypercall_interior =
                (nb->cells[n].immediate0 & C::decoded_native_hypercall_interior) != 0;
            nb->synchronous_exit |=
                C::decoded_cell_may_set_synchronous_exit(
                    nb->cells[n], native_hypercall_interior);
            if (nb->cells[n].prefix_cycles & C::decoded_cell_shadow_successor)
                shadow_successor_pending = false;
            if (C::decoded_cell_starts_interrupt_shadow(nb->cells[n]))
                shadow_successor_pending = true;
        }
        nb->synchronous_exit |= shadow_successor_pending;
        assert(msum != 0);
        nb->modeled_sum = msum;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->compile_stage_report) {
            const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - ts0)
                                                .count());
            st->snapshot_ns_total.fetch_add(ns, std::memory_order_relaxed);
        }
#endif
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    static void note_adopt_time(state *st, std::chrono::steady_clock::time_point ta0) {
        if (!st->compile_stage_report) return;
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - ta0)
                                            .count());
        st->adopt_ns_total.fetch_add(ns, std::memory_order_relaxed);
        st->adopt_count.fetch_add(1, std::memory_order_relaxed);
    }
#endif

    static bool mutates_dispatch_state(const cell_t &c) {
        const u8 op = c.opcode;
        const u8 sub = static_cast<u8>((c.modrm >> 3) & 7);
        switch (op) {
            case 0x07: case 0x17: case 0x1F: // POP seg
            case 0x8E: // MOV Sreg, r/m
            case 0xC4: case 0xC5: // LES/LDS
            case 0x9A: case 0xEA: // far CALL/JMP
            case 0xCA: case 0xCB: // far RET
            case 0x9D: // POPF
            case 0xCC: case 0xCD: case 0xCE: case 0xCF: // INT/INTO/IRET
            case 0xF1: // INT1
                return true;
            case 0xFF: // far CALL/JMP m16:32
                if (sub == 3 || sub == 5) return true;
                break;
            default:
                break;
        }
        if (op != 0x0F) return false;
        switch (c.opcode2) {
            case 0x34: case 0x35: // SYSENTER/SYSEXIT
            case 0x00: case 0x01: // LLDT/LTR/LGDT/LIDT/LMSW/...
            case 0x20: case 0x21: case 0x22: case 0x23: // MOV CR/DR
            case 0xA1: case 0xA9: // POP FS/GS
            case 0xB2: case 0xB4: case 0xB5: // LSS/LFS/LGS
                return true;
            default:
                return false;
        }
    }

    static bool terminal_may_load_cs(const cell_t &c) {
        const u8 op = c.opcode, sub = static_cast<u8>((c.modrm >> 3) & 7);
        return op == 0x9A || op == 0xEA || (op >= 0xCA && op <= 0xCF) || op == 0xF1 ||
               (op == 0xFF && (sub == 3 || sub == 5)) ||
               (op == 0x0F && (c.opcode2 == 0x34 || c.opcode2 == 0x35));
    }

    // Packed conversions take MMX ownership only for a register CVTPI2PS source
    // or a CVTPS2PI/CVTTPS2PI destination. The memory CVTPI2PS form is XMM-only.
    static bool sse_mmx_ownership(const cell_t &c) {
        return c.opcode == 0x0F && !c.rep && c.osize32 &&
            ((c.opcode2 == 0x2A && c.ea.is_reg) || c.opcode2 == 0x2C || c.opcode2 == 0x2D);
    }

    static bool cfg_sse_inline_eligible(const cell_t &c) {
        if (c.opcode != 0x0F || !c.osize32 || c.has_lock ||
            (!c.ea.is_reg && !c.ea.address32)) return false;
        const u8 op = c.opcode2;
        if (c.rep) {
            if (c.rep != 0xF3) return false;
            return op == 0x10 || op == 0x11 || op == 0x2A || op == 0x2C || op == 0x2D ||
                op == 0x51 || op == 0x52 || op == 0x53 || op == 0x58 || op == 0x59 ||
                (op >= 0x5C && op <= 0x5F) || op == 0xC2;
        }
        if (op == 0xAE) {
            const u8 sub = (c.modrm >> 3) & 7;
            return c.ea.is_reg ? c.modrm == 0xF8 : sub == 2 || sub == 3;
        }
        if (op == 0x18) return !c.ea.is_reg && ((c.modrm >> 3) & 7) <= 3;
        if (op == 0x13 || op == 0x17 || op == 0x2B) return !c.ea.is_reg;
        if (op == 0x50) return c.ea.is_reg;
        return direct_sse_move_0f(op) || direct_sse_fp_0f(op);
    }

    enum cfg_family : u8 { CFG_INTEGER = 1, CFG_MMX = 2, CFG_X87 = 4 };

    // CPL 3: the PC's Win9x user code; the Xbox runs at CPL 0.
    static bool cfg_memory_cpl(u8 mode, bool fault_site_meta, bool supervisor_memory) {
        return fault_site_meta && (supervisor_memory || ((mode >> 3) & 3) == 3);
    }

    template<class CellAt>
    static u8 supported_cfg_cells(u32 count, CellAt cell_at, u8 mode,
                                  bool fault_site_meta, bool x87_enabled, bool x87_fast,
                                  bool supervisor_memory) {
#if (defined(__aarch64__) && X86_JIT_GPR_PIN_CALLER && X86_JIT_FLAG_NZCV) || defined(EMUSYNE_X64_PARA)
            u8 families = CFG_INTEGER;
            for (u32 n = 0; n < count; ++n) {
                const auto &c = cell_at(n);
                const u8 op = c.opcode;
                const u64 family = classify(c);
                const bool status = x87_fast && x87_status_inline_eligible(c);
                const bool pusha = pusha_popa_inline_eligible(c);
                bool scalar = ordinary_flagop_inline_eligible(c) || status || pusha;
                bool memory = (status && !c.ea.is_reg) || pusha;
                const bool sse = family == XNF_SSE && cfg_sse_inline_eligible(c);
                switch (family) {
                    case XNF_SSE:
                        scalar = sse;
                        memory = !c.ea.is_reg && c.opcode2 != 0x18;
                        break;
                    case XNF_MOV:
                        scalar = true;
                        memory = op >= 0xA0 && op <= 0xA3 ? true :
                            op >= 0xB0 && op <= 0xBF ? false : !c.ea.is_reg;
                        break;
                    case XNF_ALU:
                        scalar = true;
                        memory = (op <= 0x3D && (op & 7) >= 4) ||
                            op == 0xA8 || op == 0xA9 ? false : !c.ea.is_reg;
                        break;
                    case XNF_INCDEC:
                        scalar = true; memory = !(op >= 0x40 && op <= 0x4F) && !c.ea.is_reg;
                        break;
                    case XNF_XCHG:
                        scalar = true; memory = !(op >= 0x90 && op <= 0x97) && !c.ea.is_reg;
                        break;
                    case XNF_LEA: case XNF_CONV: case XNF_BSWAP: case XNF_CPUID:
                        scalar = true; break;
                    case XNF_MISC:
                        scalar = true; memory = op == 0xD7; break;
                    case XNF_MOVX: case XNF_SETCC: case XNF_IMUL: case XNF_SHIFT:
                    case XNF_CMOV: case XNF_BITSCAN: case XNF_XADD: case XNF_CMPXCHG:
                    case XNF_DSHIFT: case XNF_BT: case XNF_SEGRD: case XNF_CX8:
                        scalar = true; memory = !c.ea.is_reg; break;
                    case XNF_MULDIV:
                        scalar = ((c.modrm >> 3) & 7) < 6;
                        memory = !c.ea.is_reg;
                        break;
                    case XNF_STACK:
                        scalar = op != 0x9D;
                        memory = true;
                        break;
                    case XNF_CALLRET:
                        scalar = true; memory = true;
                        break;
                    case XNF_INDIR:
                        // CALL first reads its target, then writes the return
                        // address; JMP has only the optional target read.
                        scalar = true;
                        memory = ((c.modrm >> 3) & 7) == 2 || !c.ea.is_reg;
                        break;
                    default: break;
                }
                scalar &= !memory || cfg_memory_cpl(mode, fault_site_meta, supervisor_memory);
                const bool near_conditional = op == 0x0F && c.opcode2 >= 0x80 && c.opcode2 <= 0x8F;
                const bool mmx_cell =
                    (family == XNF_MMX || (sse && sse_mmx_ownership(c))) &&
                    (c.ea.is_reg || c.opcode2 == 0x77 ||
                        cfg_memory_cpl(mode, fault_site_meta, supervisor_memory));
                const bool x87_cell =
                    (c.ea.is_reg || fault_site_meta) &&
                    op >= 0xD8 && op <= 0xDF && x87_inline_kind(c) &&
                    x87_enabled;
                if (mmx_cell) families |= CFG_MMX;
                if (x87_cell) families |= CFG_X87;
                // F3 selects scalar SSE semantics; it is not a REP loop.
                if (c.has_lock || (c.rep && !sse) || !(scalar || (c.osize32 &&
                    (near_conditional || mmx_cell || x87_cell ||
                     op == 0xE9 || op == 0xEB || (op >= 0x70 && op <= 0x7F))))) {
                    return 0;
                }
            }
            if ((families & (CFG_MMX | CFG_X87)) == (CFG_MMX | CFG_X87)) return 0;
            return families;
#else
            return 0;
#endif
    }

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static bool select_compile_diagnostic(state *st, const native_block *nb,
                                           cfg_diagnostic::stage phase) {
        if (!st->compile_diagnostics) return false;
        u32 linear_pc = nb->dbg_eip;
        return st->compile_diagnostics->matches(nb->dbg_eip, nb->icount, [&](size_t n) {
            if (nb->region) return nb->dbg_eip + nb->region->sites[n].guest_offset;
            const u32 pc = linear_pc;
            linear_pc += nb->cells[n].length;
            return pc;
        }) && st->compile_diagnostics->take(phase);
    }

    static void describe_native(const native_block *nb, cfg_diagnostic::stage phase,
                                u8 x87_slots = 0, bool x87_dual = false) {
        u32 linear_pc = nb->dbg_eip;
        fprintf(stderr,
            "[x86-cfg-native] phase=%s entry=%08x phys=%08x hash=%016llx nodes=%u "
            "blocks=%zu bytes=%zu fp=%u slots=%02x dual=%u\n",
            phase == cfg_diagnostic::stage::installed ? "installed" : "compiled",
            nb->dbg_eip, nb->key.physical_start, (unsigned long long)nb->key.code_hash,
            nb->icount, nb->region ? nb->region->blocks.size() : 0,
            static_cast<size_t>(nb->machine_code_len), u32(nb->fp_variant), x87_slots, x87_dual);
        if (phase == cfg_diagnostic::stage::installed) return;
        linear_pc = nb->dbg_eip;
        for (u32 n = 0; n < nb->icount; ++n) {
            const auto &c = nb->cells[n];
            const u32 pc = nb->region ? nb->dbg_eip + nb->region->sites[n].guest_offset : linear_pc;
            cfg_diagnostic::cell(n, pc, nb->region ? nb->region->sites[n].block : 0, c);
            linear_pc += c.length;
        }
        if (nb->region) for (u32 b = 0; b < nb->region->blocks.size(); ++b) {
            const auto &block = nb->region->blocks[b];
            fprintf(stderr, "[x86-cfg-bb] bb=%u first=%u count=%u cycles=%u terminal=%u\n",
                b, block.first, block.count, block.raw_cycles, u32(block.terminal));
            for (const auto &edge : block.successors)
                fprintf(stderr, "[x86-cfg-edge] bb=%u pc=%08x target=%u stop=%u check=%u\n",
                    b, nb->dbg_eip + edge.guest_offset, edge.block,
                    u32(edge.reason), edge.checkpoint);
        }
    }

#endif

    static bool supported_block(state *st, native_block *nb) {
        if (nb->region) {
            const bool x87_notes = st->x87notemode == X87_NOTE_NONE ||
                (st->x87notemode == X87_NOTE_SPECIALIZED && (nb->key.mode & 6) == 2);
            const bool x87_enabled = x87_notes &&
                st->x87fast && st->x87inline && nb->snap_x87mode == 2 &&
                nb->fp_variant != FPV_ANY;
            const u8 families = supported_cfg_cells(nb->icount,
                [&](u32 n) -> const cell_t & { return nb->cells[n]; },
                nb->key.mode, st->fault_site_meta, x87_enabled, st->x87fast,
                st->region_supervisor_memory);
            if (!families) return false;
            if (families & CFG_X87) {
                const u64 required = x87_precision_req(st, nb->fp_variant) | C::NSM_FPU_OK;
                if ((nb->snap_mask & required) != required) return false;
            }
        }
        for (u32 n = 0; n < nb->icount; n++) {
            const cell_t &cell = nb->cells[n];
            const bool reserved_hypercall =
                cell.opcode == 0x0F && cell.opcode2 == 0xFF &&
                (cell.immediate0 & (C::decoded_native_hypercall_interior |
                                    C::decoded_native_hypercall_service |
                                    C::decoded_native_hypercall_terminal)) == 0;
            if (reserved_hypercall) {
#if defined(PC_CI_RUNTIME_PROFILES)
                st->bail[bail_key(nb->cells[n])].fetch_add(1, std::memory_order_relaxed);
                st->rejects.fetch_add(1, std::memory_order_relaxed);
#endif
                return false;
            }
            const u64 fam = classify(nb->cells[n]);
            const bool last = n + 1 == nb->icount;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (fam && !(st->diagnostics.family_mask & fam)) {
#if defined(PC_CI_RUNTIME_PROFILES)
                st->bail[bail_key(nb->cells[n])].fetch_add(1, std::memory_order_relaxed);
                st->rejects.fetch_add(1, std::memory_order_relaxed);
#endif
                return false;
            }
#endif
            if (!fam) {
                native_hypercall_plan hyper_plan{};
                const bool direct_hypercall =
                    nb->cells[n].opcode == 0x0F && nb->cells[n].opcode2 == 0xFF &&
                    (nb->cells[n].immediate0 & (C::decoded_native_hypercall_interior |
                                              C::decoded_native_hypercall_terminal)) &&
                    st->native_hypercall_plan &&
                    st->native_hypercall_plan(
                        static_cast<u8>(nb->cells[n].immediate0), hyper_plan);
                const bool fused_shadow_writer =
                    C::decoded_cell_starts_interrupt_shadow(nb->cells[n]) &&
                    n + 1 < nb->icount &&
                    (nb->cells[n + 1].prefix_cycles &
                     C::decoded_cell_shadow_successor);
                if (!direct_hypercall &&
                    (!st->ccall ||
                     (!last && mutates_dispatch_state(nb->cells[n]) &&
                      !fused_shadow_writer))) {
#if defined(PC_CI_RUNTIME_PROFILES)
                    st->bail[bail_key(nb->cells[n])].fetch_add(1, std::memory_order_relaxed);
                    st->rejects.fetch_add(1, std::memory_order_relaxed);
#endif
                    return false;
                }
            }
        }
        return true;
    }

    struct x87_width_facts {
        u8 known{}, wide{};
        bool operator==(const x87_width_facts &) const = default;
        void meet(x87_width_facts other) {
            known &= other.known & ~(wide ^ other.wide);
            wide &= known;
        }

        void set(u32 slot, bool is_known, bool is_wide) {
            known = static_cast<u8>((known & ~(1u << slot)) | (is_known ? 1u << slot : 0));
            wide = static_cast<u8>((wide & ~(1u << slot)) | (is_known && is_wide ? 1u << slot : 0));
        }

        void copy(u32 dst, u32 src) { set(dst, known & (1u << src), wide & (1u << src)); }
        void push(bool is_known, bool is_wide) {
            known = static_cast<u8>(known << 1); wide = static_cast<u8>(wide << 1); set(0, is_known, is_wide);
        }

        void pop() {
            // A pop: the old ST0 becomes logical ST7.
            known = static_cast<u8>((known >> 1) | 0x80); wide >>= 1;
        }
    };
    static x87_width_facts transfer_x87_widths(const cell_t &c, x87_width_facts f) {
        if (c.opcode < 0xD8 || c.opcode > 0xDF) return f;
        if (x87_status_inline_eligible(c)) return f;
        const u32 kind = x87_inline_kind(c), sti = c.modrm & 7;
        switch (kind) {
            case XI_FLD32:
#ifdef PC_CI_NATIVE_X87_D9_SIMPLE_CONST_INLINE
            case XI_FLD1: case XI_FLDZ:
#endif
                f.push(true, false); break;
            case XI_FLD64: case XI_FILD32: case XI_FILD64: f.push(true, true); break;
            case XI_FLD_ST: f.push(f.known & (1u << sti), f.wide & (1u << sti)); break;
            case XI_FST_ST: case XI_FSTP_ST:
                f.copy(sti, 0); if (kind == XI_FSTP_ST) f.pop(); break;
            case XI_FXCH: {
                const auto before = f;
                f.copy(0, sti); f.set(sti, before.known & 1, before.wide & 1); break;
            }
            case XI_ARITH_STI:
                f.set(sti, true, false);
                if (c.opcode == 0xDE) f.pop();
                break;
            case XI_ARITH_REG: case XI_ARITH_M32: case XI_ARITH_I32: f.set(0, true, false); break;
            case XI_ARITH_M64: f.set(0, true, true); break;
            case XI_FSQRT: case XI_FRNDINT: f.set(0, true, false); break;
            case XI_FSTP32: case XI_FSTP64: case XI_FISTP32: case XI_FISTP64: f.pop(); break;
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
            case XI_FCOMPP: f.pop(); f.pop(); break;
            case XI_CMP_REG: case XI_CMP_M32: case XI_CMP_M64:
                if (((c.modrm >> 3) & 7) == X87::OP_cmpp) f.pop();
                break;
#endif
            case XI_FST32: case XI_FST64: case XI_FIST32: case XI_FCHS: case XI_FABS: break;
            default: return {};
        }
        return f;
    }

    static std::vector<x87_width_facts> region_x87_widths(const native_block &nb) {
        if (!nb.region) return {};
        const auto &blocks = nb.region->blocks;
        std::vector<x87_width_facts> incoming(blocks.size()), outgoing(blocks.size());
        std::vector<bool> reached(blocks.size());
        std::vector<std::vector<u32>> predecessors(blocks.size());
        for (u32 b = 0; b < blocks.size(); ++b)
            for (const auto &edge : blocks[b].successors)
                if (edge.block != region::no_index) predecessors[edge.block].push_back(b);
        bool changed;
        do {
            changed = false;
            for (u32 b = 0; b < blocks.size(); ++b) {
                bool live = b == 0;
                x87_width_facts before{u8(nb.fp_variant == FPV_32 ? 255 : 0), 0};
                for (u32 from : predecessors[b]) if (reached[from]) {
                    if (live) before.meet(outgoing[from]);
                    else { before = outgoing[from]; live = true; }
                }
                if (!live) continue;
                auto after = before;
                for (u32 n = blocks[b].first; n < blocks[b].first + blocks[b].count; ++n)
                    after = transfer_x87_widths(nb.cells[n], after);
                changed |= !reached[b] || !(incoming[b] == before) || !(outgoing[b] == after);
                reached[b] = true; incoming[b] = before; outgoing[b] = after;
            }
        } while (changed);
        std::vector<x87_width_facts> cells(nb.cells.size());
        for (u32 b = 0; b < blocks.size(); ++b) {
            auto f = incoming[b];
            for (u32 n = blocks[b].first; n < blocks[b].first + blocks[b].count; ++n) {
                cells[n] = f; f = transfer_x87_widths(nb.cells[n], f);
            }
        }
        return cells;
    }

    // P6 MUL keeps SZAP, BSF writes only ZF, rotates and CL counts may write nothing.
    static constexpr u8 FLV_CF = 1, FLV_PF = 2, FLV_AF = 4, FLV_ZF = 8, FLV_SF = 16, FLV_OF = 32;
    static constexpr u8 FLV_ALL = 63;
    static u8 condition_flag_reads(u32 cc) {
        static constexpr u8 reads[8] = {FLV_OF, FLV_CF, FLV_ZF, FLV_CF | FLV_ZF, FLV_SF, FLV_PF,
                                        FLV_SF | FLV_OF, FLV_ZF | FLV_SF | FLV_OF};
        return reads[(cc >> 1) & 7];
    }

    static std::pair<u8, u8> status_flag_effect(const cell_t &c) {
        const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
        constexpr u8 none = 0, all = FLV_ALL;
        if (op < 0x40 && (op & 7) < 6) // ALU rows; ADC/SBB read CF
            return {(op >> 3) == 2 || (op >> 3) == 3 ? FLV_CF : none, all};
        if (op >= 0x80 && op <= 0x83) return {sub == 2 || sub == 3 ? FLV_CF : none, all};
        if (op == 0x84 || op == 0x85 || op == 0xA8 || op == 0xA9) return {none, all};
        if ((op >= 0x40 && op <= 0x4F) || ((op == 0xFE || op == 0xFF) && sub <= 1))
            return {none, all & ~FLV_CF}; // INC/DEC
        if (op == 0xF6 || op == 0xF7) {
            if (sub <= 1 || sub == 3) return {none, all}; // TEST, NEG
            if (sub == 4 || sub == 5) return {none, FLV_CF | FLV_OF}; // MUL, IMUL
            return {none, none}; // NOT, DIV, IDIV
        }
        if (op == 0x69 || op == 0x6B) return {none, FLV_CF | FLV_OF};
        if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) {
            const u32 count = op >= 0xD2 ? 0 : op >= 0xD0 ? 1 : c.immediate0 & 31;
            return {sub == 2 || sub == 3 ? FLV_CF : none, count && sub >= 4 ? all : none};
        }
        if (op >= 0x70 && op <= 0x7F) return {condition_flag_reads(op), none};
        if (op == 0xE0 || op == 0xE1) return {FLV_ZF, none}; // LOOPNE, LOOPE
        if (op == 0x9E) return {none, all & ~FLV_OF}; // SAHF
        if (op == 0x9F) return {all & ~FLV_OF, none}; // LAHF
        if (op == 0xF5) return {FLV_CF, FLV_CF}; // CMC
        if (op == 0xF8 || op == 0xF9) return {none, FLV_CF}; // CLC, STC
        if (op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF) // CMPS, SCAS
            return {none, c.rep ? none : all};
        if ((op >= 0x86 && op <= 0x8B) || op == 0x8D || op == 0x8F ||
            (op >= 0x90 && op <= 0x99) || (op >= 0x50 && op <= 0x61) || op == 0x68 ||
            op == 0x6A || (op >= 0xA0 && op <= 0xA5) || (op >= 0xAA && op <= 0xAD) ||
            (op >= 0xB0 && op <= 0xBF) || (op >= 0xC6 && op <= 0xC9) || op == 0xD7 ||
            op == 0x9B || (op >= 0xFA && op <= 0xFD) || op == 0xE2 || op == 0xE3 ||
            op == 0xE8 || op == 0xE9 || op == 0xEB || op == 0xC2 || op == 0xC3 ||
            (op == 0xFF && (sub == 2 || sub == 4 || sub == 6)))
            return {none, none};
        if (op >= 0xD8 && op <= 0xDF) {
            if (!c.ea.is_reg) return {none, none};
            if ((op == 0xDA || op == 0xDB) && c.modrm < 0xE0) return {all, none}; // FCMOVcc
            if ((op == 0xDB || op == 0xDF) && c.modrm >= 0xE8 && c.modrm <= 0xF7)
                return {none, FLV_AF | FLV_SF | FLV_OF}; // F(U)COMI(P)
            return {none, none};
        }
        if (op != 0x0F) return {all, none};
        if ((op2 >= 0x80 && op2 <= 0x9F) || (op2 >= 0x40 && op2 <= 0x4F)) // Jcc, SETcc, CMOVcc
            return {condition_flag_reads(op2), none};
        if (op2 == 0xAF) return {none, FLV_CF | FLV_OF};
        if (op2 == 0xB0 || op2 == 0xB1 || op2 == 0xC0 || op2 == 0xC1 || op2 == 0x2E || op2 == 0x2F)
            return {none, all}; // CMPXCHG, XADD, (U)COMISS
        if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || (op2 == 0xBA && sub >= 4))
            return {none, FLV_CF};
        if (op2 == 0xBC || op2 == 0xBD || (op2 == 0xC7 && sub == 1)) return {none, FLV_ZF};
        if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
            (op2 >= 0xC8 && op2 <= 0xCF) || op2 == 0x31 || op2 == 0x1F || op2 == 0x18 ||
            op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD || // SHLD/SHRD: count may be 0
            (op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2D) ||
            (op2 >= 0x50 && op2 <= 0x7F) || op2 == 0xAE || op2 == 0xC2 ||
            (op2 >= 0xC4 && op2 <= 0xC6) || (op2 >= 0xD0 && op2 <= 0xFE))
            return {none, none}; // moves, extensions, MMX/SSE data
        return {all, none};
    }

    // Cannot raise a guest exception, whose frame would push EFLAGS.
    static bool status_flags_fault_free(const cell_t &c) {
        const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
        const bool reg = c.ea.is_reg;
        if (op < 0x40 && (op & 7) < 6) return (op & 7) >= 4 || reg; // ALU rows
        if ((op >= 0x40 && op <= 0x4F) || (op >= 0xB0 && op <= 0xBF) || op == 0x8D ||
            (op >= 0x90 && op <= 0x99) || op == 0xA8 || op == 0xA9 || op == 0x9E ||
            op == 0x9F || op == 0xF5 || (op >= 0xF8 && op <= 0xF9) || op == 0xFC || op == 0xFD)
            return true;
        if ((op >= 0x80 && op <= 0x8B) || op == 0x69 || op == 0x6B || op == 0xC0 || op == 0xC1 ||
            (op >= 0xD0 && op <= 0xD3))
            return reg;
        if (op == 0xF6 || op == 0xF7) return reg && sub != 6 && sub != 7; // DIV/IDIV: #DE
        if (op == 0xFE || op == 0xFF) return reg && sub <= 1;
        if (op != 0x0F) return false;
        if ((op2 >= 0xC8 && op2 <= 0xCF)) return true; // BSWAP
        if ((op2 >= 0x40 && op2 <= 0x4F) || (op2 >= 0x90 && op2 <= 0x9F) || op2 == 0xAF ||
            op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xA3 ||
            op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || op2 == 0xBA || op2 == 0xBC ||
            op2 == 0xBD || op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD)
            return reg;
        return false;
    }

    static bool status_flags_leave(const cell_t &c) {
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7;
        return (op >= 0x70 && op <= 0x7F) || (op >= 0xE0 && op <= 0xE3) ||
            (op >= 0xE8 && op <= 0xEB) || op == 0x9A || op == 0xC2 || op == 0xC3 ||
            (op >= 0xCA && op <= 0xCF) || (op == 0xFF && sub >= 2 && sub <= 5) ||
            (op == 0x0F && c.opcode2 >= 0x80 && c.opcode2 <= 0x8F);
    }

    static std::vector<u8> status_flags_live(const native_block &nb,
                                             std::vector<u8> *observed_out = nullptr) {
        std::vector<u8> live(nb.icount + 1, FLV_ALL), observed(nb.icount + 1, FLV_ALL);
        if (observed_out) observed_out->assign(nb.icount + 1, FLV_ALL);
        for (u32 n = nb.icount; n-- > 0;) {
            const cell_t &c = nb.cells[n];
            bool leaves = n + 1 == nb.icount || status_flags_leave(c);
            if (nb.region) {
                const auto &block = nb.region->blocks[nb.region->sites[n].block];
                leaves |= n + 1 == block.first + block.count;
            }
            const auto [reads, writes] = status_flag_effect(c);
            const u8 out = leaves ? FLV_ALL : live[n + 1];
            live[n] = static_cast<u8>((out & ~writes) | reads);
            const u8 seen = leaves ? FLV_ALL : observed[n + 1];
            if (observed_out) (*observed_out)[n] = seen;
            observed[n] = status_flags_fault_free(c) ? static_cast<u8>((seen & ~writes) | reads)
                                                      : FLV_ALL;
        }
        return live;
    }

    static std::array<MIR_var_t, 22> region_x87_publication_args() {
        return {{{MIR_T_P, "cpu"}, {MIR_T_I64, "top"}, {MIR_T_I64, "tags"},
                 {MIR_T_I64, "raw"}, {MIR_T_I64, "wide"}, {MIR_T_I64, "delta"},
                 {MIR_T_F, "f0"}, {MIR_T_F, "f1"}, {MIR_T_F, "f2"}, {MIR_T_F, "f3"},
                 {MIR_T_F, "f4"}, {MIR_T_F, "f5"}, {MIR_T_F, "f6"}, {MIR_T_F, "f7"},
                 {MIR_T_D, "d0"}, {MIR_T_D, "d1"}, {MIR_T_D, "d2"}, {MIR_T_D, "d3"},
                 {MIR_T_D, "d4"}, {MIR_T_D, "d5"}, {MIR_T_D, "d6"}, {MIR_T_D, "d7"}}};
    }

    static MIR_item_t emit_region_x87_publication_function(const ectx &owner) {
        if (!owner.region_x87_publisher) return nullptr;
        ectx p{};
        p.mc = owner.mc; p.st = owner.st; p.L = owner.L;
        auto args = region_x87_publication_args();
        MIR_type_t result = MIR_T_I64;
        p.fi = MIR_new_func_arr(p.mc, MIR_item_name(p.mc, owner.region_x87_publisher),
                               1, &result, args.size(), args.data());
        const auto arg = [&](u32 n) { return MIR_reg(p.mc, args[n].name, p.fi->u.func); };
        const auto temp = [&](const char *name) {
            return MIR_new_func_reg(p.mc, p.fi->u.func, MIR_T_I64, name);
        };
        p.cpu = arg(0); p.vtop = arg(1); p.xtags = arg(2); p.xraw = arg(3);
        p.region_x87_wide = arg(4);
        for (u32 n = 0; n < 8; ++n) {
            p.region_x87_payload[n] = arg(6 + n); p.region_x87_side[n] = arg(14 + n);
        }
        p.xmeta_shift = temp("shift"); p.xmeta_other = temp("other");
        p.xmeta_tmp = temp("meta"); p.t2 = temp("t2"); p.t3 = temp("t3");
        p.t4 = temp("t4"); p.gmask = temp("mask");
        p.x87_float_bank = p.region_x87_dual = true;
        p.vtop_valid = p.xmeta_valid = p.xmeta_dirty = true;
        p.x87_meta_spill(true);
        p.region_x87_publish_stores(p.r(arg(5)));
        p.put(MIR_new_ret_insn(p.mc, 1, p.r(p.gmask)));
        MIR_finish_func(p.mc);
        return p.fi;
    }

    // Inside the WHP partition every steady_clock read is a host service, a VM exit; the TSC is
    // not intercepted.
    static u64 compile_clock_ns() {
#if defined(__x86_64__)
        static std::atomic<f64> ns_per_tick{0.0};
        f64 factor = ns_per_tick.load(std::memory_order_relaxed);
        if (factor <= 0.0) {
            const auto t0 = std::chrono::steady_clock::now();
            const u64 c0 = __rdtsc();
            auto t1 = t0;
            while (t1 - t0 < std::chrono::milliseconds(2)) t1 = std::chrono::steady_clock::now();
            const u64 c1 = __rdtsc();
            factor = static_cast<f64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                         t1 - t0) .count()) / static_cast<f64>(c1 > c0 ? c1 - c0 : 1);
            ns_per_tick.store(factor, std::memory_order_relaxed);
        }
        return static_cast<u64>(static_cast<f64>(__rdtsc()) * factor);
#else
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()) .count());
#endif
    }

    static bool try_compile_para(MIR_context_t mc, state *st, native_block *nb, size_t ctx_index) {
#if X86_JIT_X64_PIN
        if (!st->para_enabled) return false;
        if (nb->para_attempted) return nb->para_body != nullptr;
        nb->para_attempted = true;
        nb->code_context = ctx_index;
        const u64 tc0 = compile_clock_ns();
        nb->fault_sites.clear();
        nb->fault_markers.clear();
        nb->reconstruction_recipes.clear();
        nb->shared_recipes = nullptr;
#if defined(PC_CI_RUNTIME_PROFILES)
        nb->profile_markers.clear();
#endif
        const bool compiled = compile_pinned_integer(mc, st, nb, ctx_index);
        if (!compiled) {
            st->para_reject_ns.fetch_add(compile_clock_ns() - tc0, std::memory_order_relaxed);
            st->para_rejects.fetch_add(1, std::memory_order_relaxed);
        }
        if (compiled) {
            const u64 ns = compile_clock_ns() - tc0;
            st->compile_ns_total.fetch_add(ns, std::memory_order_relaxed);
            st->para_compile_ns.fetch_add(ns, std::memory_order_relaxed);
            st->compiles.fetch_add(1, std::memory_order_relaxed);
#if defined(PC_CI_RUNTIME_PROFILES)
            u64 mx = st->compile_ns_max.load(std::memory_order_relaxed);
            while (ns > mx && !st->compile_ns_max.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {}
            if (st->compile_stage_report) st->frontend_ns_total.fetch_add(ns, std::memory_order_relaxed);
            if (st->compile_report) {
                const u32 frame = st->compile_report_frame.load(std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(st->compile_report_m);
                const auto pending = st->compile_report_pending.find(nb);
                if (pending != st->compile_report_pending.end()) {
                    st->compile_report_samples.push_back({nb, pending->second.frame, frame, ns,
                                                         pending->second.gameplay});
                    st->compile_report_pending.erase(pending);
                }
            }
#endif
            return true;
        }
        if (st->para_enabled && st->para_report) {
            st->para_reject_compiles[nb->para_reject_reason].fetch_add(1, std::memory_order_relaxed);
            st->para_opcode_compiles[nb->para_reject_opcode].fetch_add(1, std::memory_order_relaxed);
        }
#else
#endif
        return false;
    }

    static void compile_in(MIR_context_t mc, state *st, native_block *nb, size_t ctx_index) {
        std::unique_lock<std::mutex> context_lock(st->code_context_mutex[ctx_index], std::defer_lock);
        if (ctx_index) context_lock.lock();
        if (try_compile_para(mc, st, nb, ctx_index)) return;
        MIR_gen_set_optimize_level(mc, nb->optimization_level);
        nb->code_context = ctx_index;
        const u64 tc0_ns = compile_clock_ns();
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto tc0 = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
#endif
        nb->fault_sites.clear();
        nb->fault_markers.clear();
        nb->reconstruction_recipes.clear();
        nb->memory_access_recipes.clear();
        nb->checkpoint_exits.clear();
        nb->shared_recipes = nullptr;
#if defined(PC_CI_RUNTIME_PROFILES)
        nb->profile_markers.clear();
#endif
        const i32 s = st->seq.fetch_add(1, std::memory_order_relaxed);
        char nm[32];
        snprintf(nm, sizeof nm, "x86blk_%d", s);
        MIR_module_t mod = MIR_new_module(mc, nm);
        MIR_type_t rt = MIR_T_I64;
        char pn[40];
        snprintf(pn, sizeof pn, "x86pr_%d", s);
        MIR_item_t p_r = MIR_new_proto(mc, pn, 1, &rt, 3, MIR_T_P, "c", MIR_T_I64, "a", MIR_T_I64, "b");
        snprintf(pn, sizeof pn, "x86pw_%d", s);
        MIR_item_t p_w = MIR_new_proto(mc, pn, 0, nullptr, 4, MIR_T_P, "c", MIR_T_I64, "a",
                                       MIR_T_I64, "b", MIR_T_I64, "v");
        snprintf(pn, sizeof pn, "x86p1_%d", s);
        MIR_item_t p_c1 = MIR_new_proto(mc, pn, 0, nullptr, 2, MIR_T_P, "c", MIR_T_I64, "v");
        snprintf(pn, sizeof pn, "x86p0_%d", s);
        MIR_item_t p_r0 = MIR_new_proto(mc, pn, 1, &rt, 1, MIR_T_P, "c");
        snprintf(pn, sizeof pn, "x86px3_%d", s);
        MIR_item_t p_x3 = MIR_new_proto(mc, pn, 1, &rt, 4, MIR_T_P, "c", MIR_T_I64, "a",
                                        MIR_T_I64, "b", MIR_T_I64, "v");
        snprintf(pn, sizeof pn, "x86pxs_%d", s);
        MIR_item_t p_xspill = MIR_new_proto(
            mc, pn, 1, &rt, 10, MIR_T_P, "c", MIR_T_I64, "mask", MIR_T_I64, "b0",
            MIR_T_I64, "b1", MIR_T_I64, "b2", MIR_T_I64, "b3", MIR_T_I64, "b4",
            MIR_T_I64, "b5", MIR_T_I64, "b6", MIR_T_I64, "b7");
        MIR_item_t fi = MIR_new_func(mc, nm, 0, nullptr, 0);
        ectx::fresh_temps();
        MIR_func_t fn = fi->u.func;
#if defined(__aarch64__)
        fn->aarch64_preserve_none_p = true;
        if (st->dynamic_timing) {
            fn->machine_code_fault_store = &note_checkpoint_exit;
            fn->machine_code_fault_store_data = nb;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->profile_map) {
            fn->machine_code_seam = [](void *opaque, void *code, size_t bytes, uint64_t, size_t) {
                record_profile_driver(static_cast<state *>(opaque), code, bytes,
                                      {{0, PM_NATIVE_C_SEAM, 0}});
            };
            fn->machine_code_seam_data = st;
        }
#endif
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        fn->machine_code_prefix_p = true;
#endif
        machine_marker_sink marker_sink{nb
#if defined(PC_CI_RUNTIME_PROFILES)
            , st->profile_map ? &nb->profile_markers : nullptr
#endif
        };
        if (st->fault_site_meta
#if defined(PC_CI_RUNTIME_PROFILES)
            || st->profile_map
#endif
        ) {
            fn->machine_code_marker = &note_machine_marker;
            fn->machine_code_marker_data = &marker_sink;
        }

        const x86_mir_layout &L = st->layout;
        typename ectx::ci_exit_state ci_exit;
        ectx e{};
        e.region_ci_exit = &ci_exit;
        e.mc = mc;
        e.fi = fi;
        e.L = &L;
        e.st = st;
        e.nb = nb;
        e.sse_fast = st->sse_fast &&
            (st->sse_mxcsr_sample.load(std::memory_order_relaxed) & 0x9fc0u) == 0x1f80u;
        e.cells = nb->cells.data();
        e.ncells = nb->icount;
        std::vector<u8> flags_out;
        const std::vector<u8> flags_live = status_flags_live(*nb, &flags_out);
        e.flags_live = flags_live.data();
        e.flags_out = flags_out.data();
        e.cpl = static_cast<u8>((nb->key.mode >> 3) & 3);
        e.snap = nb->snap_mask;
#if defined(__aarch64__)
        if ((nb->snap_mask & C::NSM_CS_PIN_MASK) && nb->cs_pin_limit && (nb->key.mode & 1) &&
            baseline_within_cs_pin(*nb)) {
            bool cs_operand = false;
            for (u32 n = 0; n < nb->icount; ++n) cs_operand |= nb->cells[n].seg_override == SEG_CS;
            if (!cs_operand) {
                e.cs_pin_bit = nb->snap_mask & C::NSM_CS_PIN_MASK;
                e.snap |= C::NSM_CS4G | (C::NSM_FLAT0 << SEG_CS);
                st->mir_cs_pinned++;
            }
        }
#endif
        e.raw_read = !nb->checked_memory && (e.cpl == 3 || e.cpl == 0);
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        e.raw_read = !nb->checked_memory && (e.snap & C::NSM_HOST_MMU);
#endif
        e.raw_write = !nb->checked_memory && (e.cpl == 3 || e.cpl == 0);
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        e.raw_write = e.raw_read;
#endif
        e.el1_direct_read = st->el1_direct_read && e.cpl == 3;
        e.x87_double = nb->fp_variant == FPV_64;
        e.x87_wide_compile_unknown = nb->fp_variant == FPV_32_WIDE;
        e.x87_float_bank = st->x87precision == X87::core::NATIVE_FP32;
        e.x87_bulk_spill = st->x87bulkspill;
        e.x87_note_mode = st->x87notemode;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        e.lockstep_block = st->diagnostics.replay.enabled &&
            (st->diagnostics.replay.linked || st->diagnostics.replay.selects(nb->dbg_eip));
        e.raw_watch_block = !st->memory_watch.physical_bytes.empty();
#endif
        e.p_r = p_r;
        e.p_w = p_w;
        e.p_c1 = p_c1;
        e.p_r0 = p_r0;
        e.p_x3 = p_x3;
        e.p_xspill = p_xspill;
        e.cpu = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gcpu", X86_JIT_HR_CPU);
#if X86_JIT_X64_PIN
        e.gret = MIR_new_func_reg(mc, fn, MIR_T_I64, "gret");
#else
        e.gret = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gret", X86_JIT_HR_RET);
#endif
#if X86_JIT_PC_RESIDENT
        e.gpc = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gpc", X86_JIT_HR_PC);
#endif
#if X86_JIT_X64_PIN || (X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER)
        e.gmask = MIR_new_func_reg(mc, fn, MIR_T_I64, "gmask");
#else
        e.gmask = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gmask", X86_JIT_HR_MASK);
#endif
#if X86_JIT_SHARED_BOUNDARY
#if !X86_JIT_GPR_PIN || X86_JIT_GPR_PIN_CALLER
#if X86_JIT_X64_PIN
        e.gsource = MIR_new_func_reg(mc, fn, MIR_T_I64, "gsource");
#else
        e.gsource = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gsource", X86_JIT_HR_SOURCE);
#endif
        e.gentry = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gentry", X86_JIT_HR_ENTRY);
#endif
#else
        e.gnext = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gnext", X86_JIT_HR_NEXT);
#endif
        const auto NR = [&](const char *n2) { return MIR_new_func_reg(mc, fn, MIR_T_I64, n2); };
        e.veip = NR("veip");
        if (nb->region) {
#if X86_JIT_PC_RESIDENT
            e.region_pc = e.gpc;
#else
            e.region_pc = NR("region_pc");
#endif
        }
        e.gbudget = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gbudget", X86_JIT_HR_BUDGET);
#if defined(__aarch64__)
        if (st->dynamic_timing) e.checkpoint_base = NR("checkpoint_base");
#endif
        e.tclk = NR("tclk");
        e.tclk2 = NR("tclk2");
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.region_retired = nb->region ? NR("region_retired") : MIR_NON_VAR;
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (nb->region && st->diagnostics.cfg_path_eip && nb->dbg_eip == st->diagnostics.cfg_path_eip) {
            e.cfg_trace_count_ptr = NR("cfg_trace_count_ptr");
            e.cfg_trace_count = NR("cfg_trace_count");
            e.cfg_trace_slot = NR("cfg_trace_slot");
            e.cfg_trace_master = NR("cfg_trace_master");
            e.cfg_trace_lhs = NR("cfg_trace_lhs");
            e.cfg_trace_rhs = NR("cfg_trace_rhs");
        }
#endif
        if (nb->region) for (u32 n = 0; n < nb->icount; ++n) {
            const auto &c = nb->cells[n];
            const bool conversion = classify(c) == XNF_SSE && sse_mmx_ownership(c);
            if (classify(c) != XNF_MMX && !conversion) continue;
            if (e.region_mmx_ready == MIR_NON_VAR) e.region_mmx_ready = NR("region_mmx_ready");
            const u8 op = c.opcode2;
            if ((conversion && op == 0x2A) || op == 0x77 || op == 0x7E || op == 0xc5 || op == 0xd7 || op == 0xe7 ||
                op == 0xf7 || (op == 0x7F && !c.ea.is_reg)) continue;
            const u32 dst = (op >= 0x71 && op <= 0x73) || op == 0x7F
                ? c.modrm & 7 : (c.modrm >> 3) & 7;
            e.region_mmx_writes |= 1u << dst;
        }
        const auto region_widths = region_x87_widths(*nb);
        std::vector<MIR_label_t> region_labels;
        std::vector<bool> region_mmx_entry_ready;
        if (e.region_mmx_ready != MIR_NON_VAR) {
            const auto &blocks = nb->region->blocks;
            std::vector<std::vector<u32>> predecessors(blocks.size());
            for (u32 b = 0; b < blocks.size(); ++b)
                for (const auto &edge : blocks[b].successors)
                    if (edge.block != region::no_index) predecessors[edge.block].push_back(b);
            region_mmx_entry_ready.assign(blocks.size(), true);
            std::vector<bool> outgoing(blocks.size(), true);
            bool changed;
            do {
                changed = false;
                for (u32 b = 0; b < blocks.size(); ++b) {
                    bool ready = b != 0 && !predecessors[b].empty();
                    for (u32 from : predecessors[b]) ready = ready && outgoing[from];
                    bool after = ready;
                    for (u32 n = blocks[b].first; n < blocks[b].first + blocks[b].count; ++n)
                        if (classify(nb->cells[n]) == XNF_MMX ||
                            (classify(nb->cells[n]) == XNF_SSE && sse_mmx_ownership(nb->cells[n])))
                            after = nb->cells[n].opcode2 != 0x77;
                    changed |= ready != region_mmx_entry_ready[b] || after != outgoing[b];
                    region_mmx_entry_ready[b] = ready;
                    outgoing[b] = after;
                }
            } while (changed);
        }
        MIR_label_t region_exit{};
        if (nb->region) {
            for (size_t n = 0; n < nb->region->blocks.size(); ++n) region_labels.push_back(e.lab());
            region_exit = e.lab();
        }
        e.t0 = NR("t0"); e.t1 = NR("t1"); e.t2 = NR("t2"); e.t3 = NR("t3");
        e.t4 = NR("t4"); e.t5 = NR("t5"); e.raw_probe = NR("raw_probe");
        if (nb->checked_memory || !nb->checked_memory_cells.empty())
            e.checked_helper_raw = NR("checked_helper_raw");
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        e.lockstep_raw_linear = NR("lockstep_raw_linear");
        e.lockstep_segment_base = NR("lockstep_segment_base");
        e.raw_watch_value = NR("raw_watch_value");
        e.native_load_watch_address = NR("native_load_watch_address");
#endif
        e.oa = NR("oa"); e.ob = NR("ob"); e.ores = NR("ores");
        e.tval = NR("tval"); e.tea = NR("tea"); e.tcnt = NR("tcnt");
        e.taddr = NR("taddr"); e.tfn = NR("tfn");
        e.rmwa = NR("rmwa"); e.rmwe = NR("rmwe"); e.rmwm = NR("rmwm");
#if X86_JIT_X64_PIN
        e.tpiece = NR("tpiece");
#endif
#if defined(PC_CI_NATIVE_RAW_BLOCK_BASE)
        e.raw_read_base = NR("raw_read_base");
        e.raw_write_base = NR("raw_write_base");
#endif
        for (u32 n = 0; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "xb%u", n);
            e.xbits[n] = NR(rn);
        }
#if X86_JIT_GPR_PIN
        static constexpr const char *ghr[8] = {
            X86_JIT_HR_G0, X86_JIT_HR_G1, X86_JIT_HR_G2, X86_JIT_HR_G3,
            X86_JIT_HR_G4, X86_JIT_HR_G5, X86_JIT_HR_G6, X86_JIT_HR_G7
        };
        for (u32 n = 0; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "gg%u", n);
            e.greg[n] = MIR_new_global_func_reg(mc, fn, MIR_T_I64, rn, ghr[n]);
            e.gload[n] = true;
        }
#elif X86_JIT_REGPIN_COUNT
        e.greg[0] = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gg0", X86_JIT_HR_G0);
        e.gload[0] = true;
#endif
        for (u32 n = X86_JIT_REGPIN_COUNT; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "g%u", n);
            e.greg[n] = NR(rn);
        }
        // Darwin reserves r18.
#if defined(__aarch64__)
        static constexpr const char *flag_hr[6] = {
            "r6", "r12", "r13", "r14", "r16",
#if X86_JIT_GPR_PIN_CALLER
            X86_JIT_HR_FLAG5
#else
            "r17"
#endif
        };
#endif
        for (u32 n = 0; n < 6; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "f%u", n);
            const char *nzcv_hr = n == 0 ? "r6" : n == 1 ? "r12" : nullptr;
            if (X86_JIT_FLAG_NZCV && nzcv_hr)
                e.freg[n] = MIR_new_global_func_reg(mc, fn, MIR_T_I64, rn, nzcv_hr);
            else if (X86_JIT_FLAG_NZCV)
                e.freg[n] = NR(rn);
#if defined(__aarch64__)
            else if (st->fault_flag_pin)
                e.freg[n] = MIR_new_global_func_reg(mc, fn, MIR_T_I64, rn, flag_hr[n]);
#endif
            else
                e.freg[n] = NR(rn);
        }
        e.fpack_tmp = NR("fpacktmp");
        e.fparity_tmp = NR("fparitytmp");
        e.pstate_branch_tmp = NR("pstate_branch_tmp");
        e.pstate_compare_tmp = NR("pstate_compare_tmp");
        e.pstate_save_tmp = NR("pstate_save_tmp");
        e.fcarry_tmp = NR("fcarry_tmp");
        e.faux_tmp = NR("faux_tmp");
#if defined(PC_CI_RUNTIME_PROFILES)
        e.diag_addr = NR("diag_addr");
        e.diag_val = NR("diag_val");
#endif
        const auto NRX = [&](const char *n2) {
            return MIR_new_func_reg(mc, fn, e.x87_double ? MIR_T_D : MIR_T_F, n2);
        };
        for (u32 n = 0; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "fx%u", n);
            e.xs[n].v = NRX(rn);
            e.xbase[n] = e.xs[n].v;
        }
        e.fvt = NRX("fvt");
        e.fvu = NRX("fvu");
        e.f32tmp = MIR_new_func_reg(mc, fn, MIR_T_F, "f32tmp");
        e.f64tmp = MIR_new_func_reg(mc, fn, MIR_T_D, "f64tmp");
        e.f64cmp = MIR_new_func_reg(mc, fn, MIR_T_D, "f64cmp");
        e.f64res = MIR_new_func_reg(mc, fn, MIR_T_D, "f64res");
        e.mmxa = MIR_new_func_reg(mc, fn, MIR_T_D, "mmxa");
        e.mmxb = MIR_new_func_reg(mc, fn, MIR_T_D, "mmxb");
        e.mmxr = MIR_new_func_reg(mc, fn, MIR_T_D, "mmxr");
        for (u32 n = 0; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "mm%u", n);
            e.mmx[n].v = MIR_new_func_reg(mc, fn, MIR_T_D, rn);
        }
        e.xlea = NR("xlea");
        e.xprev_opc = NR("xprev_opc");
        e.xprev_io = NR("xprev_io");
        e.xprev_is = NR("xprev_is");
        e.xprev_do = NR("xprev_do");
        e.xprev_ds = NR("xprev_ds");
        e.vtop = NR("vtop");
        e.xtags = NR("xtags");
        e.xraw = NR("xraw");
        e.xmeta_shift = NR("xmeta_shift");
        e.xmeta_other = NR("xmeta_other");
        e.xmeta_tmp = NR("xmeta_tmp");
        e.x87_compare_ah = NR("x87_compare_ah");
        e.x87_spill_fn = e.x87_bulk_spill
            ? (e.x87_double ? reinterpret_cast<const void *>(&h_x87_spill_all64)
                            : reinterpret_cast<const void *>(&h_x87_spill_all32))
            : (e.x87_double ? reinterpret_cast<const void *>(&h_x87_spill64)
                            : reinterpret_cast<const void *>(&h_x87_spill32));
        const u64 fp_req = nb->fp_variant == FPV_ANY ? 0 : x87_precision_req(st, nb->fp_variant);
        if (st->x87fast && st->x87inline &&
            nb->snap_x87mode == 2 && fp_req &&
            (nb->snap_mask & (fp_req | C::NSM_FPU_OK)) == (fp_req | C::NSM_FPU_OK)) {
            for (u32 n = 0; n < nb->icount; n++)
                if (x87_inline_kind(nb->cells[n])) {
                    e.x87_inline = true;
                    e.req |= fp_req | C::NSM_FPU_OK;
                    break;
                }
        }
        e.prefix.resize(nb->icount + 1);
        e.offs.resize(nb->icount + 1);
        for (u32 n = 0; n < nb->icount; n++) {
            e.prefix[n + 1] = e.prefix[n] + nb->cells[n].modeled_cycles;
            e.offs[n + 1] = e.offs[n] + nb->cells[n].length;
        }
        if (nb->region) for (u32 n = 0; n < nb->icount; ++n) {
            e.prefix[n] = nb->region->sites[n].local_cycles;
            e.offs[n] = nb->region->sites[n].guest_offset;
        }
        e.Lexit = e.lab();
#if X86_JIT_X64_PIN
        e.e2(MIR_MOV, e.r(e.t0), e.i(reinterpret_cast<i64>(&st->driver_cold_resume)));
        e.e2(MIR_MOV, e.r(e.gret), e.m(MIR_T_I64, 0, e.t0));
        e.e2(MIR_MOV, e.r(e.gmask), e.m(MIR_T_I64, L.nsm, e.cpu));
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        MIR_label_t Lvolatile_entry = e.lab();
        MIR_label_t Lvolatile_fail = e.lab();
        e.place(Lvolatile_entry);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_ENTRY);
#endif
        bool self_loop = X86_JIT_SOURCE_BOUNDARY && !nb->region && !nb->mutates_mask &&
            !nb->synchronous_exit && C::decoded_block_self_loop(nb->cells.data(), nb->icount);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        self_loop = self_loop && !st->boundary_diagnostics.force_every_boundary &&
            !st->boundary_diagnostics.force_window.has_value();
#endif
        MIR_label_t Lself_loop = nullptr;
        if (self_loop) {
            Lself_loop = e.lab();
            e.place(Lself_loop);
        }
#if defined(X86_SLOW_PROFILE)
        if (st->slow_census) {
            const u32 family = slow_profile::family(nb->cells.data(), nb->icount);
            MIR_label_t skip = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.slow_counts, e.cpu));
            e.br(MIR_BEQ, skip, e.r(e.t0), e.i(0));
            e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I64, family * sizeof(u64), e.t0));
            e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_I64, family * sizeof(u64), e.t0), e.r(e.t1));
            e.place(skip);
        }
#endif
#if !X86_JIT_SHARED_BOUNDARY
        e.e2(MIR_MOV, e.r(e.gnext), e.r(e.gret));
#endif
#if defined(PC_CI_NATIVE_RAW_BLOCK_BASE)
        if (e.raw_read)
            e.e2(MIR_MOV, e.r(e.raw_read_base), e.m(MIR_T_I64, L.hread, e.cpu));
        if (e.raw_write)
            e.e2(MIR_MOV, e.r(e.raw_write_base), e.m(MIR_T_I64, L.hwrite, e.cpu));
#endif
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_MOV, e.r(e.veip), e.r(e.gpc));
#else
        e.e2(MIR_MOV, e.r(e.veip), e.m(MIR_T_U32, L.eip, e.cpu));
#endif
        if (st->para_enabled && st->para_report) {
            for (u64 *counter : {&st->para_reject_entries[nb->para_reject_reason],
                              &st->para_opcode_entries[nb->para_reject_opcode]}) {
                e.e2(MIR_MOV, e.r(e.t1), e.i(reinterpret_cast<i64>(counter)));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t1));
                e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(1));
                e.e2(MIR_MOV, e.m(MIR_T_I64, 0, e.t1), e.r(e.t0));
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->frame_coverage) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.frame_native_blocks, e.cpu));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.frame_native_blocks, e.cpu), e.r(e.t0));
            if (!nb->region) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.frame_native_cells, e.cpu));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(nb->icount));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.frame_native_cells, e.cpu), e.r(e.t0));
            u32 x87_cells = 0;
            for (u32 n = 0; n < nb->icount; n++)
                x87_cells += nb->cells[n].opcode >= 0xD8 && nb->cells[n].opcode <= 0xDF;
            if (x87_cells) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.frame_native_x87, e.cpu));
                e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(x87_cells));
                e.e2(MIR_MOV, e.m(MIR_T_I64, L.frame_native_x87, e.cpu), e.r(e.t0));
            }
            }
        }
#endif
        if (nb->region || st->fault_site_meta)
            for (u32 n = 0; n < 8; ++n) e.GR(n);
#if !X86_JIT_FLAG_NZCV
        e.fload_all();
#endif
        if (!(e.snap & C::NSM_CS4G) || !(nb->key.mode & 1)) {
            MIR_label_t bad = e.lab(), valid = e.lab();
            u32 end_offset = e.offs[e.ncells];
            if (nb->region) {
                end_offset = 0;
                for (const auto &site : nb->region->sites)
                    end_offset = std::max(end_offset, site.next_offset);
            }
            e.e3(MIR_ADD, e.r(e.t1), e.r(e.veip), e.i(end_offset));
            if (!(nb->key.mode & 1)) e.br(MIR_UBGT, bad, e.r(e.t1), e.i(0xffff));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.sgd(SEG_CS, L.sg_limit), e.cpu));
            e.br(MIR_UBLE, valid, e.r(e.t1), e.r(e.t0));
            e.place(bad);
            ectx cold = e;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            if (nb->region) cold.e2(MIR_MOV, cold.r(cold.region_retired), cold.i(0));
#endif
            emit_indexed_ci_bail(cold, nb, 0);
            e.cfg_reachable = false;
            e.place(valid);
        } else e.req |= C::NSM_CS4G;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.slow_rep_blocks) for (u32 k = 0; k < e.ncells; ++k) {
            const auto &cell = nb->cells[k];
            const u8 op = cell.opcode;
            if (((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) &&
                cell.asize32 && cell.rep) { e.block_force_slow = true; break; }
        }
#endif
#if defined(PC_CI_NATIVE_LINKED_CI_DIAG)
        MIR_label_t Llinked_ci = e.lab();
        e.jmp(Llinked_ci);
        ectx req_probe = e;
        for (req_probe.k = 0; req_probe.k < req_probe.ncells; req_probe.k++)
            emit_cell_production(req_probe, nb);
        req_probe.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        req_probe.mmx_spill(false);
        req_probe.xmm_spill(false);
        req_probe.x87_spill(false);
        req_probe.flush_cfg_trampolines();
        e.req = req_probe.req;
        e.place(Llinked_ci);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_BODY);
#endif
        for (u32 n = 0; n < e.ncells; n++) {
            const u8 opcode = nb->cells[n].opcode;
            if (opcode >= 0xD8 && opcode <= 0xDF && !x87_status_inline_eligible(nb->cells[n])) {
                e.req |= nb->fp_variant == FPV_32_WIDE
                             ? C::NSM_X87_WIDE : C::NSM_X87_NARROW;
                break;
            }
        }
        if (nb->region) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            e.e2(MIR_MOV, e.r(e.region_retired), e.i(0));
#endif
            if (e.region_mmx_ready != MIR_NON_VAR) {
                e.e2(MIR_MOV, e.r(e.region_mmx_ready), e.i(0));
                e.region_mmx_load();
            }
            if (e.x87_inline) {
                e.region_x87 = true;
                e.region_x87_dual = e.x87_float_bank &&
                    (nb->fp_variant == FPV_32_WIDE ||
                     std::any_of(nb->cells.begin(), nb->cells.end(), creates_x87_wide));
                u8 referenced = 0;
                bool fixed_top = true;
                for (const auto &cell : nb->cells) {
                    if (cell.opcode < 0xD8 || cell.opcode > 0xDF ||
                        x87_status_inline_eligible(cell)) continue;
                    const u32 kind = x87_inline_kind(cell);
                    bool preserves_top = kind == XI_ARITH_REG || kind == XI_FXCH ||
                        kind == XI_FCHS || kind == XI_FABS || kind == XI_FSQRT ||
                        kind == XI_FRNDINT || kind == XI_FST_ST ||
                        kind == XI_ARITH_M32 || kind == XI_ARITH_M64 || kind == XI_ARITH_I32 ||
                        kind == XI_FST32 || kind == XI_FST64 || kind == XI_FIST32 ||
                        (kind == XI_ARITH_STI && cell.opcode == 0xDC);
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
                    preserves_top |= (kind == XI_CMP_REG || kind == XI_CMP_M32 || kind == XI_CMP_M64) &&
                        ((cell.modrm >> 3) & 7) == X87::OP_cmp;
#endif
                    fixed_top &= preserves_top;
                    referenced |= static_cast<u8>(cell.ea.is_reg ? 1u | (1u << (cell.modrm & 7)) : 1u);
                }
                // No TOP-changing operation anywhere: offsets mean the same physical slots.
                e.region_x87_slots = fixed_top ? referenced : 0xff;
                if (e.region_x87_dual && e.region_x87_slots == 0xff) {
                    auto args = region_x87_publication_args();
                    snprintf(pn, sizeof pn, "x86xpub_proto_%d", s);
                    e.region_x87_publish_proto = MIR_new_proto_arr(
                        mc, pn, 1, &rt, args.size(), args.data());
                    snprintf(pn, sizeof pn, "x86xpub_%d", s);
                    e.region_x87_publisher = MIR_new_forward(mc, pn);
#if X86_JIT_GPR_PIN_CALLER && !X86_JIT_X64_PIN
                    for (u32 n = 0; n < 6 && n < PC_CI_NATIVE_GPR_PIN_CALLER_COUNT; ++n) {
                        snprintf(pn, sizeof pn, "xpub_g%u", n);
                        e.region_x87_call_gpr[n] = NR(pn);
                    }
#endif
                }
                const auto type = e.x87_float_bank ? MIR_T_F : MIR_T_D;
                for (u32 n = 0; n < 8; ++n) {
                    char name[24];
                    snprintf(name, sizeof name, "region_x87_%u", n);
                    e.region_x87_payload[n] = MIR_new_func_reg(mc, fn, type, name);
                    if (e.region_x87_dual) {
                        snprintf(name, sizeof name, "region_x87_side_%u", n);
                        e.region_x87_side[n] = MIR_new_func_reg(mc, fn, MIR_T_D, name);
                    }
                }
                e.region_x87_tmp = MIR_new_func_reg(mc, fn, type, "region_x87_tmp");
                if (e.region_x87_dual)
                    e.region_x87_side_tmp = MIR_new_func_reg(mc, fn, MIR_T_D, "region_x87_side_tmp");
                e.region_x87_wide = NR("region_x87_wide");
                e.ensure_x87_host_control();
                e.region_x87_load();
            }
        }
        const bool para_integer = emit_para_integer_block(e);
        for (e.k = para_integer ? e.ncells : 0; e.k < e.ncells; e.k++) {
            if (nb->region && !nb->region->sites[e.k].local_retired) {
                e.place(region_labels[nb->region->sites[e.k].block]);
                e.did_eip = false;
                e.x87_compare_test_cell = UINT32_MAX;
                e.xmm_forget();
                if (e.region_x87) {
                    e.region_x87_model();
                    e.x87_reset_notes();
                }
                if (e.region_mmx_ready != MIR_NON_VAR)
                    e.region_mmx_model(region_mmx_entry_ready[nb->region->sites[e.k].block]);
            }
            if (e.region_x87_dual) {
                e.region_x87_known = region_widths[e.k].known;
                e.region_x87_known_wide = region_widths[e.k].wide;
            }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            e.cfg_path_mark();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            e.profile_mark(PM_BLOCK_CELL, e.k);
#endif
            const bool shadow_successor =
                (e.cell().prefix_cycles & C::decoded_cell_shadow_successor) != 0;
            if (shadow_successor) {
                e.e2(MIR_MOV, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV,
                     e.m(MIR_T_U8, e.L->interrupt_inhibit, e.cpu), e.r(e.t0));
            }
            const bool refreshes_interrupt_shadow =
                C::decoded_cell_starts_interrupt_shadow(e.cell());
            const bool checked_write_cell = e.checked_write_active();
            e.self_write_check_pending = false;
            if (checked_write_cell && !nb->region) {
                e.begin_self_write_watch();
            }
            const bool region_direct_edge = nb->region &&
                ((e.cell().opcode >= 0x70 && e.cell().opcode <= 0x7F) ||
                 (e.cell().opcode == 0x0F && e.cell().opcode2 >= 0x80 && e.cell().opcode2 <= 0x8F) ||
                 e.cell().opcode == 0xE9 || e.cell().opcode == 0xEB);
#if defined(__aarch64__)
            if (!region_direct_edge && !shadow_successor && !checked_write_cell && emit_sse_run(e, nb)) {
            } else
#endif
            if (!region_direct_edge) emit_cell(e, nb);
            if (e.self_write_check_pending) {
                e.e2(MIR_MOV, e.r(e.t0),
                     e.m(MIR_T_U8, e.L->checked_self_invalidated, e.cpu));
#if !(defined(__aarch64__) && X86_JIT_GPR_PIN) && !defined(EMUSYNE_X64_PARA)
                e.e2(MIR_MOV, e.r(e.t1), e.i(UINT32_MAX));
                for (u32 n = 0; n < 2; n++)
                    e.e2(MIR_MOV,
                         e.m(MIR_T_U32, e.L->checked_source_start[n], e.cpu), e.r(e.t1));
                e.e2(MIR_MOV, e.r(e.t1), e.i(0));
                for (u32 n = 0; n < 2; n++)
                    e.e2(MIR_MOV,
                         e.m(MIR_T_U32, e.L->checked_source_end[n], e.cpu), e.r(e.t1));
#else
                e.e2(MIR_MOV, e.r(e.t1), e.i(0));
#endif
                e.e2(MIR_MOV,
                     e.m(MIR_T_U8, e.L->checked_self_invalidated, e.cpu), e.r(e.t1));
                MIR_label_t Lchecked_continue = e.lab();
                e.br(MIR_BEQ, Lchecked_continue, e.r(e.t0), e.i(0));
                ectx boundary = e;
                emit_checked_write_self_boundary(boundary);
                e.place(Lchecked_continue);
            }
            if (shadow_successor && !refreshes_interrupt_shadow) {
                MIR_label_t Lshadow_continue = e.lab();
                e.e2(MIR_MOV, e.r(e.t0),
                     e.m(MIR_T_U8, e.L->pin_intr, e.cpu));
                e.e2(MIR_MOV, e.r(e.t1),
                     e.m(MIR_T_U8, e.L->f_if, e.cpu));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t1));
                e.br(MIR_BEQ, Lshadow_continue, e.r(e.t0), e.i(0));
                ectx boundary = e;
                emit_shadow_irq_boundary(boundary);
                e.place(Lshadow_continue);
            }
            if (refreshes_interrupt_shadow &&
                e.cell().opcode != 0xFB && e.k + 1 < e.ncells) {
                // MOV/POP SS can replace the hidden stack cache.
                e.e2(MIR_MOV, e.r(e.gmask),
                     e.m(MIR_T_I64, e.L->nsm, e.cpu));
                e.e2(MIR_MOV, e.r(e.t1),
                     e.i(reinterpret_cast<i64>(&e.nb->required_mask)));
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I64, 0, e.t1));
                e.e3(MIR_AND, e.r(e.t0), e.r(e.gmask), e.r(e.t1));
                MIR_label_t Lshadow_state_ok = e.lab();
                e.br(MIR_BEQ, Lshadow_state_ok, e.r(e.t0), e.i(0));
                ectx bail = e;
                emit_indexed_ci_bail(bail, nb, e.k + 1);
                e.place(Lshadow_state_ok);
            }
            if (nb->region) {
                const auto &site = nb->region->sites[e.k];
                const auto &block = nb->region->blocks[site.block];
                if (e.k + 1 == block.first + block.count) {
                    if (e.region_x87) e.region_x87_edge();
                    e.xmm_spill(false);
                    const bool static_pc = !e.did_eip;
                    if (st->dynamic_charges) e.charge(block.raw_cycles);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                    e.e3(MIR_ADD, e.r(e.region_retired), e.r(e.region_retired), e.i(block.count));
#endif
                    const auto edge = [&](const native_region_layout::edge &target) {
                        if (wait_call_idles(st, target)) emit_wait_call_edge(e, target);
#if defined(__aarch64__)
                        if (target.checkpoint && target.block != region::no_index && st->dynamic_timing) {
                            const MIR_label_t armed = e.lab();
                            e.loop_checkpoint(armed);
                            e.jmp(region_labels[target.block]);
                            e.place(armed);
                            if (static_pc) store_eip(e, target.guest_offset);
                            e.jmp(region_exit);
                            return;
                        }
#endif
                        if (target.checkpoint && target.block != region::no_index) {
                            if (st->dynamic_timing)
                                e.e2(MIR_MOV, MIR_new_mem_op(e.mc, MIR_T_I64, -8, e.cpu, 0, 1),
                                     e.i(0));
                            const MIR_label_t due = e.lab();
                            e.br(MIR_BGE, due, e.r(e.gbudget), e.i(0));
                            e.jmp(region_labels[target.block]);
                            e.place(due);
                            if (static_pc) store_eip(e, target.guest_offset);
                            e.jmp(region_exit);
                            return;
                        }
                        // A branch checks its target against CS's limit; falling out reaches the
                        // next fetch, which does.
                        if (target.block == region::no_index && static_pc)
                            store_eip(e, target.guest_offset,
                                      region_direct_edge && !(e.snap & C::NSM_CS4G));
                        e.jmp(target.block == region::no_index ? region_exit : region_labels[target.block]);
                    };
                    if (block.successors.size() == 2) {
                        MIR_label_t taken = e.lab();
                        if (region_direct_edge)
                            emit_cond_branch(e, (e.cell().opcode == 0x0F
                                ? e.cell().opcode2 : e.cell().opcode) & 0x0F, taken);
                        else {
                            e.e3(MIR_ADD, e.r(e.tval), e.r(e.veip), e.i(block.successors[1].guest_offset));
                            e.br(MIR_BEQS, taken, e.r(e.region_pc), e.r(e.tval));
                        }
                        edge(block.successors[0]);
                        e.place(taken);
                        edge(block.successors[1]);
                    } else if (!block.successors.empty()) edge(block.successors[0]);
                    else edge({e.next_offset(), region::no_index, region::stop::none, true});
                }
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_EPILOGUE);
#endif
        if (nb->region) {
            e.place(region_exit);
#if !X86_JIT_PC_RESIDENT
            e.e2(MIR_MOV, e.m(MIR_T_I32, L.eip, e.cpu), e.r(e.region_pc));
#endif
        }
        else if (!e.did_eip) store_eip(e, static_cast<i64>(e.offs[e.ncells]));
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        e.mmx_spill(false);
        e.xmm_spill(false);
        e.x87_spill(false);
        if (nb->checked_write && e.x87_inline) e.clear_staged_adj(true);
        e.flush_gregs();
#if !X86_JIT_FLAG_NZCV
        e.fstore_written();
#endif
        if (nb->region) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (st->frame_coverage) {
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.frame_native_cells, e.cpu));
                e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(e.region_retired));
                e.e2(MIR_MOV, e.m(MIR_T_I64, L.frame_native_cells, e.cpu), e.r(e.t0));
            }
#endif
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, L.ccret, e.cpu));
            e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.r(e.region_retired));
            e.e2(MIR_MOV, e.m(MIR_T_U32, L.ccret, e.cpu), e.r(e.t0));
#endif
        } else {
        assert(nb->modeled_sum == e.prefix[e.ncells]);
        const bool count_cycles = st->dynamic_charges;
        if (count_cycles) e.charge(static_cast<i64>(nb->modeled_sum));
        if (st->dynamic_timing && count_cycles && nb->wait_loop && nb->modeled_sum) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.wait_loop_cycles, e.cpu));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(static_cast<i64>(nb->modeled_sum)));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_loop_cycles, e.cpu), e.r(e.t0));
        }
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, L.ccret, e.cpu));
        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.i(nb->icount));
        e.e2(MIR_MOV, e.m(MIR_T_U32, L.ccret, e.cpu), e.r(e.t0));
#endif
        }
        if (nb->mutates_mask)
            e.e2(MIR_MOV, e.r(e.gmask), e.m(MIR_T_I64, L.nsm, e.cpu));
#if X86_JIT_SHARED_BOUNDARY
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_BOUNDARY);
#endif
        MIR_label_t Lshared_return = e.lab();
#if X86_JIT_SOURCE_BOUNDARY
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const bool direct_source = !st->diagnostics.replay.enabled;
#else
        constexpr bool direct_source = true;
#endif
#else
        constexpr bool direct_source = false;
#endif
        if (direct_source) {
            MIR_label_t Ldeadline_exit = e.lab(), Lcompleted_exit = e.lab();
            MIR_label_t Lcompleted_boundary = e.lab();
            const auto deadline_check = [&]() {
                e.br(MIR_BGE, Ldeadline_exit, e.r(e.gbudget), e.i(0));
            };
            const auto resident_uses = [&]() {
                MIR_op_t op = e.r(e.gret);
                e.put(MIR_new_insn_arr(mc, MIR_USE, 1, &op));
#if X86_JIT_PC_RESIDENT
                op = e.r(e.gpc);
                e.put(MIR_new_insn_arr(mc, MIR_USE, 1, &op));
#endif
            };
            bool service_boundary = nb->icount &&
                nb->cells[nb->icount - 1].opcode == 0x0F &&
                nb->cells[nb->icount - 1].opcode2 == 0xFF &&
                (nb->cells[nb->icount - 1].immediate0 & C::decoded_native_hypercall_service);
            for (u32 n = 0; service_boundary && n + 1 < nb->icount; n++)
                if (C::decoded_cell_may_set_synchronous_exit(nb->cells[n],
                        (nb->cells[n].immediate0 & C::decoded_native_hypercall_interior) != 0))
                    service_boundary = false;
            if (service_boundary) {
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, L.vbe, e.cpu));
                e.br(MIR_BNE, Lcompleted_boundary, e.r(e.t1), e.i(0));
            } else if (e.nb->synchronous_exit) {
                MIR_label_t Lordinary = e.lab();
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, L.f_tf, e.cpu));
                for (const i64 offset : {L.interrupt_inhibit, L.halted, L.rf_pending, L.vbe}) {
                    e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, offset, e.cpu));
                    e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t1));
                }
                e.br(MIR_BEQ, Lordinary, e.r(e.t0), e.i(0));
                deadline_check();
                e.jmp(Lcompleted_boundary);
                e.place(Lordinary);
            }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (st->boundary_diagnostics.force_every_boundary) e.jmp(Lcompleted_boundary);
            else if (const auto &window = st->boundary_diagnostics.force_window) {
                MIR_label_t outside = e.lab();
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, L.ccdl, e.cpu));
                e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(e.gbudget));
                e.br(MIR_UBLT, outside, e.r(e.t0), e.i(window->first));
                e.br(MIR_UBLE, Lcompleted_boundary, e.r(e.t0), e.i(window->last));
                e.place(outside);
            }
#endif
            if (self_loop) {
                MIR_label_t Lnot_self = e.lab();
#if X86_JIT_PC_RESIDENT
                e.br(MIR_BNE, Lnot_self, e.r(e.gpc), e.r(e.veip));
#else
                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U32, L.eip, e.cpu));
                e.br(MIR_BNE, Lnot_self, e.r(e.t4), e.r(e.veip));
#endif
                if (wait_loop_idles(st, *nb)) {
                    if (st->dynamic_timing) {
                        e.commit_deferred_nzcv(ectx::NZR_BRANCH);
                        e.e2(MIR_MOV, e.m(MIR_T_U8, L.wait_parked, e.cpu), e.i(1));
                        e.jmp(Ldeadline_exit);
                    } else {
                        const i64 iteration = static_cast<i64>(nb->modeled_sum);
                        e.br(MIR_BGE, Lnot_self, e.r(e.gbudget), e.i(0));
                        e.e2(MIR_NEG, e.r(e.t0), e.r(e.gbudget));
                        e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(iteration - 1));
                        e.e2(MIR_MOV, e.r(e.t2), e.i(iteration));
                        e.e3(MIR_UDIV, e.r(e.t1), e.r(e.t0), e.r(e.t2));
                        e.e3(MIR_MUL, e.r(e.t0), e.r(e.t1), e.r(e.t2));
                        e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.t0));
                        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu));
                        e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.r(e.t0));
                        e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu), e.r(e.t2));
                        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idles, e.cpu));
                        e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
                        e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idles, e.cpu), e.r(e.t2));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                        e.e3(MIR_MUL, e.r(e.t1), e.r(e.t1), e.i(nb->icount));
                        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, L.ccret, e.cpu));
                        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.r(e.t1));
                        e.e2(MIR_MOV, e.m(MIR_T_U32, L.ccret, e.cpu), e.r(e.t0));
#endif
                    }
                } else
#if defined(__aarch64__)
                if (st->dynamic_timing) {
                    e.loop_checkpoint(Lnot_self);
                    e.jmp(Lself_loop);
                } else
#endif
                {
                    if (st->dynamic_timing)
                        e.e2(MIR_MOV, MIR_new_mem_op(e.mc, MIR_T_I64, -8, e.cpu, 0, 1), e.i(0));
                    e.br(MIR_BLT, Lself_loop, e.r(e.gbudget), e.i(0));
                }
                e.place(Lnot_self);
            }
            if (wait_cycle_idles(st, *nb)) {
                MIR_label_t Lnot_waiting = e.lab(), Lother = e.lab(), Lmarked = e.lab();
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.veip), e.i(nb->wait_cycle_delta));
#if X86_JIT_PC_RESIDENT
                e.br(MIR_BNE, Lother, e.r(e.gpc), e.r(e.t3));
#else
                e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U32, L.eip, e.cpu));
                e.br(MIR_BNE, Lother, e.r(e.t4), e.r(e.t3));
#endif
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, L.wait_cycle_from, e.cpu));
                e.br(MIR_BEQ, Lmarked, e.r(e.t1), e.r(e.t3));
                e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.r(e.veip));
                e.jmp(Lnot_waiting);
                e.place(Lother);
                e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.i(0));
                e.jmp(Lnot_waiting);
                e.place(Lmarked);
                e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.i(0));
                if (st->dynamic_timing) {
                    e.commit_deferred_nzcv(ectx::NZR_BRANCH);
                    e.e2(MIR_MOV, e.m(MIR_T_U8, L.wait_parked, e.cpu), e.i(nb->wait_cycle_window ? 2 : 1));
                    e.jmp(Ldeadline_exit);
                } else {
                    const i64 cycle = static_cast<i64>(nb->modeled_sum) + nb->wait_cycle_cost;
                    e.br(MIR_BGE, Lnot_waiting, e.r(e.gbudget), e.i(0));
                    e.e2(MIR_NEG, e.r(e.t0), e.r(e.gbudget));
                    e.e3(MIR_SUB, e.r(e.t0), e.r(e.t0), e.i(1));
                    e.e2(MIR_MOV, e.r(e.t2), e.i(cycle));
                    e.e3(MIR_UDIV, e.r(e.t1), e.r(e.t0), e.r(e.t2));
                    e.e3(MIR_MUL, e.r(e.t0), e.r(e.t1), e.r(e.t2));
                    e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.t0));
                    e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu));
                    e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.r(e.t0));
                    e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu), e.r(e.t2));
                    e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idles, e.cpu));
                    e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
                    e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idles, e.cpu), e.r(e.t2));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                    e.e3(MIR_MUL, e.r(e.t1), e.r(e.t1), e.i(static_cast<i64>(nb->icount) + nb->wait_cycle_icount));
                    e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, L.ccret, e.cpu));
                    e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.r(e.t1));
                    e.e2(MIR_MOV, e.m(MIR_T_U32, L.ccret, e.cpu), e.r(e.t0));
#endif
                }
                e.place(Lnot_waiting);
            }
            if (!st->dynamic_timing) deadline_check();
            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.host_dispatch_aperture, e.cpu));
#if X86_JIT_PC_RESIDENT
            const MIR_reg_t target_eip = e.gpc;
#else
            const MIR_reg_t target_eip = e.t4;
            e.e2(MIR_MOV, e.r(target_eip), e.m(MIR_T_U32, L.eip, e.cpu));
#endif
            MIR_reg_t target_linear = target_eip;
            if ((e.snap & (C::NSM_FLAT0 << SEG_CS)) && !(nb->icount &&
                    terminal_may_load_cs(nb->cells[nb->icount - 1]))) {
                e.req |= C::NSM_FLAT0 << SEG_CS;
            } else {
                target_linear = e.t4;
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, e.sgd(SEG_CS, L.sg_base), e.cpu));
                e.e3(MIR_ADD, e.r(target_linear), e.r(target_eip), e.r(e.t1));
                e.e2(MIR_UEXT32, e.r(target_linear), e.r(target_linear));
            }
            e.e2(MIR_MOV, e.r(e.t1),
                 MIR_new_mem_op(mc, MIR_T_I64, 0, e.t2, target_linear, sizeof(void *)));
            resident_uses();
            e.put(MIR_new_insn(mc, MIR_JRET, e.r(e.t1)));

            e.place(Ldeadline_exit);
            e.e2(MIR_MOV, e.m(MIR_T_U8, L.vbe, e.cpu), e.i(1));
            e.e2(MIR_MOV, e.r(e.gret),
                 e.m(MIR_T_I64, L.host_dispatch_forced_boundary, e.cpu));
            e.place(Lcompleted_boundary);
            e.store_boundary_cycles();
            e.jmp(Lcompleted_exit);
            e.place(e.Lexit);
#if X86_JIT_PC_RESIDENT
            e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, L.eip, e.cpu));
#endif
            e.place(Lcompleted_exit);
            e.e2(MIR_MOV, e.r(e.gsource), e.i(0));
            e.place(Lshared_return);
            resident_uses();
            e.put(MIR_new_insn(mc, MIR_JRET, e.r(e.gret)));
        } else {
        bool service_boundary = nb->icount &&
            nb->cells[nb->icount - 1].opcode == 0x0F &&
            nb->cells[nb->icount - 1].opcode2 == 0xFF &&
            (nb->cells[nb->icount - 1].immediate0 & C::decoded_native_hypercall_service);
        for (u32 n = 0; service_boundary && n + 1 < nb->icount; n++)
            if (C::decoded_cell_may_set_synchronous_exit(nb->cells[n],
                    (nb->cells[n].immediate0 & C::decoded_native_hypercall_interior) != 0))
                service_boundary = false;
        if (e.nb->synchronous_exit || service_boundary) e.store_boundary_cycles();
        const auto completed_source = [&](MIR_reg_t dst) {
            e.e2(MIR_MOV, e.r(dst),
                 e.i(!e.nb->synchronous_exit || service_boundary
                         ? reinterpret_cast<i64>(e.nb) : 0));
            if (service_boundary) {
                MIR_label_t Lnormal = e.lab();
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U8, L.vbe, e.cpu));
                e.br(MIR_BEQ, Lnormal, e.r(e.t1), e.i(0));
                e.e2(MIR_MOV, e.r(dst), e.i(0));
                e.place(Lnormal);
            }
        };
#if X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
        completed_source(e.t0);
        e.e2(MIR_MOV, e.m(MIR_T_I64, L.boundary_source, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_U32, L.boundary_entry, e.cpu), e.r(e.veip));
#else
        completed_source(e.gsource);
        e.e2(MIR_MOV, e.r(e.gentry), e.r(e.veip));
#endif
        e.jmp(Lshared_return);
        e.place(e.Lexit);
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_SIDE_EXIT);
#endif
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_MOV, e.r(e.gpc), e.m(MIR_T_U32, L.eip, e.cpu));
#endif
#if X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
        e.e2(MIR_MOV, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, L.boundary_source, e.cpu), e.r(e.t0));
#else
        e.e2(MIR_MOV, e.r(e.gsource), e.i(0));
#endif
        e.place(Lshared_return);
#if X86_JIT_PC_RESIDENT
        { MIR_op_t op = e.r(e.gpc); e.put(MIR_new_insn_arr(e.mc, MIR_USE, 1, &op)); }
#endif
        e.put(MIR_new_insn(mc, MIR_JRET, e.r(e.gret)));
        }
#else
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_BOUNDARY);
#endif
        {
            e.store_boundary_cycles();
            e.br(MIR_BGE, e.Lexit, e.r(e.gbudget), e.i(0));
            e.e2(MIR_MOV, e.r(e.t4), e.m(MIR_T_U32, L.eip, e.cpu));
            for (u32 slot = 0; slot < 2; slot++) {
                MIR_label_t Ln = e.lab();
                e.e2(MIR_MOV, e.r(e.t3),
                     e.i(reinterpret_cast<i64>(&e.nb->edge_entry[slot])));
                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, 0, e.t3));
                e.br(MIR_BEQ, Ln, e.r(e.t3), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2),
                     e.i(reinterpret_cast<i64>(&e.nb->edge_eip[slot])));
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U32, 0, e.t2));
                e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.r(e.t4));
                e.e2(MIR_MOV, e.r(e.t5), e.r(e.gmask));
                e.e2(MIR_MOV, e.r(e.t0),
                     e.i(reinterpret_cast<i64>(&e.nb->edge_req[slot])));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t0));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.r(e.t0));
                e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t5));
                e.e2(MIR_MOV, e.r(e.t5),
                     e.i(reinterpret_cast<i64>(e.nb->owner_vp)));
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U32, 0, e.t5));
                e.e2(MIR_MOV, e.r(e.t0),
                     e.i(reinterpret_cast<i64>(&e.nb->edge_vv[slot])));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, 0, e.t0));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t0));
                e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t5));
                e.br(MIR_BNE, Ln, e.r(e.t2), e.i(0));
                e.e2(MIR_MOV, e.r(e.gnext), e.r(e.t3));
                e.jmp(e.Lexit);
                e.place(Ln);
            }
        }
        e.place(e.Lexit);
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_SIDE_EXIT);
#endif
        e.put(MIR_new_insn(mc, MIR_JRET, e.r(e.gnext)));
#endif
        if (ci_exit.entry) {
            e.adopt_cfg_owner({});
            e.cfg_reachable = true;
            e.put(ci_exit.entry);
#if defined(PC_CI_RUNTIME_PROFILES)
            e.profile_mark(PM_BLOCK_SIDE_EXIT);
#endif
            emit_indexed_ci_bail_tail(e, nb, 0);
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        e.profile_mark(PM_BLOCK_TRAMPOLINE);
#endif
        e.flush_cfg_trampolines();
        if (e.cs_pin_bit) e.req = (e.req & ~(C::NSM_CS4G | (C::NSM_FLAT0 << SEG_CS))) | e.cs_pin_bit;
        nb->required_mask = e.req;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const u64 volatile_required = nb->required_mask & host_dispatch_volatile_mask;
        if (volatile_required) {
            e.place(Lvolatile_fail);
            const u64 width_required = volatile_required & (C::NSM_X87_NARROW | C::NSM_X87_WIDE);
            if (width_required && st->x87precision == X87::core::NATIVE_FP32 &&
                (nb->fp_variant == FPV_32 || nb->fp_variant == FPV_32_WIDE)) {
                static_assert(sizeof(std::unique_ptr<native_block>) == sizeof(void *));
                const u8 sibling = nb->fp_variant == FPV_32 ? FPV_32_WIDE : FPV_32;
                MIR_label_t Lno_sibling = e.lab();
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t0), e.i(static_cast<i64>(~width_required)));
                e.br(MIR_BNE, Lno_sibling, e.r(e.t1), e.i(0));
                e.e2(MIR_MOV, e.r(e.t1), e.i(reinterpret_cast<i64>(&e.nb->family)));
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I64, 0, e.t1));
                e.br(MIR_BEQ, Lno_sibling, e.r(e.t1), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, offsetof(native_family, memory_tier), e.t1));
                e.e2(MIR_MOV, e.r(e.t1),
                     MIR_new_mem_op(mc, MIR_T_I64,
                                    static_cast<MIR_disp_t>(offsetof(native_family, artifact) +
                                                            sibling * 3 * sizeof(void *)),
                                    e.t1, e.t2, sizeof(void *)));
                e.br(MIR_BEQ, Lno_sibling, e.r(e.t1), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, offsetof(native_block, state), e.t1));
                e.br(MIR_BNE, Lno_sibling, e.r(e.t2), e.i(1));
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, offsetof(native_block, required_mask), e.t1));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.gmask));
                e.br(MIR_BNE, Lno_sibling, e.r(e.t2), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2),
                     e.i(reinterpret_cast<i64>(&e.nb->host_dispatch_owner_cell.owner)));
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, 0, e.t2));
                e.e2(MIR_MOV,
                     e.m(MIR_T_I64, offsetof(native_block, host_dispatch_owner_cell) +
                                        offsetof(typename C::host_dispatch_owner, owner), e.t1),
                     e.r(e.t2));
                e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_I64, offsetof(native_block, entry), e.t1));
                e.br(MIR_BEQ, Lno_sibling, e.r(e.t1), e.i(0));
                e.e2(MIR_MOV, e.r(e.t2), e.i(reinterpret_cast<i64>(&st->guard_sibling_jumps)));
                e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, 0, e.t2));
                e.e3(MIR_ADD, e.r(e.t3), e.r(e.t3), e.i(1));
                e.e2(MIR_MOV, e.m(MIR_T_I64, 0, e.t2), e.r(e.t3));
                {
                    MIR_op_t op = e.r(e.gret);
                    e.put(MIR_new_insn_arr(mc, MIR_USE, 1, &op));
#if X86_JIT_PC_RESIDENT
                    op = e.r(e.gpc);
                    e.put(MIR_new_insn_arr(mc, MIR_USE, 1, &op));
#endif
                }
                e.put(MIR_new_insn(mc, MIR_JRET, e.r(e.t1)));
                e.place(Lno_sibling);
            }
#if X86_JIT_X64_PIN
            e.e2(MIR_MOV, e.r(e.t0),
                 e.i(reinterpret_cast<i64>(&e.nb->host_dispatch_owner_cell.owner)));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.nbci, e.cpu), e.r(e.t0));
#elif X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
            e.e2(MIR_MOV, e.r(e.t0),
                 e.i(reinterpret_cast<i64>(&e.nb->host_dispatch_owner_cell)));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.boundary_source, e.cpu), e.r(e.t0));
#else
            e.e2(MIR_MOV, e.r(e.gsource),
                 e.i(reinterpret_cast<i64>(&e.nb->host_dispatch_owner_cell)));
#endif
            e.e2(MIR_MOV, e.r(e.gret),
                 e.m(MIR_T_I64, L.host_dispatch_guard_handoff, e.cpu));
#if X86_JIT_SHARED_BOUNDARY
            e.jmp(Lshared_return);
#else
            e.e2(MIR_MOV, e.r(e.gnext), e.r(e.gret));
            e.jmp(e.Lexit);
#endif

            MIR_insert_insn_before(
                mc, fi, Lvolatile_entry,
                MIR_new_insn(mc, MIR_AND, e.r(e.t0), e.r(e.gmask),
                             e.i(static_cast<i64>(volatile_required))));
            MIR_insert_insn_before(
                mc, fi, Lvolatile_entry,
                MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lvolatile_fail),
                             e.r(e.t0), e.i(0)));
        }
#endif
        native_ir::share_indexed_ci_exit_tails(mc, fi, e.Lexit, e.cpu, e.t0, L.bail1);
#if defined(__aarch64__)
        native_ir::move_cold_arms_to_tail(mc, fi);
#endif
        MIR_finish_func(mc);
        const auto publisher = emit_region_x87_publication_function(e);
        MIR_finish_module(mc);
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto tc_frontend = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                          : std::chrono::steady_clock::time_point{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const bool describe_this = select_compile_diagnostic(st, nb, cfg_diagnostic::stage::compiled);
        const bool dump_ir = describe_this &&
            st->compile_diagnostics->options.output >= cfg_diagnostic::detail::mir;
        const bool gd = describe_this &&
            st->compile_diagnostics->options.output >= cfg_diagnostic::detail::machine;
        if (describe_this) {
            fprintf(stderr, "[x86-native] block at eip=%08x phys=%08x icount=%u span=%u mode=%02x\n",
                    nb->dbg_eip, nb->key.physical_start, nb->icount, nb->key.byte_span, nb->key.mode);
            for (u32 n = 0; n < nb->icount; n++) {
                const cell_t &cc = nb->cells[n];
                fprintf(stderr,
                        "  cell %2u: op=%02x op2=%02x modrm=%02x len=%u imm=%08x osz32=%u asz32=%u "
                        "seg=%d rep=%02x lock=%u ea{reg=%u b=%02x i=%02x s=%u a32=%u d=%d dseg=%u} "
                        "cyc=%u\n",
                        n, cc.opcode, cc.opcode2, cc.modrm, cc.length, cc.immediate0,
                        cc.osize32, cc.asize32, cc.seg_override, cc.rep, cc.has_lock,
                        cc.ea.is_reg, cc.ea.base, cc.ea.index, cc.ea.scale, cc.ea.address32,
                        cc.ea.displacement, cc.ea.default_seg, cc.modeled_cycles);
            }
        }
        if (dump_ir) {
            fprintf(stderr, "[x86-native] block %s: phys=%08x icount=%u span=%u mode=%02x\n", nm,
                    nb->key.physical_start, nb->icount, nb->key.byte_span, nb->key.mode);
            for (u32 n = 0; n < nb->icount; n++)
                fprintf(stderr, "  cell %u: op=%02x op2=%02x modrm=%02x len=%u imm=%08x\n", n,
                        nb->cells[n].opcode, nb->cells[n].opcode2, nb->cells[n].modrm,
                        nb->cells[n].length, nb->cells[n].immediate0);
            fprintf(stderr, "[x86-native-mir-replay] abi=%u prefix=%zu align=16 opt=%u\n",
                    u32(fn->aarch64_preserve_none_p), MIR_get_thunk_prefix_size(mc),
                    u32(nb->optimization_level));
            for (MIR_item_t item = DLIST_HEAD(MIR_item_t, mod->items); item;
                 item = DLIST_NEXT(MIR_item_t, item))
                if (item->item_type == MIR_proto_item && item->u.proto->light_p)
                    fprintf(stderr, "[x86-native-mir-light] %s\n", MIR_item_name(mc, item));
            MIR_output_module(mc, stderr, mod);
        }
#endif
        MIR_load_module(mc, mod);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (gd) {
            MIR_gen_set_debug_file(mc, stderr);
            MIR_gen_set_debug_level(mc,
                st->compile_diagnostics->options.output == cfg_diagnostic::detail::compiler_passes ? 2 : 1);
        }
#endif
        MIR_link(mc, MIR_set_gen_interface, nullptr);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        auto *dispatch_owner = __atomic_load_n(
            &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
        initialize_dispatch_prefix(
            mc, fi->u.func->machine_code, dispatch_owner,
            &C::cached_block_native_prefix_entry);
        nb->async_entry = fi->u.func->machine_code;
#if X86_JIT_X64_PIN
        if (st->x64_flags_release) {
            nb->x64_flags_entry = make_x64_flags_entry(mc, st, fi->u.func->machine_code);
            initialize_dispatch_prefix(mc, nb->x64_flags_entry, dispatch_owner,
                &C::cached_block_native_prefix_entry);
            nb->async_entry = nb->x64_flags_entry;
        }
#endif
#else
        nb->async_entry = fi->addr;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto tc_mir = st->compile_stage_report ? std::chrono::steady_clock::now()
                                                     : std::chrono::steady_clock::time_point{};
#endif
        nb->machine_code = fi->u.func->machine_code;
        nb->machine_code_len = fi->u.func->machine_code_len;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (describe_this)
            describe_native(nb, cfg_diagnostic::stage::compiled,
                            e.region_x87 ? e.region_x87_slots : 0, e.region_x87_dual);
        if (gd) {
            fprintf(stderr, "[x86-native] machine-code base=%p %u bytes:",
                    nb->machine_code, nb->machine_code_len);
            const auto *bytes = static_cast<const u8 *>(nb->machine_code);
            cfg_diagnostic::hex_bytes(stderr, bytes, nb->machine_code_len);
            fputc('\n', stderr);
            for (const auto &marker : nb->fault_markers) {
                const auto &site = nb->fault_sites[marker.site];
                fprintf(stderr,
                        "[x86-native] fault-marker offset=%zu site=%u cell=%u kind=%u "
                        "recipe=%u base-reg=%u\n",
                        marker.code_offset, marker.site, site.cell, site.kind, marker.recipe,
                        marker.base_reg);
            }
        }
        if (gd) {
            MIR_gen_set_debug_level(mc, 0);
            MIR_gen_set_debug_file(mc, nullptr);
        }
#endif
        if (publisher) {
            note_code(st, publisher->u.func->machine_code, ctx_index, publisher->u.func->machine_code_len);
#if defined(PC_CI_RUNTIME_PROFILES)
            record_profile_driver(st, publisher->u.func->machine_code,
                                  publisher->u.func->machine_code_len, {{0, PM_NATIVE_X87_PUBLISH, 0}});
#endif
        }
        note_code(st, nb->machine_code, ctx_index, nb->machine_code_len);
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_block(st, nb, ctx_index);
#endif
        MIR_remove_module(mc, mod);
        const u64 ns = compile_clock_ns() - tc0_ns;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->compile_stage_report) {
            const auto tc_done = std::chrono::steady_clock::now();
            const u64 frontend_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(tc_frontend - tc0).count());
            const u64 mir_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(tc_mir - tc_frontend).count());
            const u64 finalize_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(tc_done - tc_mir).count());
            st->frontend_ns_total.fetch_add(frontend_ns, std::memory_order_relaxed);
            st->mir_ns_total.fetch_add(mir_ns, std::memory_order_relaxed);
            st->finalize_ns_total.fetch_add(finalize_ns, std::memory_order_relaxed);
        }
#endif
        st->compile_ns_total.fetch_add(ns, std::memory_order_relaxed);
        if (nb->optimization_level == 0) {
            st->quick_compile_ns.fetch_add(ns, std::memory_order_relaxed);
            st->quick_compiles.fetch_add(1, std::memory_order_relaxed);
        } else if (nb->upgrade_from) {
            st->upgrade_compile_ns.fetch_add(ns, std::memory_order_relaxed);
            st->upgrade_compiles.fetch_add(1, std::memory_order_relaxed);
        }
        MIR_gen_set_optimize_level(mc, default_mir_optimization_level);
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 mx = st->compile_ns_max.load(std::memory_order_relaxed);
        while (ns > mx && !st->compile_ns_max.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {}
#endif
        st->compiles.fetch_add(1, std::memory_order_relaxed);
        if (nb->fp_variant == FPV_32_WIDE)
            st->x87_wide_compiles.fetch_add(1, std::memory_order_relaxed);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->compile_report) {
            const u32 complete_frame = st->compile_report_frame.load(std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(st->compile_report_m);
            const auto pending = st->compile_report_pending.find(nb);
            if (pending != st->compile_report_pending.end()) {
                st->compile_report_samples.push_back({
                    nb, pending->second.frame, complete_frame, ns, pending->second.gameplay});
                st->compile_report_pending.erase(pending);
            }
        }
#endif
    }
