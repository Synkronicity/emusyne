void core::setup_ci() {
    PPC::ci::machine m{};
    m.opaque = this;
    // The kernel's idle loop stays the CI's free running: its cells charge the budget, so a chunk
    // spinning there ends within FREE_CHUNK and the next turn parks the thread (idle_parked).
    m.charged = [](void *opaque, u64 ea) {
        return static_cast<core *>(opaque)->idle_parking && idle_top_of(ea);
    };
    // The registers native code may do itself (jit::io_spec), free running: each thread's task
    // priority at the interrupt controller (+0x08 of its block, doublewords: the kernel's IRQL, read
    // and written millions of times a second), and the audio engines' positions (+0x4, words: the
    // audio driver polls them). Found by the access's translation now; forgotten at any change.
    m.native_io = [](void *opaque, PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s) {
        auto *self = static_cast<core *>(opaque);
        // (The pages are looked up a second time for the note. Where the core's other thread wrote the TLB meanwhile, the note may
        // name a place the cell was not made for: made again. A write after the second look finds the note: mapping_changed.)
        for (u32 tries = 0; tries < 4; ++tries) {
            const u32 *const step = &c.shared->tlb_sync.sequence, was = __atomic_load_n(step, __ATOMIC_ACQUIRE);
            s = {};
            if (!self->native_register(c, ea, size, store, s)) return false;
            for (u32 r = 0; r < s.count; ++r) self->note_spec_page(c, s.ea + u64{r} * s.ea_stride);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (__atomic_load_n(step, __ATOMIC_ACQUIRE) == was) return true;
        }
        return false;
    };
    m.code_page = [](void *opaque, PPC::core &, u64 ea, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        physical = static_cast<u32>(t.physical);
        return true;
    };
    m.ram = [](void *opaque) -> const u8 * { return static_cast<core *>(opaque)->ram; };
    // The regime: what decides an effective address's code. Every translation change is a new
    // generation (they are rare: about 265 in the 4532 boot); the thread's own SLB is in it by its
    // number; and the MSR bits the blocks depend on.
    m.key = [](void *opaque, const PPC::core &c) -> u64 {
        const u64 msr = c.regs.msr;
        const u64 bits = ((msr & PPC::MSR_SF) ? 16 : 0) | ((msr & PPC::MSR_HV) ? 8 : 0) | ((msr & PPC::MSR_PR) ? 4 : 0) |
                         ((msr & PPC::MSR_IR) ? 2 : 0) | ((msr & PPC::MSR_DR) ? 1 : 0);
        return (static_cast<core *>(opaque)->mapping_changes << 16) | (static_cast<u64>(c.regs.pir) << 8) | bits;
    };
    // The calling host thread's own context, aperture and window (its vCPU record in the layer): with
    // the threads on host threads of their own, a machine-wide copy would be another's.
    m.select = [](void *opaque, u64 key) -> u8 * {
        // (follows_mappings counts on it: a trace built translated would run at the same addresses in real mode.)
        if (!(key & 16) && !(key & 2) && static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed))
            report_unmodelled("xbox360 memory", "32-bit code with instruction translation off after the boot: traces built translated are not told apart from its own");
        return PPC::host_mmu::select_context(key) ? PPC::host_mmu::aperture() : nullptr;
    };
    m.publish = [](void *opaque, u32 ea, u32 physical, void *p) {
        return PPC::host_mmu::publish_if(PPC::host_mmu::HOT_BANK, ea, physical, p, [](void *o, u32 linear, u32 at) {
            auto *self = static_cast<core *>(o);
            const u64 pc = self->cpu().regs.pc; // (what is published is the block at the PC)
            return static_cast<u32>(pc) != linear || self->translation_stands(pc, access::fetch, at);
        }, opaque) != nullptr;
    };
    m.window = [](void *) -> u8 * { return PPC::host_mmu::window(); };
    // Translated 32-bit code, the kernel up (code_mapping_changed): titles' and the kernel's. The hypervisor's is 64-bit, much of it
    // in real mode, at addresses the same as others' in their low 32 bits: its traces check.
    m.follows_mappings = [](void *opaque, const PPC::core &c, bool sf) {
        const auto *self = static_cast<const core *>(opaque);
        return !sf && (c.regs.msr & PPC::MSR_IR) && !(c.regs.msr & PPC::MSR_SF) && self->ram_in_layer && self->kernel_runs.load(std::memory_order_relaxed);
    };
    // Key folding (ppc_ci.cpp folds) is exact while real mode's HRMOR is in RAM's hashed or
    // encrypted view, where every key is the same RAM (classify), and no TLB entry of VSID 0 could
    // take an address below 256 MB elsewhere (translate; CB and CD map real mode so, and once the kernel runs none does:
    // kernel_runs), as a keyed one never is. Folding regardless hung CD at POST 61. XBOX360_NO_KEY_FOLD=1: none folds
    // (keyed PCs single-stepped, as before).
    if (!test_env("XBOX360_NO_KEY_FOLD"))
        m.fold_keys = [](void *opaque, const PPC::core &c) {
            const u64 view = (c.shared->hrmor >> 40) & 3;
            const bool in_view = view == 1 || view == 3,
                       no_vsid0 = c.shared->tlb_vsid0 == 0 ||
                                  (static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed) && real_mode_tlb() != REAL_MODE_TLB_CHECK);
            // Counted for chains entered in real mode (the profile's "real mode's chains"); asked at
            // every entry since 2026-12-12 (ppc_ci.cpp engine::run).
            if (~c.regs.msr & (PPC::MSR_IR | PPC::MSR_DR))
                fold_gate_counts[in_view && no_vsid0 ? 0 : !in_view ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
            return in_view && no_vsid0;
        };
    m.keys_settled = [](void *opaque) { return static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed); };
    m.mode_facts = [](void *opaque, u64 key, PPC::jit::mode_entry &entry) {
        const auto *self = static_cast<core *>(opaque);
        PPC::host_mmu::context_facts facts;
        if (key >> 16 != self->mapping_changes || !PPC::host_mmu::current_context_facts(key, facts)) return false;
        entry.moved = facts.moved, entry.changes = key >> 16, entry.changes_at = &self->mapping_changes;
        entry.context = facts.context, entry.record = facts.record, entry.last_use = facts.last_use;
        static_assert(sizeof entry.mirrors == sizeof facts.mirrors);
        std::memcpy(entry.mirrors, facts.mirrors, sizeof facts.mirrors);
        return true;
    };
    // Plain RAM only, and a write only where it would not be reported (a read-only real-mode entry
    // is written with a report, which the interpreter's path makes).
    m.code_page_first = [](void *opaque, u32 page) { static_cast<core *>(opaque)->scan_code_page(page); };
    m.data_page = [](void *opaque, PPC::core &, u64 ea, bool write, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, write ? access::write : access::read);
        if (t.what != translation::kind::ram || (t.physical | 0xfff) >= RAM_SIZE || (write && !t.writable)) return false;
        // A page a resolve kept on the GPU holds newer bytes of: not mapped; the interpreter takes
        // the access, which puts them into RAM first (bytes_at), outside the CI's lock.
        if (self->kept_page(static_cast<u32>(t.physical))) return false;
        physical = static_cast<u32>(t.physical);
        self->map_epoch[self->cpu().regs.pir] = t.epoch;
        return true;
    };
    // A storage interrupt native code's access raises, taken at the site (core::data_fault): the fault handler delivers it and
    // the chain goes on at the guest's handler, not by leaving native code to run the instruction again in the interpreter, whose
    // throw of it cost ~12 VM exits for the unwinder each. XBOX360_FAULT_DIRECT=0: the interpreter's, as before. Tomb Raider's
    // stall at frame ~2,775, which a fast fault opens, is its streamer's, with reads answered at once: its title gets the
    // drive's own pace (disc_drive_timing).
    if (!(test_env("XBOX360_FAULT_DIRECT") && test_env("XBOX360_FAULT_DIRECT")[0] == '0'))
        m.data_fault = [](void *opaque, PPC::core &c, u64 ea, bool write) { return static_cast<core *>(opaque)->data_fault(c, ea, write); };
    m.data_would_fault = [](void *opaque, PPC::core &, u64 ea, bool write) {
        return static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read).what == translation::kind::fault;
    };
    m.device = [](void *opaque, PPC::core &, u64 ea, bool write) {
        const translation t = static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read);
        // XBOX360_DEMOTE_TRACE=1: what the access reached, for the CI's line after it.
        static const bool trace = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
        if (trace && t.what == translation::kind::other)
            std::fprintf(stderr, "[demote] %016llx reaches physical %016llx\n", static_cast<unsigned long long>(ea), static_cast<unsigned long long>(t.physical));
        return t.what == translation::kind::other;
    };
    // Not a page marked kept since data_page looked (mark_kept marks it, then revokes its mappings): mapped after that
    // revoke, the CPU's stores went past the trap, and the resolve's release put its older bytes over them.
    m.map = [](void *opaque, u32 linear, u32 physical, bool write) {
        struct asked {
            core *self;
            u32 linear;
            bool write;
        } what{static_cast<core *>(opaque), linear, write};
        return PPC::host_mmu::map_page_if(linear, physical, write, [](void *o, u32 at) {
            const auto &[self, ea, store] = *static_cast<asked *>(o);
            return !self->kept_page(at) && (self->map_epoch[self->cpu().regs.pir] == self->xlat_epoch.load(std::memory_order_acquire) ||
                                            self->translation_stands(ea, store ? access::write : access::read, at));
        }, &what);
    };
    m.invalidate_code = [](void *, u32 page) { PPC::host_mmu::invalidate_code(page); };
    m.io_read = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 &value) {
        translation t{};
        return static_cast<core *>(opaque)->load_checked(ea, size, access::read, value, t);
    };
    m.io_write = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 value) {
        translation t{};
        return static_cast<core *>(opaque)->write_checked(ea, size, value, t);
    };
    ci.m = m;
}
