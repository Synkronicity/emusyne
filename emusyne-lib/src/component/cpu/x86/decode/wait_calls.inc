// A wait around a call: a loop that asks a function until it answers, as a title waits for Direct3D's
// GetVisibilityTestResult or for timeGetTime to reach a frame's end. A call ends a CFG unit, so the loop's units each
// see a part of it; when the one that closes the loop is built, the whole lap is followed here from the loop's head,
// into the calls and back out by the return addresses they push.
//
// The path that waits is one that, on unchanged memory, does the same thing each time round:
// - what decides its way comes from loads, constants and registers it leaves as they were;
// - what it stores it works out from the same (loads, copies, arithmetic on them: mul and div too), to places it can
//   name: its own stack, a frame off a register it leaves alone, a fixed address. Places named differently are taken
//   to be different memory (the stack is not where a title's globals are);
// - a place it reads before writing may take a value from what it loaded, but not from a place the lap itself
//   changes: no counter ([x] = [x] + 1), no swap, no chain of copies longer than one lap. So after one such lap the
//   memory it depends on is what every later lap would leave.
// The edge that closes the loop knows that path by its cycles alone, so no other path around may take as many: every
// path of no more cycles is followed, whatever it does, and one that cannot be followed is the end of it. After two
// laps of those cycles one after the other, the laps up to the next event are passed over on a fixed clock, exactly as
// many as fit, or, under dynamic timing, the lap parks at the head until an event. On the single-core Xbox the memory
// those laps read changes only when an event writes it or an interrupt comes, both between slices; a lap that reads or
// writes a device or a page the GPU has work on loses its mark.
//
// Two shapes. A: the closing jump (conditional or not) goes back to a head before the unit, from which code comes to
// the call whose return starts the unit (Destroy All Humans! 2). B: a block of the unit ends in the call, and what
// follows its return comes back to the unit's start (a unit holds nothing before its own start), so the lap begins at
// the called function and closes at that call (Gravity Games Bike's frame limiter: head: if (now >= end) leave;
// prev = now; now = timeGetTime(); goto head). The code followed, and the import slots jumped through, are part of
// what the closing unit depends on.

template<variants V>
struct core<V>::wait_path {
    // computed: worked out in the lap, from the places `deps` names among those it read before writing them. head:
    // register n as the lap began. constant n. frame: n bytes from the stack pointer as the lap began. old: what the
    // lap's n-th read place held as the lap began.
    enum class kind : u8 { computed, head, constant, frame, old };
    struct value {
        kind what{kind::computed};
        u32 n{};
        u64 deps{};
        bool operator==(const value &) const = default;
        [[nodiscard]] bool named() const { return what != kind::computed; }
    };
    // A place: off a register as the lap began (base < 8), off the stack pointer as the lap began (frame), or fixed.
    static constexpr u8 frame_base = 8, fixed_base = 9;
    struct place {
        u8 base{}, bytes{};
        i32 at{};
        bool operator==(const place &) const = default;
        [[nodiscard]] bool overlaps(const place &o) const {
            return base == o.base && at < o.at + o.bytes && o.at < at + bytes;
        }
    };
    struct slot { place where; value held; };
    struct choice { u8 op, width, condition; value a, b; bool taken; };
    static constexpr u8 carry = 1, result = 2, overflow = 4, all_flags = 7;
    // A register's parts: its low byte, the byte above, the rest.
    static constexpr u32 low = 1, high = 2, whole = 7;
    std::array<value, 8> r;
    std::array<u8, 8> computed{}; // the parts of it computed since it was written whole
    std::array<u64, 8> part_deps{};
    std::vector<slot> slots;
    std::vector<place> reads; // read before written, in order: old n
    std::vector<choice> choices;
    std::vector<u64> seen; // states at backward jumps
    u32 pc{}, cost{}, steps{}, calls{};
    u32 uses{}; // the parts of the registers at the head the lap depends on, three bits each
    u8 flags{}; // set since the head
    u64 flag_deps{};
    // The flags as one known operation left them: its operands (for a jump decided the same way again), or its result.
    bool flags_named{}, flags_known{};
    u8 flags_op{}, flags_width{};
    value flags_a, flags_b;
    u32 known_result{};
    bool known_carry{}, known_overflow{};
    bool pure{true}, polls{}, loose{}; // loose: cycles not known (an instruction of none, a string)
    const char *why{};

    void impure(const char *reason) {
        if (pure) why = reason;
        pure = false;
    }
    static value join(const value &a, const value &b) { return {kind::computed, 0, a.deps | b.deps}; }
    void use(const value &v, u32 parts = whole) {
        if (v.what == kind::head) uses |= parts << (3 * v.n);
    }
    static u32 parts_of(u32 reg, u32 bytes) { return bytes == 4 ? whole : bytes == 2 ? low | high : reg < 4 ? low : high; }
    value read(u32 reg, u32 bytes) {
        const u32 full = bytes == 1 ? reg & 3 : reg;
        use(r[full], parts_of(reg, bytes) & ~computed[full]);
        if (bytes == 4 && !computed[full]) return r[full];
        return {kind::computed, 0, r[full].deps | part_deps[full]};
    }
    void write(u32 reg, u32 bytes, const value &v) {
        const u32 full = bytes == 1 ? reg & 3 : reg;
        if (bytes == 4) {
            r[full] = v;
            computed[full] = 0;
            part_deps[full] = 0;
        } else {
            computed[full] |= static_cast<u8>(parts_of(reg, bytes));
            part_deps[full] |= v.deps;
        }
    }
    // A copy of the whole register is no use of it yet.
    [[nodiscard]] value copy(u32 reg) { return computed[reg] ? read(reg, 4) : r[reg]; }
    void forget(const char *reason) {
        impure(reason);
        for (u32 n = 0; n < 8; ++n)
            if (n != 4) write(n, 4, {});
        set_flags(all_flags, 0);
    }
    void set_flags(u8 set, u64 deps) {
        flags |= set;
        flag_deps = deps;
        flags_named = flags_known = false;
    }
    [[nodiscard]] bool needs(u32 condition) const {
        static constexpr u8 bits[8]{overflow, carry, result, carry | result, result, result, result | overflow,
                                    result | overflow};
        return (flags & bits[(condition >> 1) & 7]) == bits[(condition >> 1) & 7];
    }
    // The way a conditional jump goes when the flags say: 0, 1, or 2 for either.
    [[nodiscard]] u32 decided(u32 condition) const {
        if (flags_known) {
            const u32 sign = 1u << (flags_width * 8 - 1), mask = flags_width == 4 ? ~0u : sign * 2 - 1;
            const bool zf = !(known_result & mask), sf = known_result & sign;
            bool holds = false;
            switch ((condition >> 1) & 7) {
                case 0: holds = known_overflow; break;
                case 1: holds = known_carry; break;
                case 2: holds = zf; break;
                case 3: holds = known_carry || zf; break;
                case 4: holds = sf; break;
                case 5: return 2; // parity
                case 6: holds = sf != known_overflow; break;
                case 7: holds = zf || sf != known_overflow; break;
            }
            return holds != (condition & 1) ? 1 : 0;
        }
        if (flags_named)
            for (const auto &c : choices)
                if (c.op == flags_op && c.width == flags_width && c.condition == condition && c.a == flags_a &&
                    c.b == flags_b) return c.taken;
        return 2;
    }
    void decide(u32 condition, bool taken) {
        if (flags_named && !flags_known) choices.push_back({flags_op, flags_width, static_cast<u8>(condition), flags_a,
                                                            flags_b, taken});
    }
    // An ALU operation's flags: known when both sides are constants, named when both are values the lap knows.
    void alu_flags(u32 op, u32 width, const value &a, const value &b) {
        set_flags(all_flags, a.deps | b.deps);
        if (op == 2 || op == 3) return;
        flags_op = static_cast<u8>(op);
        flags_width = static_cast<u8>(width);
        flags_a = a;
        flags_b = b;
        flags_named = a.named() && b.named();
        if (a.what != kind::constant || b.what != kind::constant) return;
        const u64 mask = width == 4 ? 0xffff'ffffull : (1ull << (width * 8)) - 1, sign = (mask + 1) >> 1;
        const u64 x = a.n & mask, y = b.n & mask;
        u64 out = 0;
        known_carry = known_overflow = false;
        switch (op) {
            case 0: out = x + y; known_carry = out > mask; known_overflow = (~(x ^ y) & (x ^ out) & sign) != 0; break;
            case 1: out = x | y; break;
            case 4: out = x & y; break;
            case 5: case 7:
                out = x - y;
                known_carry = x < y;
                known_overflow = ((x ^ y) & (x ^ out) & sign) != 0;
                break;
            case 6: out = x ^ y; break;
            default: return;
        }
        known_result = static_cast<u32>(out & mask);
        flags_known = true;
    }
    [[nodiscard]] static u32 fold(u32 op, u32 x, u32 y) {
        switch (op) {
            case 0: return x + y;
            case 1: return x | y;
            case 4: return x & y;
            case 5: return x - y;
            case 6: return x ^ y;
            default: return 0;
        }
    }
    value load(const place &at) {
        for (const auto &s : slots) {
            if (!s.where.overlaps(at)) continue;
            if (s.where == at) return s.held;
            if (at.at >= s.where.at && at.at + at.bytes <= s.where.at + s.where.bytes) return {kind::computed, 0, s.held.deps};
            impure("partial");
            return {};
        }
        // Below the head's stack pointer lies what an earlier lap or an interrupt left.
        if (at.base == frame_base && at.at < 0) {
            impure("below-stack");
            return {};
        }
        polls = true;
        for (u32 n = 0; n < reads.size(); ++n)
            if (reads[n] == at) return {kind::old, n, u64{1} << n};
        if (reads.size() == 64) {
            impure("budget");
            return {};
        }
        reads.push_back(at);
        return {kind::old, static_cast<u32>(reads.size() - 1), u64{1} << (reads.size() - 1)};
    }
    // A register copied into memory is used only if the copy is still there at the end (settles).
    void store(const place &at, const value &v) {
        for (auto &s : slots) {
            if (!s.where.overlaps(at)) continue;
            if (s.where == at) {
                s.held = v;
                return;
            }
            impure("partial");
            return;
        }
        if (slots.size() == 64) {
            impure("budget");
            return;
        }
        slots.push_back({at, v});
    }
    [[nodiscard]] u64 state() const {
        u64 h = pc;
        const auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
        for (u32 n = 0; n < 8; ++n) {
            mix(static_cast<u64>(r[n].what) << 40 | r[n].n);
            mix(r[n].deps);
            mix(computed[n]);
            mix(part_deps[n]);
        }
        for (const auto &s : slots) {
            mix(static_cast<u64>(s.where.base) << 40 | static_cast<u64>(s.where.bytes) << 32 | static_cast<u32>(s.where.at));
            mix(static_cast<u64>(s.held.what) << 40 | s.held.n);
            mix(s.held.deps);
        }
        for (const auto &at : reads) mix(static_cast<u64>(at.base) << 40 | static_cast<u64>(at.bytes) << 32 | static_cast<u32>(at.at));
        for (const auto &c : choices) {
            mix(c.op | u64{c.width} << 8 | u64{c.condition} << 16 | u64{c.taken} << 24);
            mix(static_cast<u64>(c.a.what) << 40 | c.a.n);
            mix(static_cast<u64>(c.b.what) << 40 | c.b.n);
        }
        mix(uses);
        mix(flags | u64{flags_named} << 8 | u64{flags_known} << 9 | u64{loose} << 10 | u64{pure} << 11);
        mix(flag_deps);
        mix(static_cast<u64>(flags_a.what) << 40 | flags_a.n);
        mix(static_cast<u64>(flags_b.what) << 40 | flags_b.n);
        mix(flags_op | u64{flags_width} << 8 | u64{known_result} << 16);
        return h;
    }
    // At the closing edge: the lap leaves the registers it depends on as they were and the stack where it found it,
    // and no place it read before writing comes back to itself through what it stored (else: why).
    [[nodiscard]] const char *settles() const {
        if (!pure) return why;
        if (!polls) return "no-poll";
        if (computed[4] || r[4] != value{kind::frame, 0}) return "stack";
        u32 needed = uses;
        for (u32 n = 0; n < 8; ++n)
            if (r[n].what == kind::head && r[n].n != n) needed |= (whole & ~u32{computed[n]}) << (3 * r[n].n);
        for (const auto &s : slots)
            if (s.held.what == kind::head) needed |= whole << (3 * s.held.n);
        for (u32 n = 0; n < 8; ++n)
            if (const u32 parts = needed >> (3 * n) & whole)
                if (r[n] != value{kind::head, n} || (computed[n] & parts)) return "counter";
        // What each place read before written holds at the end, in terms of what the read places held at the start.
        std::array<u64, 64> next{};
        u64 changed = 0;
        for (u32 n = 0; n < reads.size(); ++n)
            for (const auto &s : slots) {
                if (!s.where.overlaps(reads[n])) continue;
                if (s.where != reads[n] || s.held != value{kind::old, n, u64{1} << n}) { // else it is left as it was
                    next[n] |= s.held.deps;
                    changed |= u64{1} << n;
                }
            }
        // Two laps of it are seen before the edge passes over the rest: what a place takes from what the lap read
        // must be settled by then, so it may not come from a place the lap itself changes (a counter, a swap, or a
        // chain of copies longer than the laps seen).
        for (u32 n = 0; n < reads.size(); ++n)
            if (next[n] & changed) return "counter";
        return nullptr;
    }
};

// The instruction carried out on the path's values: false if where it goes next or the stack is not known. `forks`:
// a conditional jump the path's values do not decide; `taken` is where it goes if it is taken.
template<variants V>
bool core<V>::follow_wait_instruction(const decoded_cell_build &c, wait_path &p, u32 &taken, bool &forks,
                                      wait_code &code) {
    using value = typename wait_path::value;
    using kind = typename wait_path::kind;
    using place = typename wait_path::place;
    const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7, rm = c.modrm & 7, next = p.pc + c.length;
    const u32 word = c.osize32 ? 4 : 2, width = op & 1 ? word : 1;
    forks = false;
    p.cost += c.modeled_cycles;
    if (!c.modeled_cycles) p.loose = true;
    const auto near_target = [&](bool short_form) {
        return next + (short_form ? static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0))) : c.immediate0);
    };
    // The operand's place, if the lap can name it; else what its address depends on.
    const auto locate = [&](place &at, u32 bytes, value &address) {
        const bool based = c.ea.base < 8, indexed = c.ea.index < 8;
        at.bytes = static_cast<u8>(bytes);
        if (c.seg_override < 0 && !indexed) {
            const value base = based ? p.read(c.ea.base, 4) : value{kind::constant, 0};
            if (base.what == kind::frame) {
                at.base = wait_path::frame_base;
                at.at = static_cast<i32>(base.n) + c.ea.displacement;
                return true;
            }
            if (base.what == kind::constant) {
                at.base = wait_path::fixed_base;
                at.at = static_cast<i32>(base.n + static_cast<u32>(c.ea.displacement));
                return true;
            }
            if (base.what == kind::head && base.n != 4) {
                at.base = static_cast<u8>(base.n);
                at.at = c.ea.displacement;
                return true;
            }
            address = base;
            return false;
        }
        address = {};
        if (based) address = wait_path::join(address, p.read(c.ea.base, 4));
        if (indexed) address = wait_path::join(address, p.read(c.ea.index, 4));
        return false;
    };
    const auto read_rm = [&](u32 bytes) -> value {
        if (c.ea.is_reg) return p.read(rm, bytes);
        place at;
        value address;
        if (locate(at, bytes, address)) return p.load(at);
        p.polls = true;
        return {kind::computed, 0, address.deps};
    };
    const auto write_rm = [&](u32 bytes, const value &v) {
        if (c.ea.is_reg) {
            p.write(rm, bytes, v);
            return;
        }
        place at;
        value address;
        if (locate(at, bytes, address)) p.store(at, v);
        else p.impure("store-address");
    };
    const auto moves_stack = [&] { return p.r[4].what != kind::frame || p.computed[4]; };
    const auto push = [&](const value &v) {
        p.r[4].n -= 4;
        p.store({wait_path::frame_base, 4, static_cast<i32>(p.r[4].n)}, v);
    };
    const auto pop = [&] {
        const value v = p.load({wait_path::frame_base, 4, static_cast<i32>(p.r[4].n)});
        p.r[4].n += 4;
        return v;
    };
    // A jump through a fixed slot, an import's: the slot is read now and is part of what the unit depends on.
    const auto slot_target = [&](u32 &to) {
        if (!c.has_ea || c.ea.is_reg || c.ea.base < 8 || c.ea.index < 8 || c.seg_override >= 0 || !c.osize32 ||
            segd[SEG_DS].base != segd[SEG_CS].base) return false;
        const u32 at = static_cast<u32>(c.ea.displacement);
        u32 bytes = 0;
        for (u32 n = 0; n < 4; ++n) {
            const u32 linear = segd[SEG_CS].base + at + n;
            u32 physical = 0;
            if (!probe_translate_fetch<true>(linear, physical)) return false;
            physical = (physical & ~0xfffu) | (linear & 0xfff);
            const u8 *ram = ram_at(physical, 1);
            if (!ram) return false;
            code.data[at + n] = {physical, *ram};
            bytes |= u32{*ram} << (8 * n);
        }
        to = bytes;
        return true;
    };
    if ((c.has_ea && !c.ea.is_reg && (!c.asize32 || c.ea.undefined_sib)) || c.has_lock) p.impure("form");
    if (c.rep && !(op == 0x90 && c.rep == 0xf3)) {
        p.impure("string");
        p.loose = true;
    }
    taken = next;
    if (op < 0x40 && (op & 7) < 6) {
        const u32 group = op >> 3, form = op & 7;
        const u32 bytes = form == 0 || form == 2 || form == 4 ? 1 : word;
        const bool with_carry = group == 2 || group == 3;
        if (with_carry && !(p.flags & wait_path::carry)) p.impure("flags-before");
        const u64 carry_deps = with_carry ? p.flag_deps : 0;
        const bool same = c.ea.is_reg && form < 4 && rm == sub && bytes == 4 && (group == 5 || group == 6);
        if (same) {
            p.write(rm, 4, {kind::constant, 0});
            p.alu_flags(group, 4, {kind::constant, 0}, {kind::constant, 0});
            return true;
        }
        value a, b;
        if (form < 2) {
            b = p.read(sub, bytes);
            a = read_rm(bytes);
        } else if (form < 4) {
            b = read_rm(bytes);
            a = p.read(sub, bytes);
        } else {
            a = p.read(0, bytes);
            b = {kind::constant, form == 4 ? c.immediate0 & 0xff : c.immediate0};
        }
        value out = wait_path::join(a, b);
        out.deps |= carry_deps;
        if (!with_carry && a.what == kind::constant && b.what == kind::constant && bytes == 4)
            out = {kind::constant, wait_path::fold(group, a.n, b.n)};
        if (group != 7) {
            if (form < 2) write_rm(bytes, out);
            else p.write(form < 4 ? sub : 0, bytes, out);
        }
        p.alu_flags(group, bytes, a, b);
        if (with_carry) p.flag_deps |= carry_deps;
        return !moves_stack();
    }
    if (op >= 0x40 && op <= 0x4f) {
        const value v = p.read(op & 7, word);
        p.write(op & 7, word, wait_path::join(v, {}));
        const u64 deps = p.flag_deps;
        p.set_flags(wait_path::result | wait_path::overflow, deps | v.deps);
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
        const u32 condition = (op == 0x0f ? op2 : op) & 15;
        if (!p.needs(condition)) p.impure("flags-before");
        const u32 target = near_target(op != 0x0f);
        switch (p.decided(condition)) {
            case 0: return true;
            case 1: taken = target; return true;
            default: taken = target; forks = true; return true;
        }
    }
    switch (op) {
        case 0x68: case 0x6a:
            if (!c.osize32) return false;
            push({kind::constant, op == 0x68 ? c.immediate0 : static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0)))});
            return true;
        case 0x69: case 0x6b: {
            const value v = read_rm(word);
            p.write(sub, word, wait_path::join(v, {}));
            p.set_flags(wait_path::all_flags, v.deps);
            return !moves_stack();
        }
        case 0x80: case 0x81: case 0x83: {
            const value was = c.ea.is_reg && word == 4 && op != 0x80 && !p.computed[rm] ? p.r[rm] : value{};
            const u32 by = op == 0x81 ? c.immediate0 : op == 0x80 ? c.immediate0 & 0xff
                         : static_cast<u32>(static_cast<i32>(static_cast<i8>(c.immediate0)));
            if (was.what == kind::frame && (sub == 0 || sub == 5)) { // a stack or frame pointer moved
                p.write(rm, 4, {kind::frame, sub ? was.n - by : was.n + by});
                p.set_flags(wait_path::all_flags, 0);
                return !moves_stack();
            }
            const bool with_carry = sub == 2 || sub == 3;
            if (with_carry && !(p.flags & wait_path::carry)) p.impure("flags-before");
            const u64 carry_deps = with_carry ? p.flag_deps : 0;
            const value a = read_rm(width), b{kind::constant, by};
            value out = wait_path::join(a, b);
            out.deps |= carry_deps;
            if (!with_carry && a.what == kind::constant && width == 4) out = {kind::constant, wait_path::fold(sub, a.n, by)};
            if (sub != 7) write_rm(width, out);
            p.alu_flags(sub, width, a, b);
            if (with_carry) p.flag_deps |= carry_deps;
            return !moves_stack();
        }
        case 0x84: case 0x85: {
            const value a = read_rm(width), b = p.read(sub, width);
            p.alu_flags(4, width, a, b);
            return true;
        }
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
            place at;
            value address;
            if (!locate(at, 4, address)) p.write(sub, word, wait_path::join(address, {}));
            else if (at.base == wait_path::frame_base) p.write(sub, word, {kind::frame, static_cast<u32>(at.at)});
            else if (at.base == wait_path::fixed_base) p.write(sub, word, {kind::constant, static_cast<u32>(at.at)});
            else p.write(sub, word, {});
            return !moves_stack();
        }
        case 0x90: return true;
        case 0x98: p.write(0, word, wait_path::join(p.read(0, word == 4 ? 2 : 1), {})); return true;
        case 0x99: p.write(2, word, wait_path::join(p.read(0, word), {})); return true;
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
            if (c.seg_override >= 0) {
                if (op >= 0xa2) p.impure("store-address");
                else p.write(0, width, {});
                p.polls = true;
                return true;
            }
            const place at{wait_path::fixed_base, static_cast<u8>(width), static_cast<i32>(c.immediate0)};
            if (op < 0xa2) p.write(0, width, p.load(at));
            else p.store(at, p.read(0, width));
            return true;
        }
        case 0xa8: case 0xa9: {
            const value a = p.read(0, width);
            p.alu_flags(4, width, a, {kind::constant, c.immediate0});
            return true;
        }
        case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
            p.write(op & 7, 1, {});
            return true;
        case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
            p.write(op & 7, word, {kind::constant, c.immediate0});
            return !moves_stack();
        case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
            const bool by_cl = op >= 0xd2;
            if (op < 0xd0 && !(c.immediate0 & 31)) p.impure("shift-none");
            if ((sub == 2 || sub == 3) && !(p.flags & wait_path::carry)) p.impure("flags-before");
            const u64 carry_deps = sub == 2 || sub == 3 ? p.flag_deps : 0;
            value v = read_rm(width);
            if (by_cl) v = wait_path::join(v, p.read(1, 1));
            v = wait_path::join(v, {});
            v.deps |= carry_deps;
            write_rm(width, v);
            const u64 deps = p.flag_deps;
            if (by_cl) { // a count of 0 leaves the flags
                p.flags_named = p.flags_known = false;
                p.flag_deps = deps | v.deps;
            } else {
                p.set_flags(sub < 4 ? wait_path::carry | wait_path::overflow : wait_path::all_flags, v.deps);
                if (sub < 4) p.flag_deps |= deps; // rotates keep the others
            }
            return !moves_stack();
        }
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
            write_rm(width, {kind::constant, op == 0xc6 ? c.immediate0 & 0xff : c.immediate0});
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
            p.impure("counter");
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
                p.alu_flags(4, width, read_rm(width), {kind::constant, c.immediate0});
            } else if (sub < 4) {
                const value v = wait_path::join(read_rm(width), {});
                write_rm(width, v);
                if (sub == 3) p.set_flags(wait_path::all_flags, v.deps);
            } else {
                // MUL, IMUL, DIV, IDIV: worked out from their operands. A divide that did not fault on a lap does
                // not fault on the next with the same operands.
                value v = wait_path::join(read_rm(width), p.read(0, width));
                if (sub >= 6 && width > 1) v = wait_path::join(v, p.read(2, width));
                if (width == 1) p.write(0, 2, v);
                else {
                    p.write(0, width, v);
                    p.write(2, width, v);
                }
                p.set_flags(wait_path::all_flags, v.deps);
            }
            return !moves_stack();
        case 0xfe: case 0xff:
            if (sub < 2) {
                const value v = wait_path::join(read_rm(width), {});
                write_rm(width, v);
                const u64 deps = p.flag_deps;
                p.set_flags(wait_path::result | wait_path::overflow, deps | v.deps);
                return !moves_stack();
            }
            if (op == 0xff && sub == 6 && c.osize32) {
                push(read_rm(4));
                return true;
            }
            if (op == 0xff && (sub == 2 || sub == 4)) {
                u32 to = 0;
                if (!slot_target(to)) return false;
                if (sub == 2) {
                    ++p.calls;
                    push({kind::constant, next});
                }
                taken = to;
                return true;
            }
            return false;
        case 0x0f: {
            if (op2 >= 0x90 && op2 <= 0x9f) {
                if (!p.needs(op2 & 15)) p.impure("flags-before");
                write_rm(1, {kind::computed, 0, p.flag_deps});
                return true;
            }
            if (op2 >= 0x40 && op2 <= 0x4f) {
                if (!p.needs(op2 & 15)) p.impure("flags-before");
                value v = wait_path::join(read_rm(word), p.read(sub, word));
                v.deps |= p.flag_deps;
                p.write(sub, word, v);
                return !moves_stack();
            }
            if (op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf) {
                p.write(sub, word, wait_path::join(read_rm(op2 & 1 ? 2 : 1), {}));
                return !moves_stack();
            }
            if (op2 == 0xaf) {
                const value v = wait_path::join(read_rm(word), p.read(sub, word));
                p.write(sub, word, v);
                p.set_flags(wait_path::all_flags, v.deps);
                return !moves_stack();
            }
            if (op2 == 0xa4 || op2 == 0xa5 || op2 == 0xac || op2 == 0xad) { // SHLD, SHRD
                const bool by_cl = op2 & 1;
                if (!by_cl && !(c.immediate0 & 31)) p.impure("shift-none");
                value v = wait_path::join(read_rm(word), p.read(sub, word));
                if (by_cl) v = wait_path::join(v, p.read(1, 1));
                write_rm(word, v);
                const u64 deps = p.flag_deps;
                if (by_cl) {
                    p.flags_named = p.flags_known = false;
                    p.flag_deps = deps | v.deps;
                } else {
                    p.set_flags(wait_path::all_flags, v.deps);
                }
                return !moves_stack();
            }
            if (op2 == 0xba && sub == 4) {
                const value v = read_rm(word);
                const u64 deps = p.flag_deps;
                p.set_flags(wait_path::carry, deps | v.deps);
                return true;
            }
            // System calls, segment pushes and pops, and what raises an exception go elsewhere.
            if (op2 == 0x05 || op2 == 0x07 || op2 == 0x0b || op2 == 0x34 || op2 == 0x35 || op2 == 0xa0 || op2 == 0xa1 ||
                op2 == 0xa8 || op2 == 0xa9 || op2 == 0xaa || op2 == 0xb2 || op2 == 0xff || op2 == 0x01 || op2 == 0x22)
                return false;
            p.forget("instruction");
            return true;
        }
        case 0x86: case 0x87: case 0x9b: case 0x9e: case 0x9f: case 0xd6:
        case 0xd7: case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae:
        case 0xaf: case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: case 0xf8:
        case 0xf9: case 0xfa: case 0xfb: case 0xfc: case 0xfd: case 0x27: case 0x2f: case 0x37: case 0x3f: case 0x91:
        case 0x92: case 0x93: case 0x95: case 0x96: case 0x97: case 0xec: case 0xed: case 0xee: case 0xef: case 0xe4:
        case 0xe5: case 0xe6: case 0xe7:
            if (c.has_ea && c.ea.is_reg && (op == 0x86 || op == 0x87) && (rm == 4 || sub == 4)) return false;
            p.forget("instruction");
            return true;
        default: return false;
    }
}

// The instruction at `pc`, kept with the bytes it was read from; none where it cannot be read as it stands.
template<variants V>
const typename core<V>::decoded_region_instruction *core<V>::wait_instruction(u32 pc, wait_code &code) {
    if (const auto held = code.code.find(pc); held != code.code.end())
        return held->second.cell.length ? &held->second : nullptr;
    auto &made = code.code[pc];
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

// The cycles of the laps that wait, from `shape.head` around to the closing instruction, cheapest first; none, and then
// why in `reason`. `calls`: the calls on the cheapest. The first pass finds the laps that repeat themselves, the four
// cheapest (paths that differ on what the lap only reads, a flag, take different laps); the second follows every path
// of no more cycles than the dearest, so that no path round that does not repeat takes as many as one of them: a lap
// of one of their cycles is one of them.
template<variants V>
region::wait_costs core<V>::wait_call_cost(const wait_shape &shape, wait_code &code, u32 &calls, const char *&reason) {
    using kind = typename wait_path::kind;
    region::wait_costs costs{};
    u32 found = 0, left = 4096;
    calls = 0;
    reason = nullptr;
    const char *turned = nullptr; // why the laps the first pass found do not repeat
    const auto refuse = [&](const char *why) {
        reason = why;
        return region::wait_costs{};
    };
    const auto dearest = [&] { return found ? costs[found - 1] : 0u; };
    // A path round that does not repeat, or cannot be followed, of `cost` cycles (`at_least`: or more): no lap of it.
    const auto drop = [&](u32 cost, bool at_least, const char *why) {
        u32 kept = 0;
        for (u32 n = 0; n < found; ++n)
            if (at_least ? costs[n] < cost : costs[n] != cost) costs[kept++] = costs[n];
        if (kept != found) turned = why;
        for (u32 n = kept; n < found; ++n) costs[n] = 0;
        found = kept;
    };
    for (u32 pass = 0; pass < 2; ++pass) {
        std::vector<wait_path> paths(1);
        auto &first = paths[0];
        first.pc = shape.head;
        for (u32 n = 0; n < 8; ++n) first.r[n] = {n == 4 ? kind::frame : kind::head, n == 4 ? 0 : n};
        // B: the call that closes the lap has just pushed its return.
        if (shape.call_closes) first.slots.push_back({{wait_path::frame_base, 4, 0}, {kind::constant, shape.back}});
        while (!paths.empty()) {
            wait_path p = std::move(paths.back());
            paths.pop_back();
            for (;;) {
                if (!pass && !p.pure && !turned) turned = p.why;
                if (pass ? p.cost > dearest() : !p.pure || p.steps > 128) break;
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
                if (!follow_wait_instruction(i->cell, p, taken, forks, code)) {
                    if (pass && p.cost <= dearest()) drop(p.cost, true, "unfollowable");
                    break;
                }
                const u8 op = i->cell.opcode;
                if (at == shape.closing && taken == shape.head) {
                    const char *why = p.loose ? "loose" : p.settles();
                    if (!pass) {
                        if (!why && p.cost && std::find(costs.begin(), costs.begin() + found, p.cost) == costs.begin() + found) {
                            // The four cheapest, in order.
                            u32 n = found < costs.size() ? found++ : static_cast<u32>(costs.size());
                            for (; n && costs[n - 1] > p.cost; --n)
                                if (n < costs.size()) costs[n] = costs[n - 1];
                            if (n < costs.size()) {
                                costs[n] = p.cost;
                                if (!n) calls = p.calls;
                            }
                        }
                        if (why && !turned) turned = why;
                        break;
                    }
                    if (p.cost <= dearest() && why) drop(p.cost, p.loose, why);
                    if (!forks) break;
                    forks = false;
                    taken = at + i->cell.length; // the way out of the loop
                } else if (forks) {
                    paths.push_back(p);
                    paths.back().decide((op == 0x0f ? i->cell.opcode2 : op) & 15, true);
                    paths.back().pc = taken;
                    p.decide((op == 0x0f ? i->cell.opcode2 : op) & 15, false);
                    taken = at + i->cell.length;
                }
                // A way back to where the path was in the same state goes round for ever on unchanged memory: the
                // first pass, which looks for the cheapest lap, need not go round again. The second goes on until
                // its cycles pass the lap's.
                if (!pass && taken <= at) {
                    p.pc = taken;
                    const u64 state = p.state();
                    if (std::find(p.seen.begin(), p.seen.end(), state) != p.seen.end()) break;
                    p.seen.push_back(state);
                    continue;
                }
                p.pc = taken;
            }
        }
        if (!found) return refuse(turned ? turned : "no-lap");
    }
    return costs;
}

// The unit's edges that close such a loop, of either shape.
template<variants V>
void core<V>::note_wait_calls(decoded_region &region, bool para) {
    if (!wait_loops_idle || region.graph.entry_failure != region::stop::none || region.graph.blocks.empty()) return;
    const u32 entry = region.graph.blocks.front().pc;
    const char *tier = para ? "para" : "cfg";
    const auto keep = [&](const wait_code &code) {
        for (const auto &[at, made] : code.code)
            for (u32 n = 0; n < made.cell.length; ++n)
                region.wait_bytes.push_back({at + n, made.physical_bytes[n], made.code_bytes[n]});
        for (const auto &[at, byte] : code.data) region.wait_bytes.push_back({at, byte.first, byte.second});
    };
    for (auto &block : region.graph.blocks) {
        const auto &last = region.graph.nodes[block.nodes.back()].insn;
        // B: the block's call returns to code that comes back to the unit's start.
        if (last.kind == region::flow::exit && block.successors.empty()) {
            wait_code code;
            const auto *call = wait_instruction(last.pc, code);
            if (!call || call->cell.opcode != 0xe8 || !call->cell.osize32) continue;
            const u32 back = last.pc + call->cell.length, head = back + call->cell.immediate0;
            // The return comes back to the unit's start through a few plain instructions and jumps.
            u32 pc = back;
            for (u32 n = 0; n < 16 && pc != entry; ++n) {
                const auto *next = wait_instruction(pc, code);
                if (!next || !next->cell.osize32) break;
                const u8 op = next->cell.opcode;
                if (op == 0xe9 || op == 0xeb)
                    pc += next->cell.length + (op == 0xeb ? static_cast<u32>(static_cast<i32>(static_cast<i8>(next->cell.immediate0)))
                                                          : next->cell.immediate0);
                else if (decoded_cell_ends_block(next->cell, false) || (op >= 0x70 && op <= 0x7f) || op == 0x0f) break;
                else pc += next->cell.length;
            }
            if (pc != entry) continue;
            u32 calls = 0;
            const char *reason = nullptr;
            const region::wait_costs cost = wait_call_cost({head, last.pc, entry, back, true}, code, calls, reason);
            region::note_wait_site("call", head, last.pc, cost[0], calls, tier, cost[0] ? nullptr : reason, &cost);
            if (!cost[0]) continue;
            block.wait_cost = cost;
            block.wait_mark = last.pc + 1; // inside the call, which no block's start is
            keep(code);
            continue;
        }
        // A: the jump that closes it goes back to a head before the unit.
        const bool conditional = block.successors.size() == 2 && last.kind == region::flow::conditional;
        const bool jump = block.successors.size() == 1 && last.kind == region::flow::jump;
        if (!conditional && !jump) continue;
        auto &edge = block.successors[conditional ? 1 : 0];
        const u32 head = edge.pc;
        if (edge.block != region::no_index || last.target != head || head >= entry || entry - head > 64) continue;
        wait_code code;
        // The code from the head comes to the unit through a call, the last instruction before it.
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
        const region::wait_costs cost = wait_call_cost({head, last.pc, entry, entry, false}, code, calls, reason);
        region::note_wait_site("call", head, last.pc, cost[0], calls, tier, cost[0] ? nullptr : reason, &cost);
        if (!cost[0]) continue;
        edge.wait_cost = cost;
        edge.wait_mark = last.pc + 1;
        keep(code);
    }
}
