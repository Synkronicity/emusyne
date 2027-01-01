    // ---- The trace ----
    // The trace's code once: its segments, each a run of instructions to a branch it follows.
    result body() {
        n = 0;
        segs.clear();
        now = 0;
        for (u32 i = 0; i < t.segments.size(); ++i) {
            const trace_segment &ts = t.segments[i];
            seg = i;
            has_follow = i + 1 < t.segments.size();
            follow_ea = has_follow ? t.segments[i + 1].ea : 0;
            loop_back = t.loops && !has_follow;
            cia = ts.ea;
            segs.push_back({ts.ea, ts.physical, 0});
            locked = vlocked = 0;
            if (i > 0) {
                if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(ts.ea));
                if ((ts.ea >> 12) != (t.segments[i - 1].ea >> 12) && !t.mappings_followed) {
                    // Into another page: on only where this context's slot there holds the code the trace was built from.
                    const u64 tag = code_tag(ts.physical, sf);
                    a.mov_imm(RAX, ts.ea & 0xffffffffull);
                    a.mov(true, RAX, at(AP, RAX, 1, 0));
                    if (fits32(static_cast<i64>(tag))) a.alui(CMP, true, at(RAX, 0), static_cast<i32>(tag));
                    else a.mov_imm(RCX, tag), a.op(0, 0, 0x39, true, RCX, at(RAX, 0));
                    a.jcc(CC_NE, later([this, ea = ts.ea] { exit_to(ea); }).from);
                }
                if (!free) charge(i, ts.ea);
                else count_block(i);
            }
            for (u32 k = 0; k < ts.words.size(); ++k) {
                const bool io = k < ts.io.size() && ts.io[k];
                cur_spec = io && k < ts.specs.size() ? ts.specs[k] : io_spec{};
                locked = vlocked = 0;
                if (unit_guards) unit_guard(ts.words[k], k);
                const result r = io ? device(ts.words[k], k) : emit(ts.words[k], k);
                if (r == result::end_before) {
                    ended_at = ts.words[k];
                    if (n) exit_to(cia);
                    return r;
                }
                ++n, ++segs[i].n, ++now;
                if (r == result::end_after || r == result::back) return r;
                cia = next_address();
                if (r == result::follow) break;
            }
        }
        // The last segment ran to its end: on, through the aperture, to the block after it.
        ended_at = 0;
        exit_to(cia);
        return result::end_before;
    }
    // Which unit an instruction needs, by its name, worked out once for each.
    enum : u8 { UNIT_VEC = 1, UNIT_FP = 2, UNIT_MOVES = 4, UNIT_KNOWN = 0x80 }; // MOVES: VMX's that round nothing
    static u8 unit_kind(const op_entry &e) {
        static std::array<std::atomic<u8>, static_cast<size_t>(op_id::count)> kinds{};
        auto &at = kinds[static_cast<size_t>(e.id)];
        if (const u8 k = at.load(std::memory_order_relaxed)) return k;
        const std::string_view name = e.name;
        const auto is = [&](std::initializer_list<std::string_view> starts) {
            return std::any_of(starts.begin(), starts.end(), [&](std::string_view s) { return name.starts_with(s); });
        };
        const u32 primary = e.match >> 26;
        const bool vec = primary == 4 || primary == 5 || primary == 6 || (primary == 31 && is({"lv", "stv"})), fp = primary == 59 || primary == 63 || is({"lf", "stf"});
        const bool moves = vec && is({"lv", "stv", "mfvscr", "mtvscr", "vor", "vand", "vxor", "vnor", "vsel", "vperm", "vsldoi", "vsplt", "vmrg"});
        const u8 k = UNIT_KNOWN | (vec ? UNIT_VEC : 0) | (fp ? UNIT_FP : 0) | (moves ? UNIT_MOVES : 0);
        at.store(k, std::memory_order_relaxed);
        return k;
    }
    // Before the trace's first instruction of the FPU's or VMX's: a store to its guard's page, which faults with the unit off
    // (or FPSCR[NI], VSCR[NJ] not as native code has them); the fault puts the registers back and takes the interrupt there.
    void unit_guard(u32 op, u32 index) {
        const op_entry *e = decode(op);
        if (!e || !e->name) return;
        const u8 kind = unit_kind(*e);
        const bool vec = kind & UNIT_VEC, fp = kind & UNIT_FP, moves = kind & UNIT_MOVES;
        if ((!vec && !fp) || (fp && fp_on) || (vec && vec_on) || (moves && vec_moves)) return;
        (fp ? fp_on : moves ? vec_moves : vec_on) = true;
        note_site(index);
        a.put8(0x49), a.put8(0xc7), a.put8(0x86), a.put32(4096u * (1 + (vec ? G_VEC : G_FP)) + (moves ? MOVE_GUARD : UNIT_GUARD)), a.put32(0);
    }
    // Free running, a segment's instructions into the thread's count, where they are counted (block_count).
    void count_block(u32 index) {
        if (block_count && index < counts.size()) a.alui(SUB, true, at(RS, L.rs_count), static_cast<i32>(counts[index]));
    }
    // A segment's charge on the fixed clock; out at its start where the budget is spent.
    void charge(u32 index, u64 ea) {
        const i32 cost = index < counts.size() ? static_cast<i32>(counts[index]) : 0;
        a.alui(SUB, true, BUD, cost);
        a.jcc(CC_S, later([this, cost, ea] {
                        a.alui(ADD, true, BUD, cost);
                        write_back();
                        leave_with(L.exit_budget, ea);
                    }).from);
    }

    // The state the repeating round starts from: what the first round left, less what does not hold each round, the keys
    // the loop uses most in registers.
    //
    // A region's block `at`: for a place in a loop the keys that loop uses most; for one only passed those of them in registers
    // as the first way comes, the others brought there where they are used.
    void make_head(join &j, u32 at = NO_BLOCK) {
        s.calls_n = 0; // (each round's own: a note is not made as the loop goes round)
        state &head = j.st;
        head = s;
        if (weaken_all) j.known_off = j.upper_off = j.dirty_on = ~0ull, j.cr_off = 0x1ff, j.vdirty_on[0] = j.vdirty_on[1] = j.vdirty_on[2] = ~0ull;
        const auto &[known_off, upper_off, dirty_on, vdirty_on, cr_off] = std::tie(j.known_off, j.upper_off, j.dirty_on, j.vdirty_on, j.cr_off);
        const bool passed = at != NO_BLOCK && !(t.flow[at].head && have_uses);
        if (at != NO_BLOCK) weigh(at);
        const auto weight = [&](u32 k) { return at != NO_BLOCK ? w.weights[k] : use_count(k); };
        head.known &= ~known_off;
        head.upper_zero &= ~upper_off;
        for (u32 f = 0; f < 9; ++f)
            if (cr_off >> f & 1) head.cr[f] = {};
        const auto most_used = [&](u32 first, u32 count, u32 limit, auto &&skip) {
            std::vector<u32> keys;
            for (u32 k = 0; k < count; ++k)
                if (weight(first + k) && !skip(k)) keys.push_back(k);
            std::stable_sort(keys.begin(), keys.end(), [&](u32 x, u32 y) { return weight(first + x) > weight(first + y); });
            if (keys.size() > limit) keys.resize(limit);
            return keys;
        };
        const u16 pool = gpr_pool();
        const auto keys = most_used(0, KEYS, static_cast<u32>(std::popcount(pool)) - (passed ? 1 : 2),
                                    [&](u32 k) { return is_in(head.known, k) || (passed && s.host[k] == NOREG); });
        std::memset(head.host, NOREG, sizeof head.host), std::memset(head.key_of, NOREG, sizeof head.key_of);
        u16 taken = 0;
        for (u32 k : keys)
            if (s.host[k] != NOREG) taken |= 1u << s.host[k];
        u64 held = 0;
        for (u32 k : keys) {
            u8 r = s.host[k];
            if (r == NOREG) {
                r = static_cast<u8>(std::countr_zero(static_cast<u32>(pool & ~taken)));
                taken |= 1u << r;
            }
            head.host[k] = r, head.key_of[r] = static_cast<u8>(k);
            held |= bit(k);
        }
        head.dirty = (s.dirty | dirty_on) & (head.known | held);
        const auto vkeys = most_used(KEYS, VKEYS, passed ? 11 : 9, [&](u32 k) { return passed && s.vhost[k] == NOREG; });
        std::memset(head.vhost, NOREG, sizeof head.vhost), std::memset(head.vkey_of, NOREG, sizeof head.vkey_of);
        head.vdirty[0] = head.vdirty[1] = head.vdirty[2] = 0;
        u16 vtaken = 0;
        for (u32 k : vkeys)
            if (s.vhost[k] != NOREG) vtaken |= 1u << s.vhost[k];
        for (u32 k : vkeys) {
            u8 x = s.vhost[k];
            if (x == NOREG) {
                x = static_cast<u8>(std::countr_zero(static_cast<u32>(xmm_pool() & ~vtaken)));
                vtaken |= 1u << x;
            }
            head.vhost[k] = x, head.vkey_of[x] = static_cast<u8>(k);
            head.vset_dirty(k, s.vis_dirty(k) || (vdirty_on[k / 64] >> (k % 64) & 1));
        }
    }
    static bool is_in(u64 set, u32 k) { return set >> k & 1; }

    // The state here made the head's; false (and what to give up noted) where it cannot be.
    bool reach_head(join &j) {
        const state &head = j.st;
        const auto &[known_off, upper_off, dirty_on, vdirty_on, cr_off] = std::tie(j.known_off, j.upper_off, j.dirty_on, j.vdirty_on, j.cr_off);
        bool off = false;
        for (u32 k = 0; k < KEYS; ++k) {
            if (is_in(head.known, k) && !(is_known(k) && s.value[k] == head.value[k])) known_off |= bit(k), off = true;
            if (is_in(head.known, k) && is_in(s.dirty, k) && !is_in(head.dirty, k)) dirty_on |= bit(k), off = true;
            if (is_in(head.upper_zero, k) && !upper(k)) upper_off |= bit(k), off = true;
            if (head.host[k] != NOREG && is_in(s.dirty, k) && !is_in(head.dirty, k)) dirty_on |= bit(k), off = true;
        }
        for (u32 f = 0; f < 9; ++f)
            if (head.cr[f].kind != field::MEM && !(head.cr[f] == s.cr[f])) cr_off |= 1u << f, off = true;
        for (u32 k = 0; k < VKEYS; ++k)
            if (head.vhost[k] != NOREG && s.vis_dirty(k) && !head.vis_dirty(k)) vdirty_on[k / 64] |= bit(k % 64), off = true;
        again |= off;
        if (off) return false;

        u32 pending = 0;
        for (u32 f = 0; f < 9; ++f)
            if (head.cr[f].kind == field::MEM && s.cr[f].kind != field::MEM) pending |= 1u << f;
        if (pending) settle(pending);
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            if (head.host[k] != NOREG || is_in(head.known, k)) continue;
            if (is_known(k)) store_known(k, s.value[k]);
            else store_key(k, s.host[k]);
            unbind_key(k);
            s.dirty &= ~bit(k);
        }
        for (u8 r = 4; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k) && head.vhost[k] == NOREG) vstore_key(k, r), s.vset_dirty(k, false);
        move_all(head.key_of, s.host, RAX, [&](u8 d, u8 x) { a.mov(true, d, x); },
                 [&](u32 k, u8 d) {
                     if (is_known(k)) a.mov_imm(d, s.value[k]);
                     else load_key(k, d);
                 });
        move_all(head.vkey_of, s.vhost, 0, [&](u8 d, u8 x) { a.vcopy(d, x); }, [&](u32 k, u8 d) { vload_key(k, d); });
        if (head.vmx_mode) vector_mode();
        else scalar_mode();
        // (One of a region's ways may never have needed the host's MXCSR kept, as another has.)
        if (head.mxcsr_saved && !s.mxcsr_saved) a.vstmxcsr(slot(MXCSR_SLOT));
        s = head;
        return true;
    }
    // Each key where the head has it, from the register it is in now, or loaded.
    template<class Move, class Load> void move_all(const u8 (&to)[16], const u8 *from, u8 scratch, Move &&move, Load &&load) {
        u8 source[16];
        for (u8 d = 0; d < 16; ++d) {
            source[d] = to[d] == NOREG ? NOREG : from[to[d]];
            if (source[d] == d) source[d] = NOREG;
        }
        const auto is_source = [&](u8 r) {
            for (u8 x : source)
                if (x == r) return true;
            return false;
        };
        for (;;) {
            bool any = false, moved = false;
            u8 waiting = NOREG;
            for (u8 d = 0; d < 16; ++d) {
                if (source[d] == NOREG) continue;
                any = true;
                if (is_source(d)) {
                    waiting = d;
                    continue;
                }
                move(d, source[d]);
                source[d] = NOREG;
                moved = true;
            }
            if (!any) break;
            if (moved) continue;
            // A cycle: one of its registers' values aside.
            move(scratch, waiting);
            for (u8 &x : source)
                if (x == waiting) x = scratch;
        }
        for (u8 d = 0; d < 16; ++d)
            if (to[d] != NOREG && from[to[d]] == NOREG) load(to[d], d);
    }

    // Round to the head again: free running the guard's store (its page's address plus core::leave_ask, 8 bytes in), on
    // the fixed clock the head's charge.
    void go_round() {
        if (free && waits) hand_over(trace_start);
        if (!reach_head(w.loop)) return;
        if (free) {
            a.mov(true, RAX, at(CPU, L.leave));
            note_site(0);
            a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page + 8)), RAX);
        }
        a.jmp(head_at);
    }
    // ---- Regions (trace::flow) ----
    static constexpr u32 NO_BLOCK = ~0u;
    // The units' guards stored on the way here, as a word (join::units).
    u8 units_on() const { return static_cast<u8>(fp_on | vec_on << 1 | vec_moves << 2); }
    void set_units(u8 u) { fp_on = u & 1, vec_on = u >> 1 & 1, vec_moves = u >> 2 & 1; }
    // Whether more than one way comes to a block: its state is then the same by each.
    bool met(u32 block) const { return ways[block] > 1; }
    // How much each key is used from a block on (w.weights): in its innermost loop, the deeper the more; past that, a little.
    void weigh(u32 at) {
        w.weights.assign(KEYS + VKEYS, 0);
        if (!have_uses) {
            for (u32 k = 0; k < KEYS; ++k) w.weights[k] = s.host[k] != NOREG;
            for (u32 k = 0; k < VKEYS; ++k) w.weights[KEYS + k] = s.vhost[k] != NOREG;
            return;
        }
        const u32 count = static_cast<u32>(t.flow.size()), depth = t.flow[at].depth;
        u32 first = at, last = at + 1;
        if (depth)
            while (first && !(t.flow[first].head && t.flow[first].depth == depth) && t.flow[first - 1].depth >= depth) --first;
        while (last < count && t.flow[last].depth >= depth) ++last;
        const u32 from = starts[first], to = last < count ? starts[last] : length;
        for (u32 k = 0; k < KEYS + VKEYS; ++k) {
            if (k < KEYS && !is_in(t.flow[at].live, k)) continue;
            for (u32 i = w.from[k]; i < w.from[k + 1]; ++i) {
                const u32 use = w.at[i];
                if (use >= from && use < w.depths.size()) w.weights[k] += use < to ? 16u << 2 * std::min<u32>(w.depths[use] - depth, 3) : 1;
            }
        }
    }
    // Whether the state here is a place's as it is: nothing to move, store or load on the way.
    bool stands(const join &j) const {
        const state &h = j.st;
        if (s.dirty & ~h.dirty || s.vmx_mode != h.vmx_mode || (h.mxcsr_saved && !s.mxcsr_saved) || h.known & ~s.known || h.upper_zero & ~s.upper_zero || j.units & ~units_on()) return false;
        for (u32 k = 0; k < KEYS; ++k) {
            if (h.host[k] != NOREG && s.host[k] != h.host[k]) return false;
            if (is_in(h.known, k) && s.value[k] != h.value[k]) return false;
            if (is_in(s.dirty, k) && h.host[k] == NOREG && !is_in(h.known, k)) return false;
        }
        for (u32 f = 0; f < 9; ++f)
            if (!(s.cr[f] == h.cr[f])) return false;
        for (u32 k = 0; k < VKEYS; ++k)
            if (s.vis_dirty(k) ? !h.vis_dirty(k) || h.vhost[k] != s.vhost[k] : h.vhost[k] != NOREG && h.vhost[k] != s.vhost[k]) return false;
        return true;
    }
    // Whether the way back to a block from here is round a loop that only waits: its blocks, laid out together, a trace of their own.
    bool round_waits(u32 block) const {
        trace round;
        round.loops = true;
        round.segments.assign(t.segments.begin() + block, t.segments.begin() + seg + 1);
        return trace_waits_only(round);
    }
    void make_place(u32 block) {
        join &j = joins[block];
        make_head(j, block);
        j.units = units_on() & ~j.units_off, j.made = true;
    }
    // The state here made that of a place ways meet at; back to one laid out already, by the guard a loop's round has.
    void arrive(u32 block, bool back) {
        join &j = joins[block];
        locked = vlocked = 0;
        if (back && free && round_waits(block)) hand_over(t.segments[block].ea);
        if (!j.made) make_place(block);
        if (const u8 missing = j.units & ~units_on()) j.units_off |= missing, again = true;
        if (!reach_head(j)) s = j.st; // (not to be: on, to find what else does not hold)
        set_units(j.units);
        if (!back || !free) return; // (on the fixed clock each block's charge lets the thread out)
        a.mov(true, RAX, at(CPU, L.leave));
        const u32 here = std::exchange(seg, block);
        note_site(0);
        seg = here;
        a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page + 8)), RAX);
    }
    // The state here is a block's that nothing else comes to.
    void hand_on(u32 block, const state &st) {
        join &j = joins[block];
        j.st = st, j.units = units_on(), j.made = true;
    }
    // A way back to a block that was not laid out (the ways there before it ended early): out of the region.
    i32 there(i32 to) { return to >= 0 && to <= static_cast<i32>(seg) && !joins[static_cast<size_t>(to)].laid ? -1 : to; }
    // On from here, to a block or out to `ea`.
    void go_on(i32 to, u64 ea) {
        falls = false;
        to = there(to);
        if (to < 0) return exit_to(ea);
        const u32 block = static_cast<u32>(to);
        if (block == seg + 1) return falls = true, void();
        if (met(block)) arrive(block, block <= seg);
        else hand_on(block, s);
        a.jmp(joins[block].at);
    }
    // One pass over a region.
    result region_body() {
        n = 0, now = 0;
        segs.clear();
        for (size_t i = 0; i < joins.size(); ++i) joins[i].made = joins[i].laid = false, joins[i].at.reset();
        has_follow = loop_back = false;
        falls = true;
        if (!have_uses) starts.clear(), w.depths.clear();
        for (u32 i = 0; i < t.segments.size(); ++i) {
            const trace_segment &ts = t.segments[i];
            seg = i, cia = ts.ea;
            segs.push_back({ts.ea, ts.physical, 0});
            if (!have_uses) starts.push_back(now);
            join &j = joins[i];
            if (falls && met(i)) arrive(i, false);
            else if (!falls) {
                if (!j.made && !(i && t.flow[i].entry)) continue; // (nothing comes to it: what did ended before)
                if (!j.made) s = {}, set_units(0), make_place(i); // (a call's return alone)
                s = j.st, set_units(j.units);
            }
            if (met(i) || !falls) a.bind(j.at);
            falls = false, j.laid = true;
            locked = vlocked = 0;
            if (!free) charge(i, ts.ea);
            else count_block(i);
            if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(ts.ea));
            if (!i && final && exit_census()) {
                a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, trace_start, exit_counts::ENTRIES)));
                a.alui(ADD, true, at(RAX, 0), 1);
            }
            result r = result::done;
            for (u32 k = 0; k < ts.words.size(); ++k) {
                const bool io = k < ts.io.size() && ts.io[k];
                cur_spec = io && k < ts.specs.size() ? ts.specs[k] : io_spec{};
                locked = vlocked = 0;
                if (unit_guards) unit_guard(ts.words[k], k);
                r = io ? device(ts.words[k], k) : emit(ts.words[k], k);
                if (r == result::end_before) {
                    if (!ended_at) ended_at = ts.words[k];
                    if (n) exit_to(cia);
                    break;
                }
                ++n, ++segs[i].n, ++now;
                if (!have_uses) w.depths.push_back(t.flow[i].depth);
                if (r == result::end_after) break;
                cia = next_address();
            }
            if (!n) return result::end_before;
            if (r == result::done) go_on(t.flow[i].next, cia);
        }
        return result::end_after;
    }

    bool waits{};
    std::vector<u32> handled; // the instructions left to the interpreter's handlers (for the report)

    void begin_round() {
        if (final && exit_census()) {
            a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, trace_start, exit_counts::ENTRIES)));
            a.alui(ADD, true, at(RAX, 0), 1);
        }
        if (!free) charge(0, trace_start);
        else count_block(0);
        if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(trace_start));
    }

    // The MIR tier's bytes (link() enters past either part): the budget's load, the guard's store.
    u8 guard_bytes{};
    void prologue() {
        if (!free) a.put8(0x49), a.put8(0x8b), a.put8(0x9e), a.put32(L.rs_budget);
        if (guarded && free) {
            // (By a SIB byte it needs not: 8 bytes, as a first compile's first instruction is to be, lead_on.)
            a.put8(0x49), a.put8(0x8b), a.put8(0x84), a.put8(0x25), a.put32(L.leave - static_cast<u32>(ci::CPU_BIAS));
            a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page)), RAX);
            guard_bytes = page ? 16 : 12;
        } else if (guarded) a.put8(0x49), a.put8(0xc7), a.put8(0x86), a.put32(4096u * (1 + page)), a.put32(0);
    }
    // A region's ways in where its calls return, after all else, each behind room for a header (put_before_code).
    void make_ways_in() {
        ways_in.clear();
        for (u32 i = 1; i < t.flow.size(); ++i) {
            // (One that ended before its first instruction goes to its own address: round to itself for ever, were its way in there.)
            if (!t.flow[i].entry || !joins[i].laid || !segs[i].n) continue;
            a.nops((0u - a.pos()) & 15);
            for (u32 k = 0; k < BEFORE_CODE / 4; ++k) a.put32(0);
            ways_in.push_back({i, a.pos()});
            prologue();
            if (!segment) a.mov(true, WIN, at(RS, L.rs_window));
            s = {}, set_units(0), seg = i, cia = t.segments[i].ea;
            arrive(i, false);
            a.jmp(joins[i].at);
        }
    }

    // One pass over the whole block.
    result run() {
        a.reset(!final);
        s = {};
        colds.clear(), labels.clear(), kept.clear(), sites.clear(), links.clear(), handled.clear();
        head_at = {};
        again = false;
        uses_fp = uses_vec = fp_on = vec_on = vec_moves = false;
        seg = 0;
        trace_start = t.segments[0].ea;
        prologue();
        if (t.first) {
            a.nops((0u - a.pos()) & 7);                                          // (the next instruction on 8 bytes: lead_on)
            a.put8(0x48), a.put8(0xb8), a.put64(reinterpret_cast<u64>(t.first)); // rax, whatever the address 10 bytes
            a.alui(SUB, false, at(RAX), 1);
            w.spent.reset();
            a.jcc(CC_S, w.spent);
        }
        if (!segment) a.mov(true, WIN, at(RS, L.rs_window)); // (r12 arrives holding the CI's cells)
        round = 0;
        if (t.loops && !peel) w.loop.st = s, a.bind(head_at);
        if (!region) begin_round();
        result r = region ? region_body() : body();
        if (r == result::back) {
            if (!have_uses) went_back = true;
            if (peel) {
                make_head(w.loop);
                if (!reach_head(w.loop)) return r;
                a.bind(head_at);
                round = 1;
                begin_round();
                r = body();
            }
            go_round();
            if (again) return r;
        }
        if (!final) return r;
        if (t.first) a.bind(w.spent), leave_with(t.first_exit, trace_start);
        for (size_t i = 0; i < colds.size(); ++i) {
            cold &c = colds[i];
            s = c.st, seg = c.seg, now = c.now, cia = c.cia;
            locked = vlocked = 0;
            a.bind(c.from);
            c.f();
        }
        if (region) make_ways_in();
        a.finish();
        return r;
    }

    static bool skipped(std::string_view name, u64 at) {
        // XBOX360_JIT_X64_SKIP=name,name...: those instructions left to the MIR tier (bisecting); with
        // XBOX360_JIT_X64_SKIP_AT=lo-hi (hex) only the ones at those addresses, each printed.
        static const std::string list = [] {
            const char *v = test_env("XBOX360_JIT_X64_SKIP");
            return v ? "," + std::string(v) + "," : std::string();
        }();
        if (list.empty() || list.find("," + std::string(name) + ",") == std::string::npos) return false;
        static const std::pair<u64, u64> range = [] {
            const char *v = test_env("XBOX360_JIT_X64_SKIP_AT");
            char *end = nullptr;
            const u64 lo = v ? std::strtoull(v, &end, 16) : 0;
            return std::pair<u64, u64>{lo, v && *end == '-' ? std::strtoull(end + 1, nullptr, 16) : 0};
        }();
        if (!range.second) return true;
        const bool in = (at & 0xffffffffull) >= range.first && (at & 0xffffffffull) < range.second;
        std::fprintf(stderr, "[ppc-x64-skip] %08llx %s\n", static_cast<unsigned long long>(at & 0xffffffffull), in ? "skipped" : "here");
        return in;
    }
