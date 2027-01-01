// A hot block's compile queued: its inputs copied, so the job shares no lifetime with the block.
std::vector<u64> engine::static_exits(const jit::trace &t, bool sf) {
    const auto wrap = [&](u64 v) { return sf ? v : (v & 0xffffffffull); };
    std::vector<u64> exits;
    for (size_t s = 0; s < t.segments.size(); ++s) {
        const jit::trace_segment &ts = t.segments[s];
        if (ts.words.empty()) continue;
        const u32 word = ts.words.back();
        const u64 cia = wrap(ts.ea + 4ull * (ts.words.size() - 1));
        const u64 follow = s + 1 < t.segments.size() ? t.segments[s + 1].ea : ~0ull;
        const u32 primary = word >> 26;
        const bool aa = word & 2;
        if (primary == 18) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((word & 0x03fffffc) << 6) >> 6));
            exits.push_back(wrap(aa ? li : cia + li));
        } else if (primary == 16 && !(word & 1)) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(word & 0xfffc)));
            exits.push_back(wrap(aa ? bd : cia + bd));
            exits.push_back(wrap(cia + 4));
        } else if (primary == 19 && !(word & 1) && (((word >> 1) & 0x3ff) == 16 || ((word >> 1) & 0x3ff) == 528) &&
                   (((word >> 21) & 31) & 0x14) != 0x14) {
            // A conditional bclr or bcctr (beqlr): its fall-through.
            exits.push_back(wrap(cia + 4));
        }
        std::erase(exits, follow);
    }
    std::erase(exits, t.segments.front().ea);
    std::sort(exits.begin(), exits.end());
    exits.erase(std::unique(exits.begin(), exits.end()), exits.end());
    return exits;
}

// A hot block's trace: from its start, the branches followed as X360_PPC_JIT_DESIGN.md
// ("Traces") gives: b to its target; bl to its target, its return address pushed; an
// unconditional blr to the address last pushed; a conditional branch forward on its fall-through
// (predicted not taken); a branch back to the start closes a loop. Anything else ends the trace
// with the branch compiled as a block's. A page's end without a branch goes on to the next page.
// Device instructions end it before them. At most 24 segments and 384 instructions.
// It also ends, by a link, where a trace starts already: followed through those, each instruction of Far Cry 3's first minutes
// stood in 4.0 traces, now in 1.8 (82 MB of code, 35 now, and a quarter less time to make it), and a host is short of code in its
// caches before it is short of jumps (a Zen 2 core there: 45 misses of the second-level cache for code in 1000 instructions;
// the jumps between blocks rose by half). XBOX360_JIT_THROUGH=1 (a test switch): through them, as before.
jit::trace engine::build_trace(core &c, const block &b) {
    jit::trace t;
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return t;
    t.keyed = b.keyed;
    const u64 start = b.ea;
    const auto wrap = [&](u64 v) { return b.sf ? v : (v & 0xffffffffull); };
    std::vector<u64> returns;
    // Whether the trace holds the instruction at `at` already (its segments are runs of them).
    const auto seen = [&](u64 at) {
        return std::ranges::any_of(t.segments, [&](const jit::trace_segment &g) { return at - g.ea < 4 * g.words.size() && !((at - g.ea) & 3); });
    };
    // How hot the block at an address is: -1 no code there, 0 no block, else its entries (a block
    // with native code, or queued for it, the hottest).
    const auto heat = [&](u64 addr) -> int {
        u32 at_physical{};
        if (!m.code_page(m.opaque, c, addr, at_physical)) return -1;
        const u64 key = (static_cast<u64>(static_cast<u32>(addr)) << 32) | at_physical | (b.sf ? 1ull << 31 : 0);
        const auto it = blocks.find(key);
        if (it == blocks.end()) return 0;
        const block &x = *it->second;
        if (x.native && x.native->first) return x.wanted ? first_runs + 2 : std::clamp(first_runs - x.runs, 0, first_runs) + 1;
        if (first_runs && x.native) return first_runs + 2;
        return x.native || x.native_tried ? static_cast<int>(HOT) + 2 : static_cast<int>(x.cells[0].p.entry.unused) + 1;
    };
    // Whether a trace starts at an address already, and the code there is more than a few instructions up to a branch taken
    // always: that much is sooner run here than jumped to.
    static const bool through = test_env("XBOX360_JIT_THROUGH") != nullptr;
    // So is a small function where its return is one the trace expects (`comes_back`): out and back are two jumps, the second by a
    // register. XBOX360_JIT_SMALL=n (a test switch): how small, in instructions.
    static const u32 small = test_env("XBOX360_JIT_SMALL") ? static_cast<u32>(std::strtoul(test_env("XBOX360_JIT_SMALL"), nullptr, 0)) : 16;
    const auto starts_one = [&](u64 addr, bool comes_back = false) {
        constexpr u32 FEW = 8;
        u32 at{};
        if (through || !m.code_page(m.opaque, c, addr, at)) return false;
        const auto it = blocks.find((static_cast<u64>(static_cast<u32>(addr)) << 32) | at | (b.sf ? 1ull << 31 : 0));
        if (it == blocks.end() || !it->second->native || it->second->native->first) return false;
        if (const jit::native_block &there = *it->second->native; comes_back && there.n <= small && !there.segments.empty()) {
            const auto &last = there.segments.back();
            if (last.n && load_be32(ram + last.physical + 4 * (last.n - 1)) == 0x4e800020u) return false; // (blr)
        }
        for (const u32 page = at >> 12, end = at + 4 * FEW; at < end && at >> 12 == page; at += 4) {
            const u32 word = load_be32(ram + at), primary = word >> 26, xo = (word >> 1) & 0x3ff;
            if (primary == 18 || (primary == 19 && (xo == 16 || xo == 528) && ((word >> 21) & 0x14) == 0x14)) return false;
            if (primary == 16 || primary == 17 || primary == 19) break;
        }
        return true;
    };
    u64 ea = start;
    u32 total = 0;
    while (t.segments.size() < 24 && total < 384) {
        u32 physical{};
        if (!m.code_page(m.opaque, c, ea, physical)) break;
        note_built(physical >> 12); // a branch may lead to a page no block was built from
        note_traced(physical >> 12); // before its words are read (holds_code)
        jit::trace_segment seg{ea, physical, {}, {}};
        seg.words.reserve(16), seg.io.reserve(64);
        u64 cia = ea;
        u32 at = physical;
        bool more = false;
        u64 next_ea = 0;
        for (;;) {
            if (total >= 384 || (cia != start && seen(cia)) || (cia == start && total)) break;
            if (cia != start && charged(cia)) break; // the CI's: the trace ends before it
            const u32 word = (u32(ram[at]) << 24) | (u32(ram[at + 1]) << 16) | (u32(ram[at + 2]) << 8) | ram[at + 3];
            const bool io = io_page(at) && io_instructions.count(at) != 0 && io_capable(word);
            seg.words.push_back(word);
            seg.io.push_back(io);
            if (io && m.native_io && free_layouts())
                if (const auto site = io_sites.find(at); site != io_sites.end()) {
                    jit::io_spec s;
                    if (m.native_io(m.opaque, c, site->second.ea, site->second.size, site->second.store, s)) {
                        seg.specs.resize(seg.io.size());
                        seg.specs.back() = s;
                        spec_pages.insert(at >> 12);
                        ++stats.io_specs_made;
                    }
                }
            ++total;
            if (io) break;
            const u32 primary = word >> 26;
            const bool lk = word & 1, aa = word & 2;
            if (primary == 18) { // b, bl
                const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((word & 0x03fffffc) << 6) >> 6));
                const u64 target = wrap(aa ? li : cia + li);
                if (b.keyed && aa) break; // (its target has no key: another chain's)
                if (target == start) {
                    t.loops = !lk;
                    break;
                }
                if (starts_one(target, lk || !returns.empty())) break;
                if (lk && !b.keyed) returns.push_back(wrap(cia + 4)); // (a keyed return's address has the key: not followed)
                next_ea = target;
                more = true;
                break;
            }
            if (primary == 16) { // bc
                const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(word & 0xfffc)));
                const u64 target = wrap(aa ? bd : cia + bd);
                if (lk || (b.keyed && aa)) break;
                if (target == start) {
                    t.loops = true;
                    break;
                }
                // The side execution has taken: the successor with a block, or the hotter one;
                // where neither shows, forward on the fall-through (not taken).
                const int taken = heat(target), fall = heat(wrap(cia + 4));
                if (taken > fall) next_ea = target, more = true;
                else if (fall > taken || target > cia) next_ea = wrap(cia + 4), more = true;
                if (more && starts_one(next_ea, !returns.empty())) more = false;
                break;
            }
            if (primary == 19) {
                const u32 xo = (word >> 1) & 0x3ff, bo = (word >> 21) & 31;
                if (xo == 16) { // bclr
                    if ((bo & 0x14) == 0x14 && !lk && !returns.empty()) {
                        next_ea = returns.back();
                        returns.pop_back();
                        // A return to the start (a call's return, back round a loop) closes it.
                        if (next_ea == start) t.loops = true;
                        else if (jit::x64_tier() && starts_one(next_ea)) t.return_to = next_ea;
                        else more = true;
                    }
                    break;
                }
                if (xo == 528) break; // bcctr
            }
            if (word >> 26 == HOST_CALL >> 26) break; // hostcall: on where the machine's call sets the pc
            cia = wrap(cia + 4);
            at += 4;
            if (!(at & 0xfff)) {
                // The page's end: on into the next.
                next_ea = cia;
                more = !starts_one(cia);
                break;
            }
        }
        if (seg.words.empty()) break;
        t.segments.push_back(std::move(seg));
        if (!more || t.loops) break;
        ea = next_ea;
    }
    // Side tails (jit::side_tail): each static exit's target not followed, where the code there is
    // a few integer instructions ending in an unconditional b, bclr or bcctr, all in the first
    // segment's page (whose code goes with the block), none the CI's or a device access.
    // XBOX360_JIT_NO_TAILS=1: none, as before 2026-12-12. (The x86-64 tier makes no use of them.)
    static const bool no_tails = jit::x64_tier() || test_env("XBOX360_JIT_NO_TAILS") != nullptr;
    if (!no_tails && !t.segments.empty()) {
        const jit::trace_segment &first = t.segments.front();
        const std::vector<u64> exits = static_exits(t, b.sf);
        for (const u64 target : exits) {
            if ((target >> 12) != (first.ea >> 12)) continue;
            u32 physical{};
            if (!m.code_page(m.opaque, c, target, physical) || (physical >> 12) != (first.physical >> 12)) continue;
            jit::side_tail tail{target, physical, {}};
            bool ended = false;
            for (u32 i = 0; i < jit::SIDE_TAIL_MAX && !ended; ++i) {
                const u64 at_ea = wrap(target + 4ull * i);
                const u32 at = physical + 4 * i;
                if ((at_ea >> 12) != (target >> 12) || charged(at_ea) || (io_page(at) && io_instructions.count(at))) break;
                const u32 word = (u32(ram[at]) << 24) | (u32(ram[at + 1]) << 16) | (u32(ram[at + 2]) << 8) | ram[at + 3];
                const u32 primary = word >> 26, xo = (word >> 1) & 0x3ff, bo = (word >> 21) & 31;
                const bool always = (bo & 0x14) == 0x14, lk = word & 1;
                if ((primary == 18 && !lk) || (primary == 19 && (xo == 16 || xo == 528) && always && !lk)) {
                    tail.words.push_back(word);
                    ended = true;
                } else if (jit::side_tail_body(word)) {
                    tail.words.push_back(word);
                } else {
                    break;
                }
            }
            if (ended) t.tails.push_back(std::move(tail));
        }
        stats.side_tails += t.tails.size();
    }
    return t;
}
