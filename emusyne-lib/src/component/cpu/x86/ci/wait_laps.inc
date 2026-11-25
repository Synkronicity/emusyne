// A wait the code generators' own detectors do not see, a loop around calls (Direct3D's GetVisibilityTestResult
// asked until it answers): found where a run slice of a fixed clock starts, by what the CPU would do. Two laps
// are tried on a copy of the registers, their stores kept apart from memory. If the second leaves registers,
// flags and stores as the first did, for the same cycles, every later lap is the same until a device's event,
// which ends the slice, so all of them but the last one or two are passed over at once. A lap is left to run:
// it makes the stores. Whatever is not simulated (a device, a page the GPU still has work on, a clock, a
// privileged instruction) is no wait.

template<variants V>
struct core<V>::wait_lap {
    static constexpr u32 max_steps = 64, max_stores = 16;
    // A flag's 2 is undefined by the instruction that set it: nothing may read it.
    static constexpr u8 undefined = 2;
    struct stored { u32 physical{}, value{}; u8 bytes{}; };
    u32 r[8]{}, eip{}, cost{}, store_count{};
    u8 cf{}, pf{}, af{}, zf{}, sf{}, of{};
    std::array<stored, max_stores> stores{};

    [[nodiscard]] bool leaves_as(const wait_lap &other) const {
        if (std::memcmp(r, other.r, sizeof r) || eip != other.eip || cost != other.cost ||
            store_count != other.store_count || cf != other.cf || pf != other.pf || af != other.af ||
            zf != other.zf || sf != other.sf || of != other.of)
            return false;
        for (u32 n = 0; n < store_count; ++n)
            if (stores[n].physical != other.stores[n].physical || stores[n].bytes != other.stores[n].bytes ||
                stores[n].value != other.stores[n].value)
                return false;
        return true;
    }

    [[nodiscard]] u32 get(u32 reg, u32 bytes) const {
        if (bytes == 1) return reg < 4 ? r[reg] & 0xff : (r[reg - 4] >> 8) & 0xff;
        return bytes == 2 ? r[reg] & 0xffff : r[reg];
    }

    void set(u32 reg, u32 bytes, u32 value) {
        if (bytes == 4) r[reg] = value;
        else if (bytes == 2) r[reg] = (r[reg] & ~0xffffu) | (value & 0xffff);
        else if (reg < 4) r[reg] = (r[reg] & ~0xffu) | (value & 0xff);
        else r[reg - 4] = (r[reg - 4] & ~0xff00u) | ((value & 0xff) << 8);
    }

    void note_result(u32 value, u32 bytes) {
        const u32 bits = bytes * 8;
        if (bits < 32) value &= (1u << bits) - 1;
        zf = !value;
        sf = (value >> (bits - 1)) & 1;
        pf = !(std::popcount(value & 0xff) & 1);
    }

    // ADD OR ADC SBB AND SUB XOR CMP
    [[nodiscard]] bool alu(u32 group, u32 a, u32 b, u32 bytes, u32 &result) {
        const u32 bits = bytes * 8;
        const u64 mask = bits == 32 ? 0xffffffffull : (1ull << bits) - 1;
        a = static_cast<u32>(a & mask);
        b = static_cast<u32>(b & mask);
        if (group == 1 || group == 4 || group == 6) {
            result = group == 1 ? a | b : group == 4 ? a & b : a ^ b;
            cf = of = 0;
            af = undefined;
        } else {
            const bool carries = group == 2 || group == 3;
            if (carries && cf == undefined) return false;
            const u64 carry = carries ? cf : 0;
            const bool adds = group == 0 || group == 2;
            const u64 wide = adds ? static_cast<u64>(a) + b + carry : static_cast<u64>(a) - b - carry;
            result = static_cast<u32>(wide & mask);
            cf = (wide >> bits) & 1;
            af = ((a ^ b ^ result) >> 4) & 1;
            of = ((adds ? ~(a ^ b) & (a ^ result) : (a ^ b) & (a ^ result)) >> (bits - 1)) & 1;
        }
        note_result(result, bytes);
        return true;
    }

    [[nodiscard]] bool condition(u32 code, bool &holds) const {
        u8 needed = 0;
        switch (code >> 1) {
            case 0: needed = of; holds = of; break;
            case 1: needed = cf; holds = cf; break;
            case 2: needed = zf; holds = zf; break;
            case 3: needed = cf | zf; holds = cf || zf; break;
            case 4: needed = sf; holds = sf; break;
            case 5: needed = pf; holds = pf; break;
            case 6: needed = sf | of; holds = sf != of; break;
            default: needed = sf | of | zf; holds = zf || sf != of; break;
        }
        holds ^= code & 1;
        return !(needed & undefined);
    }
};

template<variants V>
const typename core<V>::decoded_cell_build *core<V>::wait_lap_cell(u32 eip, decoded_cell_build &apart) {
    u32 physical = 0;
    const u32 linear = segd[SEG_CS].base + eip, limit = segd[SEG_CS].limit;
    if (eip > limit || !probe_translate_fetch(linear, physical)) return nullptr;
    if (wait_lap_cells.empty()) wait_lap_cells.resize(wait_lap_cell_count);
    auto &kept = wait_lap_cells[(eip * 0x9e3779b1u) >> 25];
    static_assert(wait_lap_cell_count == 1u << 7);
    const u32 in_page = 0x1000u - (physical & 0xfff);
    if (kept.cell.length && kept.eip == eip && kept.cell.length <= in_page && kept.cell.length - 1 <= limit - eip) {
        const u8 *ram = ram_at(physical, kept.cell.length);
        if (!ram) return nullptr;
        if (!std::memcmp(ram, kept.bytes.data(), kept.cell.length)) return &kept.cell;
    }
    apart = {};
    apart.seg_override = -1;
    apart.osize32 = apart.asize32 = true;
    std::array<u8, 15> bytes{};
    u32 page = physical & ~0xfffu;
    const auto read_code = [&](u8 &value) {
        if (apart.length >= bytes.size() || apart.length > limit - eip) return false;
        const u32 at = linear + apart.length;
        if (apart.length && !(at & 0xfff)) {
            if (!probe_translate_fetch(at, page)) return false;
            page &= ~0xfffu;
        }
        const u8 *ram = ram_at(page | (at & 0xfff), 1);
        if (!ram) return false;
        bytes[apart.length++] = value = *ram;
        return true;
    };
    if (!decode_cached_instruction_bytes(linear, apart, read_code)) return nullptr;
    if (apart.length > in_page) return &apart;
    kept.eip = eip;
    kept.bytes = bytes;
    kept.cell = apart;
    return &kept.cell;
}

template<variants V>
bool core<V>::run_wait_lap(wait_lap &s) {
    const u32 head = s.eip;
    s.cost = 0;
    const auto place = [&](u32 seg, u32 offset, u32 bytes, bool write, u32 &physical) -> const u8 * {
        const SEGD &g = segd[seg];
        if (!g.valid || g.ed || static_cast<u64>(offset) + bytes - 1 > g.limit || (write && !g.wr)) return nullptr;
        const u32 linear = g.base + offset;
        if ((linear & 0xfff) > 0x1000u - bytes || !probe_translate_fetch(linear, physical)) return nullptr;
        if (write && (regs.CR0 & 0x80000000u)) {
            u32 table = (regs.CR3 & ~0xfffu) + ((linear >> 22) << 2), entry = peek_phys32(table);
            if (!(entry & 2)) return nullptr;
            if (!large_page(entry) && !(peek_phys32((entry & ~0xfffu) + (((linear >> 12) & 0x3ff) << 2)) & 2))
                return nullptr;
        }
        return ram_at(physical, bytes);
    };
    const auto load = [&](u32 seg, u32 offset, u32 bytes, u32 &value) {
        u32 physical = 0;
        const u8 *ram = place(seg, offset, bytes, false, physical);
        if (!ram) return false;
        for (u32 n = 0; n < s.store_count; ++n) {
            const auto &w = s.stores[n];
            if (physical >= w.physical + w.bytes || w.physical >= physical + bytes) continue;
            if (w.physical != physical || w.bytes != bytes) return false;
            value = w.value;
            return true;
        }
        value = 0;
        std::memcpy(&value, ram, bytes);
        return true;
    };
    const auto store = [&](u32 seg, u32 offset, u32 bytes, u32 value) {
        u32 physical = 0;
        if (!place(seg, offset, bytes, true, physical)) return false;
        if (bytes < 4) value &= (1u << (bytes * 8)) - 1;
        for (u32 n = 0; n < s.store_count; ++n) {
            auto &w = s.stores[n];
            if (physical >= w.physical + w.bytes || w.physical >= physical + bytes) continue;
            if (w.physical != physical || w.bytes != bytes) return false;
            w.value = value;
            return true;
        }
        if (s.store_count == wait_lap::max_stores) return false;
        s.stores[s.store_count++] = {physical, value, static_cast<u8>(bytes)};
        return true;
    };
    const auto push = [&](u32 value) {
        s.r[4] -= 4;
        return store(SEG_SS, s.r[4], 4, value);
    };
    const auto pop = [&](u32 &value) {
        if (!load(SEG_SS, s.r[4], 4, value)) return false;
        s.r[4] += 4;
        return true;
    };
    decoded_cell_build apart;
    for (u32 step = 0; step < wait_lap::max_steps; ++step) {
        const decoded_cell_build *at = wait_lap_cell(s.eip, apart);
        if (!at) return false;
        const decoded_cell_build &c = *at;
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7, rm = c.modrm & 7, next = s.eip + c.length;
        if (c.has_lock || (c.rep && !(op == 0x90 && c.rep == 0xf3)) || !c.modeled_cycles ||
            (c.has_ea && !c.ea.is_reg && (!c.asize32 || c.ea.undefined_sib)))
            return false;
        s.cost += c.modeled_cycles;
        const u32 word = c.osize32 ? 4 : 2, width = op & 1 ? word : 1;
        const u32 ea_seg = c.seg_override >= 0 ? static_cast<u32>(c.seg_override) : c.ea.default_seg;
        const u32 ea = static_cast<u32>(c.ea.displacement) + (c.ea.base < 8 ? s.r[c.ea.base] : 0) +
                       (c.ea.index < 8 ? s.r[c.ea.index] << c.ea.scale : 0);
        const auto read_rm = [&](u32 bytes, u32 &value) {
            if (!c.ea.is_reg) return load(ea_seg, ea, bytes, value);
            value = s.get(rm, bytes);
            return true;
        };
        const auto write_rm = [&](u32 bytes, u32 value) {
            if (!c.ea.is_reg) return store(ea_seg, ea, bytes, value);
            s.set(rm, bytes, value);
            return true;
        };
        const auto near_target = [&](bool short_form) {
            return next + (short_form ? static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0))) : c.immediate0);
        };
        const u32 imm8 = static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0)));
        u32 a = 0, b = 0, value = 0, to = next;
        bool ok = true, holds = false;
        if (op < 0x40 && (op & 7) < 6) {
            const u32 group = op >> 3, form = op & 7;
            const u32 bytes = form == 0 || form == 2 || form == 4 ? 1 : word;
            if (form < 2) {
                ok = read_rm(bytes, a) && s.alu(group, a, s.get(sub, bytes), bytes, value) &&
                     (group == 7 || write_rm(bytes, value));
            } else if (form < 4) {
                ok = read_rm(bytes, b) && s.alu(group, s.get(sub, bytes), b, bytes, value);
                if (ok && group != 7) s.set(sub, bytes, value);
            } else {
                ok = s.alu(group, s.get(0, bytes), c.immediate0, bytes, value);
                if (ok && group != 7) s.set(0, bytes, value);
            }
        } else if (op >= 0x40 && op <= 0x4f) {
            const u8 kept = s.cf;
            ok = s.alu(op < 0x48 ? 0 : 5, s.get(op & 7, word), 1, word, value);
            s.cf = kept;
            s.set(op & 7, word, value);
        } else if (op >= 0x50 && op <= 0x57) {
            ok = c.osize32 && push(s.r[op & 7]);
        } else if (op >= 0x58 && op <= 0x5f) {
            ok = c.osize32 && pop(value);
            if (ok) s.r[op & 7] = value;
        } else if (op == 0x68 || op == 0x6a) {
            ok = c.osize32 && push(op == 0x68 ? c.immediate0 : imm8);
        } else if (op >= 0x70 && op <= 0x7f) {
            ok = c.osize32 && s.condition(op & 15, holds);
            if (holds) to = near_target(true);
        } else {
            switch (op) {
                case 0x80: case 0x81: case 0x83:
                    ok = read_rm(width, a) && s.alu(sub, a, op == 0x83 ? imm8 : c.immediate0, width, value) &&
                         (sub == 7 || write_rm(width, value));
                    break;
                case 0x84: case 0x85:
                    ok = read_rm(width, a) && s.alu(4, a, s.get(sub, width), width, value);
                    break;
                case 0x88: case 0x89: ok = write_rm(width, s.get(sub, width)); break;
                case 0x8a: case 0x8b:
                    ok = read_rm(width, value);
                    if (ok) s.set(sub, width, value);
                    break;
                case 0x8d:
                    ok = !c.ea.is_reg;
                    s.set(sub, word, ea);
                    break;
                case 0x90: break;
                case 0x98: ok = c.osize32; s.r[0] = static_cast<u32>(static_cast<i32>(static_cast<i16>(s.r[0]))); break;
                case 0x99: ok = c.osize32; s.r[2] = s.r[0] >> 31 ? ~0u : 0u; break;
                case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
                    const u32 seg = c.seg_override >= 0 ? static_cast<u32>(c.seg_override) : static_cast<u32>(SEG_DS);
                    ok = c.asize32 && (op < 0xa2 ? load(seg, c.immediate0, width, value)
                                                 : store(seg, c.immediate0, width, s.get(0, width)));
                    if (ok && op < 0xa2) s.set(0, width, value);
                    break;
                }
                case 0xa8: case 0xa9: ok = s.alu(4, s.get(0, width), c.immediate0, width, value); break;
                case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
                    s.set(op & 7, 1, c.immediate0);
                    break;
                case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
                    s.set(op & 7, word, c.immediate0);
                    break;
                case 0xc0: case 0xc1: case 0xd0: case 0xd1: {
                    const u32 count = op < 0xd0 ? c.immediate0 & 31 : 1, bits = width * 8;
                    ok = c.ea.is_reg && count && count < bits && (sub == 4 || sub == 5 || sub == 7) && read_rm(width, a);
                    if (!ok) break;
                    const i32 sign = width == 4 ? static_cast<i32>(a) : width == 2 ? static_cast<i16>(a) : static_cast<i8>(a);
                    value = sub == 4 ? a << count : sub == 5 ? a >> count : static_cast<u32>(sign >> count);
                    s.cf = (sub == 4 ? a >> (bits - count) : static_cast<u32>(sub == 5 ? a : static_cast<u32>(sign)) >> (count - 1)) & 1;
                    s.of = s.af = wait_lap::undefined;
                    s.note_result(value, width);
                    s.set(rm, width, value);
                    break;
                }
                case 0xc2: case 0xc3:
                    ok = c.osize32 && pop(to);
                    if (op == 0xc2) s.r[4] += c.immediate0 & 0xffff;
                    break;
                case 0xc6: case 0xc7: ok = !sub && write_rm(width, c.immediate0); break;
                case 0xc9:
                    ok = c.osize32;
                    s.r[4] = s.r[5];
                    ok = ok && pop(value);
                    s.r[5] = value;
                    break;
                case 0xe8: ok = c.osize32 && push(next); to = near_target(false); break;
                case 0xe9: ok = c.osize32; to = near_target(false); break;
                case 0xeb: ok = c.osize32; to = near_target(true); break;
                case 0xf6: case 0xf7:
                    ok = sub < 4 && read_rm(width, a);
                    if (!ok) break;
                    if (sub < 2) ok = s.alu(4, a, c.immediate0, width, value);
                    else if (sub == 2) ok = write_rm(width, ~a);
                    else ok = s.alu(5, 0, a, width, value) && write_rm(width, value);
                    break;
                case 0xfe: case 0xff:
                    if (sub < 2) {
                        const u8 kept = s.cf;
                        ok = read_rm(width, a) && s.alu(sub ? 5 : 0, a, 1, width, value) && write_rm(width, value);
                        s.cf = kept;
                    } else if (op == 0xff && c.osize32 && (sub == 2 || sub == 4 || sub == 6)) {
                        ok = read_rm(4, value) && (sub == 4 || push(sub == 2 ? next : value));
                        if (sub != 6) to = value;
                    } else {
                        ok = false;
                    }
                    break;
                case 0x0f:
                    if (c.opcode2 >= 0x80 && c.opcode2 <= 0x8f) {
                        ok = c.osize32 && s.condition(c.opcode2 & 15, holds);
                        if (holds) to = near_target(false);
                    } else if (c.opcode2 >= 0x90 && c.opcode2 <= 0x9f) {
                        ok = s.condition(c.opcode2 & 15, holds) && write_rm(1, holds);
                    } else if (c.opcode2 >= 0x40 && c.opcode2 <= 0x4f) {
                        ok = read_rm(word, value) && s.condition(c.opcode2 & 15, holds);
                        if (ok && holds) s.set(sub, word, value);
                    } else if (c.opcode2 == 0xb6 || c.opcode2 == 0xbe) {
                        ok = read_rm(1, value);
                        if (c.opcode2 == 0xbe) value = static_cast<u32>(static_cast<i32>(static_cast<i8>(value)));
                        if (ok) s.set(sub, word, value);
                    } else if (c.opcode2 == 0xb7 || c.opcode2 == 0xbf) {
                        ok = read_rm(2, value);
                        if (c.opcode2 == 0xbf) value = static_cast<u32>(static_cast<i32>(static_cast<i16>(value)));
                        if (ok) s.set(sub, word, value);
                    } else if (c.opcode2 == 0xba && sub == 4) {
                        ok = read_rm(word, value);
                        s.cf = (value >> (c.immediate0 & (word * 8 - 1))) & 1;
                    } else {
                        ok = false;
                    }
                    break;
                default: ok = false; break;
            }
        }
        if (!ok) return false;
        s.eip = to;
        if (to == head) return true;
    }
    return false;
}

template<variants V>
void core<V>::skip_wait_laps(u64 *master_cycles) {
    static const bool off = test_env("X86_WAIT_LAPS") && !std::strcmp(test_env("X86_WAIT_LAPS"), "0");
    static constexpr u64 worth = 400;
    const u64 now = *master_cycles;
    if (off || dynamic_timing || cached_chain_deadline <= now || cached_chain_deadline - now < instruction_ticks(worth))
        return;
    auto &seen = wait_lap_starts[(regs.EIP * 0x9e3779b1u) >> 26];
    if (seen.eip != regs.EIP) {
        seen = {regs.EIP};
        return;
    }
    if (seen.rest) {
        --seen.rest;
        return;
    }
    const SEGD &code = segd[SEG_CS];
    wait_lap first, second;
    bool waits = traits::isa386 && code.valid && code.db && !code.ed && segd[SEG_SS].db && !interrupt_inhibit && !rf_pending_clear &&
                 !regs.F.TF && !regs.F.VM && !(regs.DR7 & 0xff);
    if (waits) {
        const u32 registers[8]{regs.EAX, regs.ECX, regs.EDX, regs.EBX, regs.ESP, regs.EBP, regs.ESI, regs.EDI};
        std::memcpy(first.r, registers, sizeof registers);
        first.eip = regs.EIP;
        first.cf = regs.F.CF;
        first.pf = !(std::popcount(static_cast<u32>(regs.F.PF) & 0xff) & 1);
        first.af = regs.F.AF;
        first.zf = regs.F.ZF;
        first.sf = regs.F.SF;
        first.of = regs.F.OF;
        waits = run_wait_lap(first);
        if (waits) {
            second = first;
            waits = run_wait_lap(second) && second.leaves_as(first);
        }
    }
    if (!waits) {
        seen.fails = static_cast<u8>(std::min(seen.fails + 1, 4));
        seen.rest = static_cast<u8>((1u << seen.fails) - 1);
        return;
    }
    seen.fails = 0;
    const u64 laps = (cached_chain_deadline - now - 1) / first.cost;
    if (laps < 2) return;
    const u64 passed = (laps - 1) * first.cost;
    wait_idle_ticks += passed;
    ++wait_idles;
    cycles += passed;
    *master_cycles += passed;
}
