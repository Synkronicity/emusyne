// XBOX360_SLOW_DEMOTE=1: a device's access demoted after four slow accesses, as before rule 3.
static bool slow_demote() {
    static const bool on = test_env("XBOX360_SLOW_DEMOTE") != nullptr;
    return on;
}
// XBOX360_DEMOTE_TRACE=1: each instruction demoted to an I/O cell printed (where, what, the address).
static void demote_trace(const char *by, u32 at_physical, u32 word, u64 pc, u32 linear, bool write) {
    static const bool on = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
    if (!on) return;
    const op_entry *e = decode(word);
    std::fprintf(stderr, "[demote] %s: pc %08llx (physical %08x) %08x %s, %s %08x\n", by, static_cast<unsigned long long>(pc), at_physical,
                 word, e ? e->name : "?", write ? "write" : "read", linear);
}

// Whether a slow access's instruction becomes an I/O cell: only an instruction that can be one
// (io_capable; anything else is the interpreter's at each slow access); a device's at once (rule 3);
// an address the window cannot hold after four. A guest page fault is neither.
bool engine::demote(core &c, u32 at_physical, u32 word, u32 linear, bool write, bool outside) {
    if (!io_capable(word)) return false;
    if (outside || slow_demote()) return ++slow_counts[at_physical] == 4;
    return m.device && m.device(m.opaque, c, linear, write);
}

bool engine::window_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc) {
    fault_map::identity who;
    run_state *const active = tls.active;
    if (!active) return false;
    if (!fault_map::lookup(static_cast<uintptr_t>(pc), gprs, who)) return native_fault(linear, write, outside, gprs, simd, pc);
    core &c = *reinterpret_cast<core *>(who.cpu);
    // RAM the guest may touch here: map the page, and the access retries.
    if (u32 physical{}; !outside && m.data_page(m.opaque, c, linear, write, physical) &&
                        m.map(m.opaque, linear & ~0xfffu, physical & ~0xfffu, write)) {
        ++stats.window_maps;
        return true;
    }
    if (outside) ++stats.slow_outside;
    else ++stats.slow_refused;
    // Anything else: leave the chain at this instruction, which the interpreter then runs. The
    // instructions from it on were counted at the block's entry and did not run.
    // The lookup and the slow counts are shared: under the lock, which is let go before leaving by
    // the longjmp (no destructor runs there). The block may be one another thread dropped while this
    // one ran it: it waits in the graveyard until the barrier, and is looked for there too.
    const auto *at = reinterpret_cast<const cell *>(who.cell);
    lock.lock();
    const auto holds = [&](const block *candidate) {
        return candidate && at >= candidate->cells.get() && at < candidate->cells.get() + candidate->cell_count;
    };
    const block *b = nullptr;
    if (auto found = by_cells.upper_bound(reinterpret_cast<uintptr_t>(at)); found != by_cells.begin() && holds(std::prev(found)->second))
        b = std::prev(found)->second;
    for (size_t g = graveyard.size(); !b && g-- > 0;)
        if (holds(graveyard[g].get())) b = graveyard[g].get();
    if (!b) {
        lock.unlock();
        return false;
    }
    const size_t index = static_cast<size_t>(at - b->cells.get());
    const u32 instruction = b->cell_instruction[index];
    {
        // The diagnostic page: the instruction's effective address, from its registers (not yet
        // changed: a faulting access changes none).
        const u32 op = b->words[instruction];
        const u32 ra = (op >> 16) & 31, rb = (op >> 11) & 31;
        const u64 base = ra ? c.regs.gpr[ra] : 0;
        const u64 ea = (op >> 26) == 31 ? base + c.regs.gpr[rb] : base + static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xffff)));
        const u64 key = (static_cast<u64>(write) << 63) | ((ea & ~0xfffull) & ~(1ull << 63)) | ((ea >> 63) << 62);
        if (stats.slow_pages.size() < 512 || stats.slow_pages.count(key)) ++stats.slow_pages[key];
        // XBOX360_FOLD_TRACE=n: the first n slow accesses above 4 GB, with the run state's fold flags.
        static const long fold_trace = test_env("XBOX360_FOLD_TRACE") ? std::atol(test_env("XBOX360_FOLD_TRACE")) : 0;
        static long fold_traced = 0;
        // XBOX360_FOLD_TRACE_PC=pc: only that instruction's.
        static const u64 fold_trace_pc = test_env("XBOX360_FOLD_TRACE_PC") ? std::strtoull(test_env("XBOX360_FOLD_TRACE_PC"), nullptr, 0) : ~0ull;
        // XBOX360_FOLD_TRACE_EVERY=n: every nth of them instead of the first (n traced at most still).
        static const u64 fold_every = test_env("XBOX360_FOLD_TRACE_EVERY") ? std::strtoull(test_env("XBOX360_FOLD_TRACE_EVERY"), nullptr, 0) : 0;
        static u64 fold_seen = 0;
        if (outside && fold_traced < fold_trace && (fold_trace_pc == ~0ull || fold_trace_pc == static_cast<u32>(b->ea + 4ull * instruction)) &&
            (!fold_every || ++fold_seen % fold_every == 0)) {
            ++fold_traced;
            std::fprintf(stderr, "[ci fold] pc %08llx op %08x ea %016llx msr %016llx fold %d fold_pc %d write %d\n",
                         static_cast<unsigned long long>(b->ea + 4ull * instruction), op, static_cast<unsigned long long>(ea),
                         static_cast<unsigned long long>(c.regs.msr), active->fold, active->fold_pc, write ? 1 : 0);
        }
    }
    c.regs.pc = b->sf ? (b->keyed ? key_of(&c) : 0) | (b->ea + 4ull * instruction) : zext32(b->ea + 4ull * instruction);
    // A device's access (rule 3): its block is rebuilt, at the loop, with an I/O cell there, at
    // once; an address the window cannot hold, after a few. A guest page fault is neither.
    if (const u32 at_physical = b->physical + 4 * instruction; demote(c, at_physical, b->words[instruction], linear, write, outside)) {
        note_io_instruction(at_physical);
        demote_trace("CI", at_physical, b->words[instruction], c.regs.pc, linear, write);
        if (!outside) note_io_spec(c, at_physical, b->words[instruction], b->sf);
        rebuild_page = at_physical >> 12;
    }
    active->budget += static_cast<i64>(b->n - instruction);
    active->at = at;
    active->exit = exit_kind::interp;
    ++stats.slow_accesses;
    lock.unlock();
    PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
}

// A fault at a native access site: as the CI's (a RAM page mapped and the access retried, else the
// instruction left for the interpreter), the guest registers native code held dirty there first
// written back from the faulting context's registers.
bool engine::guest_pc_at(u64 native_pc, u64 &guest_pc) {
    if (!lock.try_lock()) return false;
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(native_pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (native_pc >= reinterpret_cast<uintptr_t>(candidate->code) &&
            native_pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], native_pc);
    const jit::site *at = nb ? jit::site_at(*nb, native_pc) : nullptr;
    if (at) {
        const jit::native_block::segment sg =
            at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
        guest_pc = nb->sf ? sg.ea + 4ull * at->instruction : zext32(sg.ea + 4ull * at->instruction);
    }
    lock.unlock();
    return at != nullptr;
}

// Whether an instruction touches memory at every address: lvrx and stvrx at a quadword's start move no byte and cannot fault, where
// native code may read the quadword all the same (its fault is then none of the guest's: Tomb Raider's lvrx at 8012cf58, its
// address on a page boundary, stood the game still once that was raised as a storage interrupt).
static bool always_accesses(u32 word) {
    const op_entry *const e = decode(word);
    const op_id id = e ? vmx_base(e->id) : op_id::none;
    return id != op_id::lvrx && id != op_id::lvrxl && id != op_id::stvrx && id != op_id::stvrxl;
}

bool engine::native_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc) {
    run_state *const active = tls.active;
    lock.lock();
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(candidate->code) && pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], pc);
    const jit::site *at = nb ? jit::site_at(*nb, pc) : nullptr;
    if (!at) {
        lock.unlock();
        return false;
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    // Rule 4's test (XBOX360_JIT_FAULT_SLOW_EVERY=n): every nth native fault takes the slow path
    // (the interpreter runs the instruction from its start), as a device's would: where an emitter
    // changed guest state before its access, the run leaves the CI's.
    static const u64 slow_every = test_env("XBOX360_JIT_FAULT_SLOW_EVERY") ? std::strtoull(test_env("XBOX360_JIT_FAULT_SLOW_EVERY"), nullptr, 10) : 0;
    static u64 fault_count = 0;
    const bool forced_slow = slow_every && ++fault_count % slow_every == 0;
    if (forced_slow) ++stats.forced_slow;
    if (u32 physical{}; !forced_slow && !outside && m.data_page(m.opaque, c, linear, write, physical) &&
                        m.map(m.opaque, linear & ~0xfffu, physical & ~0xfffu, write)) {
        ++stats.native_window_maps;
        lock.unlock();
        return true;
    }
    if (outside) ++stats.slow_outside;
    else ++stats.slow_refused;
    // XBOX360_JIT_REFUSED_LOG=n (a debugging aid): the first n native accesses that left for the interpreter, then one in 16384.
    {
        static const u64 log_n = test_env("XBOX360_JIT_REFUSED_LOG") ? std::strtoull(test_env("XBOX360_JIT_REFUSED_LOG"), nullptr, 10) : 0;
        static std::atomic<u64> logged{0};
        if (const u64 at_count = log_n ? logged.fetch_add(1, std::memory_order_relaxed) : 1; log_n && (at_count < log_n || at_count % 16384 == 0)) {
            const jit::native_block::segment sg0 =
                at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
            const bool device = m.device && m.device(m.opaque, c, linear, write);
            std::fprintf(stderr, "[ppc-jit] native access left: %s %08x at pc %08llx (block %08llx, instruction %u)%s%s\n", write ? "write" : "read",
                         linear, static_cast<unsigned long long>(sg0.ea + 4ull * at->instruction), static_cast<unsigned long long>(nb->ea),
                         at->instruction, outside ? " outside" : "", device ? " device" : "");
        }
    }
    // The exact layout's budget (x15) back to the run state, then the refund below.
    if (!nb->free_layout) active->budget = static_cast<i64>(gprs[HOST_BUDGET_REG]);
    else if (jit::cycle_tally && !nb->mir) active->count += static_cast<i64>(gprs[HOST_BUDGET_REG]); // free running's count
    restore_site(c, *at, gprs, simd);
    const u32 instruction = at->instruction;
    // Its segment (a trace's: where it starts, its page, what it charged).
    const jit::native_block::segment sg =
        at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
    c.regs.pc = nb->sf ? (nb->keyed ? key_of(&c) : 0) | (sg.ea + 4ull * instruction) : zext32(sg.ea + 4ull * instruction);
    // The guest's own translation refuses it (a page the kernel has not mapped yet, or a store to one read-only): the
    // storage interrupt taken here and the chain goes on at the handler, as after the interpreter's run of the
    // instruction (which raises it by a throw: ~12 exits from the VM to the host each, for libunwind's lookups).
    if (fault_verify()) {
        if (!forced_slow && !outside && m.data_would_fault && m.data_would_fault(m.opaque, c, linear, write)) {
            const u8 *ram = m.ram(m.opaque);
            const u32 at_physical = sg.physical + 4 * instruction;
            fault_check = {c.regs.pc, linear, ram ? load_be32(ram + at_physical) : 0, write, true, false};
            // =12: the site's delivery made on the registers, kept, and undone for the interpreter's run.
            static const bool full = test_env("XBOX360_FAULT_VERIFY")[0] == '1' && test_env("XBOX360_FAULT_VERIFY")[1] == '2';
            if (full && m.data_fault) {
                const regs_t before = c.regs;
                if (m.data_fault(m.opaque, c, linear, write)) fault_direct_regs = c.regs, fault_check.delivered = true;
                c.regs = before;
            }
        }
    } else if (!forced_slow && !outside && m.data_fault && m.ram(m.opaque) &&
               always_accesses(load_be32(m.ram(m.opaque) + sg.physical + 4 * instruction)) && m.data_fault(m.opaque, c, linear, write)) {
        // (Not one that may touch nothing: the interpreter's run knows.)
        if (!nb->free_layout) active->budget += static_cast<i64>(sg.n - instruction);
        else if (nb->mir ? jit::block_count : jit::cycle_tally) active->count += static_cast<i64>(sg.n - instruction);
        active->budget -= 1; // the instruction, as the interpreter's step would charge it
        active->at = nullptr;
        active->exit = exit_kind::mode; // the interrupt changed the MSR: the next chain's context from it
        ++stats.native_faults_taken;
        lock.unlock();
        // XBOX360_FAULT_DIRECT_SPIN_US=n (a test switch): the site's delivery held n us, as long as the interpreter's run with its
        // throw took (a timing race told from a semantic one).
        static const u64 spin_us = test_env("XBOX360_FAULT_DIRECT_SPIN_US") ? std::strtoull(test_env("XBOX360_FAULT_DIRECT_SPIN_US"), nullptr, 10) : 0;
        // XBOX360_FAULT_DIRECT_SPIN_WHERE=title or kernel: held only for faults at the title's code (0x82000000-0x8fffffff) or the rest.
        static const int spin_where = [] {
            const char *w = test_env("XBOX360_FAULT_DIRECT_SPIN_WHERE");
            return !w ? 0 : w[0] == 't' ? 1 : w[0] == 'k' ? 2 : 0;
        }();
        const bool title_pc = static_cast<u32>(c.regs.srr0) >= 0x82000000u && static_cast<u32>(c.regs.srr0) < 0x90000000u;
        // XBOX360_FAULT_DIRECT_FENCE=1 (a test switch): a full barrier where the site takes the interrupt, in place of a hold
        // (a store of this thread's, or one it saw, made visible to every core before its handler runs: a memory-order race told
        // from a timing one).
        static const bool fence = test_env("XBOX360_FAULT_DIRECT_FENCE") != nullptr;
        if (fence) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
#if defined(__aarch64__)
            asm volatile("dsb ish" ::: "memory");
#endif
        }
        // XBOX360_FAULT_DIRECT_SPIN_EA=lo-hi (hex): held only for faults whose address is in [lo, hi).
        static const std::pair<u32, u32> spin_ea = [] {
            const char *v = test_env("XBOX360_FAULT_DIRECT_SPIN_EA");
            char *end{};
            const u32 lo = v ? static_cast<u32>(std::strtoull(v, &end, 16)) : 0;
            return v && *end == '-' ? std::pair<u32, u32>{lo, static_cast<u32>(std::strtoull(end + 1, nullptr, 16))} : std::pair<u32, u32>{0, ~0u};
        }();
        const bool in_ea = linear >= spin_ea.first && linear < spin_ea.second;
        if (spin_us && in_ea && (!spin_where || (spin_where == 1) == title_pc)) {
            const u64 until = host_ticks() + spin_us * host_tick_hz() / 1'000'000; // (no hold where the rate is unknown: x86-64)
            while (host_ticks() < until) std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
    }
    // A device's access: its block is rebuilt with it as an I/O cell at once (as the CI's above).
    if (const u32 at_physical = sg.physical + 4 * instruction;
        demote(c, at_physical, m.ram(m.opaque) ? load_be32(m.ram(m.opaque) + at_physical) : 0, linear, write, outside)) {
        note_io_instruction(at_physical);
        if (const u8 *ram = m.ram(m.opaque); ram && !outside) {
            const u8 *w = ram + at_physical;
            demote_trace("JIT", at_physical, (u32(w[0]) << 24) | (u32(w[1]) << 16) | (u32(w[2]) << 8) | w[3], c.regs.pc, linear, write);
            note_io_spec(c, at_physical, (u32(w[0]) << 24) | (u32(w[1]) << 16) | (u32(w[2]) << 8) | w[3], nb->sf);
        }
        rebuild_page = at_physical >> 12;
    }
    // What the segment did not run, back (free running: to its count).
    if (!nb->free_layout) active->budget += static_cast<i64>(sg.n - instruction);
    else if (nb->mir ? jit::block_count : jit::cycle_tally) active->count += static_cast<i64>(sg.n - instruction);
    active->at = nullptr;
    active->exit = exit_kind::interp;
    ++stats.native_slow;
    lock.unlock();
    PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
}
