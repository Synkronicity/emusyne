// ---- Block entry and exits ----

PPC_CI_CC void h_entry(CI_ARGS) {
    const i64 n = c->p.entry.n;
    rs->budget -= n;
    if (rs->budget < 0) [[unlikely]] {
        rs->budget += n;
        rs->exit = exit_kind::budget;
        return;
    }
    CI_NEXT;
}

// The JIT's tiering (X360_PPC_JIT_DESIGN.md section 6): the block's entries counted in its entry
// cell's spare word; at HOT the chain leaves before running anything (the pc is the block's), and
// the loop queues the block or publishes its native code.
PPC_CI_CC void h_entry_hot(CI_ARGS) {
    u32 &count = const_cast<cell *>(c)->p.entry.unused;
    // Again every 65536 entries past it: a hot exit some path dropped is taken up again (the loop does nothing more
    // for a block already tried; one exit in 65536).
    if (++count == engine::HOT || (count & 0xffff) == 0) [[unlikely]] {
        rs->exit = exit_kind::hot;
        return;
    }
    CI_TAIL h_entry(PPC_CI_ORDER(cpu, c, rs, ap));
}

// XBOX360_KEY_STATS=1: a keyed block's entry, its first key kept in the cell after (key + 1; bit 63
// once it has counted a second), each entry under another key counted.
std::atomic<u64> g_key_entries{0}, g_key_blocks{0};
PPC_CI_CC void h_entry_key(CI_ARGS) {
    u64 &slot = const_cast<cell *>(c)[1].p.raw;
    const u64 key = (cpu->regs.pc >> 32) + 1;
    u64 seen = __atomic_load_n(&slot, __ATOMIC_RELAXED);
    if (!seen && __atomic_compare_exchange_n(&slot, &seen, key, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) seen = key;
    if ((seen & ~(1ull << 63)) != key) {
        g_key_entries.fetch_add(1, std::memory_order_relaxed);
        if (!(seen >> 63) && __atomic_compare_exchange_n(&slot, &seen, seen | 1ull << 63, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            g_key_blocks.fetch_add(1, std::memory_order_relaxed);
    }
    const i64 n = c->p.entry.n;
    rs->budget -= n;
    if (rs->budget < 0) [[unlikely]] {
        rs->budget += n;
        rs->exit = exit_kind::budget;
        return;
    }
    CI_NEXT2;
}

// The verify build: the block's source words, against RAM, at every entry. The extension cell holds
// the block.
PPC_CI_CC void h_entry_verify(CI_ARGS) {
    const block *b = reinterpret_cast<const block *>(c[1].p.raw);
    for (u32 i = 0; i < b->words.size(); ++i) {
        u32 v;
        std::memcpy(&v, rs->ram + b->physical + 4 * i, 4);
        if (std::byteswap(v) != b->words[i]) {
            cpu->regs.pc = b->ea | key_of(cpu);
            rs->exit = exit_kind::stale;
            return;
        }
    }
    const i64 n = c->p.entry.n;
    rs->budget -= n;
    if (rs->budget < 0) [[unlikely]] {
        rs->budget += n;
        rs->exit = exit_kind::budget;
        return;
    }
    CI_NEXT2;
}

// An instruction this CI has no handler for: the interpreter runs it, in place where the chain can go on after it.
PPC_CI_CC void h_interp(CI_ARGS) {
    cpu->regs.pc = c->p.exit.next | key_of(cpu);
    rs->at = c;
    if (rs->budget > 0 && engine::in_place()) {
        engine::step_in_place(*cpu, rs);
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::interp); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode; // run already: the loop takes up what it changed
        return;
    }
    rs->exit = exit_kind::interp;
}

// A PC above 4 GB this run state does not fold: the hypervisor's real mode with FP or VEC off, whose keyed PCs the loop took
// for it at every such branch; on in place where they fold, else out.
PPC_CI_CC void h_go_pc64(CI_ARGS) {
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::pc64); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::pc64;
}
// Native code let an interrupt through (mtmsrd set EE with one perhaps pending, or a task priority write uncovered one):
// the machine asked here, whatever the hint says, and on.
PPC_CI_CC void h_go_ee(CI_ARGS) {
    cpu->ee_check = true;
    cpu->hint_interrupt();
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::ee); on.p) CI_GO_ON(on);
    if (cpu->ee_check) {
        cpu->ee_check = false;
        rs->exit = exit_kind::ee;
    } else rs->exit = exit_kind::mode;
}

// Native code changed the MSR and the PC and could not enter the new mode by itself (jit::mode_entry not filled or no longer good).
PPC_CI_CC void h_go_mode(CI_ARGS) {
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::mode); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}

// The page's end: on to the next block.
PPC_CI_CC void h_fallthrough(CI_ARGS) { CI_DISPATCH(c->p.exit.next | key_of(cpu), false); }

PPC_CI_CC void h_miss(CI_ARGS) {
    if (rs->budget > 0 && engine::in_place() && engine::fill_in_place(*cpu, rs)) {
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::miss); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode;
        return;
    }
    rs->exit = exit_kind::miss;
}
// A native block stopped at its entry's guard with FP or VEC off (on_guard sends it here, nothing of it run): the CI's cells of
// it run instead, whose interpreted instruction takes the unavailable interrupt.
PPC_CI_CC void h_guarded(CI_ARGS) {
    void *const *const p = *reinterpret_cast<void *const *const *>(ap + (static_cast<u64>(static_cast<u32>(cpu->regs.pc)) << 1));
    const cell *const cells = reinterpret_cast<const cell *>(p[-2]);
    if (cells == guarded_miss()) [[unlikely]] { // its block went meanwhile
        rs->exit = exit_kind::guard;
        return;
    }
    engine::note_guarded();
    CI_TAIL h_entry(PPC_CI_ORDER(cpu, cells, rs, ap));
}
