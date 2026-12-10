// A wait around a call: a loop that asks a function until it answers, as a title waits for Direct3D's
// GetVisibilityTestResult. A call ends a CFG unit, so the loop's units each see a part of it; when the one that
// closes the loop is built, the whole lap is followed here from the loop's head, into the calls and back out by the
// return addresses they push.
//
// The path that waits leaves everything as it found it: it loads what it likes, stores only what it stored the lap
// before (return addresses, constants, registers it does not change), and what it computes it computes anew. The
// edge that closes the loop knows that path by its cycles alone, so no other path around may take as many: every
// path of no more cycles is followed, whatever it does, and one that cannot be followed is the end of it.
// The code followed is part of what the closing unit depends on.

template<variants V>
struct core<V>::wait_path {
    enum class kind : u8 { computed, head, constant, frame };
    // head: register n as the lap began. frame: n bytes from the stack pointer as the lap began.
    struct value {
        kind what{kind::computed};
        u32 n{};
        bool operator==(const value &) const = default;
    };
    struct slot { i32 at{}; value held; };
    static constexpr u8 carry = 1, result = 2, overflow = 4, all_flags = 7;
    // A register's parts: its low byte, the byte above, the rest.
    static constexpr u32 low = 1, high = 2, whole = 7;
    std::array<value, 8> r;
    std::array<u8, 8> computed{}; // the parts of it computed since it was written whole
    std::array<slot, 16> slots;
    u32 slot_count{}, pc{}, cost{}, steps{}, calls{};
    u32 uses{}; // the parts of the registers at the head the lap depends on, three bits each
    u8 flags{}; // set since the head
    bool pure{true}, polls{}, loose{};

    void use(const value &v, u32 parts = whole) {
        if (v.what == kind::head) uses |= parts << (3 * v.n);
    }
    static u32 parts_of(u32 reg, u32 bytes) { return bytes == 4 ? whole : bytes == 2 ? low | high : reg < 4 ? low : high; }
    value read(u32 reg, u32 bytes) {
        const u32 full = bytes == 1 ? reg & 3 : reg;
        use(r[full], parts_of(reg, bytes) & ~computed[full]);
        return bytes == 4 && !computed[full] ? r[full] : value{};
    }
    void write(u32 reg, u32 bytes, const value &v) {
        const u32 full = bytes == 1 ? reg & 3 : reg;
        if (bytes == 4) {
            r[full] = v;
            computed[full] = 0;
        } else {
            computed[full] |= static_cast<u8>(parts_of(reg, bytes));
        }
    }
    // A copy of the whole register is no use of it yet.
    [[nodiscard]] value copy(u32 reg) { return computed[reg] ? read(reg, 4) : r[reg]; }
    void forget() {
        pure = false;
        for (u32 n = 0; n < 8; ++n)
            if (n != 4) write(n, 4, {});
        flags = all_flags;
    }
    [[nodiscard]] bool needs(u32 condition) const {
        static constexpr u8 bits[8]{overflow, carry, result, carry | result, result, result, result | overflow,
                                    result | overflow};
        return (flags & bits[(condition >> 1) & 7]) == bits[(condition >> 1) & 7];
    }
    value load(i32 at, u32 bytes) {
        for (u32 n = 0; n < slot_count; ++n) {
            if (at >= slots[n].at + 4 || slots[n].at >= at + static_cast<i32>(bytes)) continue;
            if (slots[n].at == at && bytes == 4) return slots[n].held;
            pure = false;
            return {};
        }
        // Below the head's stack pointer lies what an earlier lap or an interrupt left.
        if (at < 0) pure = false;
        polls = true;
        return {};
    }
    void store(i32 at, u32 bytes, const value &v) {
        u32 kept = 0;
        for (u32 n = 0; n < slot_count; ++n)
            if (at >= slots[n].at + 4 || slots[n].at >= at + static_cast<i32>(bytes)) slots[kept++] = slots[n];
        slot_count = kept;
        if (bytes != 4 || v.what == kind::computed || slot_count == slots.size()) pure = false;
        use(v);
        if (bytes == 4 && slot_count < slots.size()) slots[slot_count++] = {at, v};
    }
    // The lap leaves everything it depends on as it was at the head; what else it leaves it computed anew. A register
    // left with another's value at the head depends on that one: values passed along take laps to settle.
    [[nodiscard]] bool returns_to_head() const {
        if (!pure || !polls || computed[4] || r[4] != value{kind::frame, 0}) return false;
        u32 needed = uses;
        for (u32 n = 0; n < 8; ++n)
            if (r[n].what == kind::head && r[n].n != n) needed |= (whole & ~u32{computed[n]}) << (3 * r[n].n);
        for (u32 n = 0; n < 8; ++n)
            if (const u32 parts = needed >> (3 * n) & whole)
                if (r[n] != value{kind::head, n} || (computed[n] & parts)) return false;
        return true;
    }
};

// The instruction carried out on the path's values: false if where it goes next or the stack is not known.
template<variants V>
bool core<V>::follow_wait_instruction(const decoded_cell_build &c, wait_path &p, u32 &taken, bool &forks) {
    using value = typename wait_path::value;
    using kind = typename wait_path::kind;
    const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7, rm = c.modrm & 7, next = p.pc + c.length;
    const u32 word = c.osize32 ? 4 : 2, width = op & 1 ? word : 1;
    forks = false;
    p.cost += c.modeled_cycles;
    if (!c.modeled_cycles) p.loose = true;
    const auto near_target = [&](bool short_form) {
        return next + (short_form ? static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0))) : c.immediate0);
    };
    const auto place = [&](i32 &at) { // the operand's address: on this lap's stack, or anywhere
        const bool based = c.ea.base < 8, indexed = c.ea.index < 8;
        if (c.seg_override < 0 && based && !indexed && !p.computed[c.ea.base] && p.r[c.ea.base].what == kind::frame) {
            at = static_cast<i32>(p.r[c.ea.base].n) + c.ea.displacement;
            return true;
        }
        if (based) p.read(c.ea.base, 4);
        if (indexed) p.read(c.ea.index, 4);
        if ((based && p.r[c.ea.base].what == kind::frame) || (indexed && p.r[c.ea.index].what == kind::frame))
            p.pure = false;
        return false;
    };
    const auto read_rm = [&](u32 bytes) -> value {
        if (c.ea.is_reg) return p.read(rm, bytes);
        i32 at = 0;
        if (place(at)) return p.load(at, bytes);
        p.polls = true;
        return {};
    };
    const auto write_rm = [&](u32 bytes, const value &v) {
        if (c.ea.is_reg) {
            p.write(rm, bytes, v);
            return;
        }
        i32 at = 0;
        if (place(at)) p.store(at, bytes, v);
        else p.pure = false;
    };
    const auto moves_stack = [&] { return p.r[4].what != kind::frame || p.computed[4]; };
    const auto push = [&](const value &v) {
        p.r[4].n -= 4;
        p.store(static_cast<i32>(p.r[4].n), 4, v);
    };
    const auto pop = [&] {
        const value v = p.load(static_cast<i32>(p.r[4].n), 4);
        p.r[4].n += 4;
        return v;
    };
    if ((c.has_ea && !c.ea.is_reg && (!c.asize32 || c.ea.undefined_sib)) || c.has_lock) p.pure = false;
    if (c.rep && !(op == 0x90 && c.rep == 0xf3)) {
        p.pure = false;
        p.loose = true;
    }
    taken = next;
    if (op < 0x40 && (op & 7) < 6) {
        const u32 group = op >> 3, form = op & 7;
        const u32 bytes = form == 0 || form == 2 || form == 4 ? 1 : word;
        if ((group == 2 || group == 3) && !(p.flags & wait_path::carry)) p.pure = false;
        const bool same = c.ea.is_reg && form < 4 && rm == sub && bytes == 4 && (group == 5 || group == 6);
        if (same) {
            p.write(rm, 4, {kind::constant, 0});
        } else if (form < 2) {
            p.read(sub, bytes);
            read_rm(bytes);
            if (group != 7) write_rm(bytes, {});
        } else if (form < 4) {
            read_rm(bytes);
            p.read(sub, bytes);
            if (group != 7) p.write(sub, bytes, {});
        } else {
            p.read(0, bytes);
            if (group != 7) p.write(0, bytes, {});
        }
        p.flags = wait_path::all_flags;
        return !moves_stack();
    }
    if (op >= 0x40 && op <= 0x4f) {
        p.read(op & 7, word);
        p.write(op & 7, word, {});
        p.flags |= wait_path::result | wait_path::overflow;
        return !moves_stack();
    }
    if (op >= 0x50 && op <= 0x57) {
        if (!c.osize32) return false;
        push((op & 7) == 4 ? value{} : p.copy(op & 7));
        return true;
    }
    if (op >= 0x58 && op <= 0x5f) {
        if (!c.osize32 || (op & 7) == 4) return false;
        const value v = pop();
        p.write(op & 7, 4, v);
        return true;
    }
    if ((op >= 0x70 && op <= 0x7f) || (op == 0x0f && op2 >= 0x80 && op2 <= 0x8f)) {
        if (!c.osize32) return false;
        if (!p.needs((op == 0x0f ? op2 : op) & 15)) p.pure = false;
        taken = near_target(op != 0x0f);
        forks = true;
        return true;
    }
    switch (op) {
        case 0x68: case 0x6a:
            if (!c.osize32) return false;
            push({kind::constant, op == 0x68 ? c.immediate0 : static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0)))});
            return true;
        case 0x80: case 0x81: case 0x83: {
            const value was = c.ea.is_reg && word == 4 && op != 0x80 && !p.computed[rm] ? p.r[rm] : value{};
            if (was.what == kind::frame && (sub == 0 || sub == 5)) { // a stack or frame pointer moved
                const u32 by = op == 0x83 ? static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0))) : c.immediate0;
                p.write(rm, 4, {kind::frame, sub ? was.n - by : was.n + by});
            } else {
                if ((sub == 2 || sub == 3) && !(p.flags & wait_path::carry)) p.pure = false;
                read_rm(width);
                if (sub != 7) write_rm(width, {});
            }
            p.flags = wait_path::all_flags;
            return !moves_stack();
        }
        case 0x84: case 0x85: read_rm(width); p.read(sub, width); p.flags = wait_path::all_flags; return true;
        case 0x88: case 0x89:
            if (c.ea.is_reg && word == 4 && op == 0x89) p.write(rm, 4, p.copy(sub));
            else write_rm(width, p.read(sub, width));
            return !moves_stack();
        case 0x8a: case 0x8b:
            if (c.ea.is_reg && word == 4 && op == 0x8b) p.write(sub, 4, p.copy(rm));
            else p.write(sub, width, read_rm(width));
            return !moves_stack();
        case 0x8d: {
            if (c.ea.is_reg) return false;
            i32 at = 0;
            p.write(sub, word, place(at) ? value{kind::frame, static_cast<u32>(at)} : value{});
            return !moves_stack();
        }
        case 0x90: return true;
        case 0x98: p.read(0, word == 4 ? 2 : 1); p.write(0, word, {}); return true;
        case 0x99: p.read(0, word); p.write(2, word, {}); return true;
        case 0xa0: case 0xa1: p.polls = true; p.write(0, width, {}); return true;
        case 0xa2: case 0xa3: p.read(0, width); p.pure = false; return true;
        case 0xa8: case 0xa9: p.read(0, width); p.flags = wait_path::all_flags; return true;
        case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
            p.write(op & 7, 1, {});
            return true;
        case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
            p.write(op & 7, word, {kind::constant, c.immediate0});
            return !moves_stack();
        case 0xc0: case 0xc1: case 0xd0: case 0xd1:
            read_rm(width);
            write_rm(width, {});
            if (sub < 4) p.pure = false; // rotates keep some flags
            p.flags = wait_path::carry | wait_path::result;
            if (op < 0xd0 && !(c.immediate0 & 31)) p.pure = false;
            return !moves_stack();
        case 0xc2: case 0xc3: {
            if (!c.osize32) return false;
            const value to = pop();
            if (to.what != kind::constant) return false;
            if (op == 0xc2) p.r[4].n += c.immediate0 & 0xffff;
            taken = to.n;
            return true;
        }
        case 0xc6: case 0xc7:
            if (sub) return false;
            write_rm(width, {kind::constant, c.immediate0});
            return !moves_stack();
        case 0xc9: {
            if (!c.osize32 || p.r[5].what != kind::frame || p.computed[5]) return false;
            p.r[4] = p.r[5];
            const value v = pop();
            p.write(5, 4, v);
            return true;
        }
        case 0xe0: case 0xe1: case 0xe2: case 0xe3:
            if (!c.osize32) return false;
            p.pure = false;
            p.write(1, 4, {});
            taken = near_target(true);
            forks = true;
            return true;
        case 0xe8:
            if (!c.osize32) return false;
            ++p.calls;
            push({kind::constant, next});
            taken = near_target(false);
            return true;
        case 0xe9: case 0xeb:
            if (!c.osize32) return false;
            taken = near_target(op == 0xeb);
            return true;
        case 0xf6: case 0xf7:
            if (sub < 2) {
                read_rm(width);
                p.flags = wait_path::all_flags;
            } else if (sub < 4) {
                read_rm(width);
                write_rm(width, {});
                if (sub == 3) p.flags = wait_path::all_flags;
            } else {
                p.forget();
            }
            return !moves_stack();
        case 0xfe: case 0xff:
            if (sub < 2) {
                read_rm(width);
                write_rm(width, {});
                p.flags |= wait_path::result | wait_path::overflow;
                return !moves_stack();
            }
            if (op == 0xff && sub == 6 && c.osize32) {
                push(read_rm(4));
                return true;
            }
            return false;
        case 0x0f: {
            if (op2 >= 0x90 && op2 <= 0x9f) {
                if (!p.needs(op2 & 15)) p.pure = false;
                write_rm(1, {});
                return true;
            }
            if (op2 >= 0x40 && op2 <= 0x4f) {
                if (!p.needs(op2 & 15)) p.pure = false;
                read_rm(word);
                p.read(sub, word);
                p.write(sub, word, {});
                return !moves_stack();
            }
            if (op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf) {
                read_rm(op2 & 1 ? 2 : 1);
                p.write(sub, word, {});
                return !moves_stack();
            }
            if (op2 == 0xba && sub == 4) {
                read_rm(word);
                p.flags |= wait_path::carry;
                return true;
            }
            // System calls, segment pushes and pops, and what raises an exception go elsewhere.
            if (op2 == 0x05 || op2 == 0x07 || op2 == 0x0b || op2 == 0x34 || op2 == 0x35 || op2 == 0xa0 || op2 == 0xa1 ||
                op2 == 0xa8 || op2 == 0xa9 || op2 == 0xaa || op2 == 0xb2 || op2 == 0xff || op2 == 0x01 || op2 == 0x22)
                return false;
            p.forget();
            return true;
        }
        case 0x69: case 0x6b: case 0x86: case 0x87: case 0x9b: case 0x9e: case 0x9f: case 0xd2: case 0xd3: case 0xd6:
        case 0xd7: case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae:
        case 0xaf: case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: case 0xf8:
        case 0xf9: case 0xfa: case 0xfb: case 0xfc: case 0xfd: case 0x27: case 0x2f: case 0x37: case 0x3f: case 0x91:
        case 0x92: case 0x93: case 0x95: case 0x96: case 0x97: case 0xec: case 0xed: case 0xee: case 0xef: case 0xe4:
        case 0xe5: case 0xe6: case 0xe7:
            if (c.has_ea && c.ea.is_reg && (op == 0x86 || op == 0x87) && (rm == 4 || sub == 4)) return false;
            if (op >= 0xe4 && op <= 0xef) p.loose = true;
            p.forget();
            return true;
        default: return false;
    }
}

// The instruction at `pc`, kept with the bytes it was read from; none where it cannot be read as it stands.
template<variants V>
const typename core<V>::decoded_region_instruction *core<V>::wait_instruction(u32 pc, wait_code &code) {
    if (const auto held = code.find(pc); held != code.end()) return held->second.cell.length ? &held->second : nullptr;
    auto &made = code[pc];
    auto &cell = made.cell;
    cell.seg_override = -1;
    cell.osize32 = cell.asize32 = true;
    u32 page = ~0u, physical = 0;
    const auto read_code = [&](u8 &byte) {
        const u32 offset = pc + cell.length, linear = segd[SEG_CS].base + offset;
        if (cell.length >= made.code_bytes.size() || offset > segd[SEG_CS].limit) return false;
        if (linear >> 12 != page) {
            if (!probe_translate_fetch<true>(linear, physical)) return false;
            page = linear >> 12;
            physical &= ~0xfffu;
        }
        const u8 *ram = ram_at(physical | (linear & 0xfff), 1);
        if (!ram) return false;
        made.physical_bytes[cell.length] = physical | (linear & 0xfff);
        made.code_bytes[cell.length++] = byte = *ram;
        return true;
    };
    if (decode_cached_instruction_bytes(segd[SEG_CS].base + pc, cell, read_code)) return &made;
    cell.length = 0;
    return nullptr;
}

// The cycles of the lap that waits, from `head` around to the conditional jump at `closing` back to it; 0 for none,
// and then why in `reason`. `calls`: the calls on that lap.
template<variants V>
u32 core<V>::wait_call_cost(u32 head, u32 closing, wait_code &code, u32 *calls, const char **reason) {
    using kind = typename wait_path::kind;
    u32 wait = 0, left = 4096, wait_calls = 0;
    const auto refuse = [&](const char *why) {
        if (reason) *reason = why;
        return 0u;
    };
    for (u32 pass = 0; pass < 2; ++pass) {
        std::vector<wait_path> paths(1);
        paths[0].pc = head;
        for (u32 n = 0; n < 8; ++n) paths[0].r[n] = {n == 4 ? kind::frame : kind::head, n == 4 ? 0 : n};
        while (!paths.empty()) {
            wait_path p = paths.back();
            paths.pop_back();
            for (;;) {
                if (pass ? p.cost > wait : !p.pure || p.steps > 96) break;
                const u32 at = p.pc;
                const decoded_region_instruction *i = left ? wait_instruction(at, code) : nullptr;
                if (!i || paths.size() > 64) {
                    if (pass || !left) return refuse(!left || paths.size() > 64 ? "budget" : "unfollowable");
                    break;
                }
                --left;
                ++p.steps;
                u32 taken = 0;
                bool forks = false;
                if (!follow_wait_instruction(i->cell, p, taken, forks)) {
                    if (!pass) break;
                    if (p.cost <= wait) return refuse("unfollowable");
                    break;
                }
                if (!forks) {
                    p.pc = taken;
                    continue;
                }
                if (at == closing && taken == head) {
                    if (!pass) {
                        if (p.returns_to_head() && !p.loose && (!wait || p.cost < wait)) {
                            wait = p.cost;
                            wait_calls = p.calls;
                        }
                        break;
                    }
                    if (p.cost <= wait && !p.returns_to_head() && (p.loose || p.cost == wait)) return refuse("impure");
                } else {
                    paths.push_back(p);
                    paths.back().pc = taken;
                }
                p.pc = at + i->cell.length;
            }
        }
        if (!wait) return refuse("impure");
    }
    if (calls) *calls = wait_calls;
    return wait;
}

// The unit's edges that close such a loop: back past its own start to a head whose last instruction before the unit
// is a call.
template<variants V>
void core<V>::note_wait_calls(decoded_region &region, bool para) {
    if (!wait_loops_idle || region.graph.entry_failure != region::stop::none || region.graph.blocks.empty()) return;
    const u32 entry = region.graph.blocks.front().pc;
    for (auto &block : region.graph.blocks) {
        if (block.successors.size() != 2 || block.successors[1].block != region::no_index) continue;
        const auto &last = region.graph.nodes[block.nodes.back()].insn;
        auto &edge = block.successors[1];
        const u32 head = edge.pc;
        if (last.kind != region::flow::conditional || last.target != head || head >= entry || entry - head > 64) continue;
        wait_code code;
        // The code from the head to the unit falls into it through a call.
        u32 pc = head;
        bool called = false;
        while (pc < entry) {
            const auto *instruction = wait_instruction(pc, code);
            if (!instruction) break;
            called = instruction->cell.opcode == 0xe8;
            pc += instruction->cell.length;
        }
        if (pc != entry || !called) continue;
        u32 calls = 0;
        const char *reason = nullptr;
        const u32 cost = wait_call_cost(head, last.pc, code, &calls, &reason);
        region::note_wait_site("call", head, last.pc, cost, calls, para ? "para" : "cfg", cost ? nullptr : reason);
        if (!cost) continue;
        edge.wait_cost = cost;
        edge.wait_mark = last.pc + 1;
        for (const auto &[at, made] : code)
            for (u32 n = 0; n < made.cell.length; ++n)
                region.wait_bytes.push_back({at + n, made.physical_bytes[n], made.code_bytes[n]});
    }
}
