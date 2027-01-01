void *engine::miss_p() { return &miss_record.p[0]; }
void *engine::go_pc64_p() { return &go_pc64_record.p[0]; }
void *engine::go_ee_p() { return &go_ee_record.p[0]; }
void *engine::go_mode_p() { return &go_mode_record.p[0]; }

// A P's entry for a handler: as it is, or, where native code's lookups enter 4 bytes in with the
// cycle count live (jit::lookups_past_reset), its lookup stub (made once a handler).
void *engine::entry_of(void *fn) {
    if (!jit || !jit::lookups_past_reset()) return fn;
    static const u32 count_at = [] {
        static run_state probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.count) - reinterpret_cast<const u8 *>(&probe));
    }();
    if (miss_record.entry == &h_miss)
        miss_record.entry = reinterpret_cast<handler>(jit::lookup_stub(reinterpret_cast<void *>(&h_miss), count_at));
    return jit::lookup_stub(fn, count_at);
}

// XBOX360_CI_WATCH=lo,hi (hex): blocks built there and their HOT exits printed (at most 200 lines).
static bool ci_watched(u64 ea) {
    static const std::pair<u64, u64> range = [] {
        const char *v = test_env("XBOX360_CI_WATCH");
        if (!v || !*v) return std::pair<u64, u64>{1, 0};
        char *end = nullptr;
        const u64 a = std::strtoull(v, &end, 16);
        return std::pair<u64, u64>{a, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : a + 4};
    }();
    // XBOX360_CI_WATCH_SKIP=n: the first n watched events passed over (a later part of the run).
    static const long long skip = test_env("XBOX360_CI_WATCH_SKIP") ? std::atoll(test_env("XBOX360_CI_WATCH_SKIP")) : 0;
    static std::atomic<long long> said{0};
    const u64 low = ea & 0xffffffffull;
    if (low < range.first || low >= range.second) return false;
    const long long n = said.fetch_add(1, std::memory_order_relaxed);
    return n >= skip && n < skip + 200;
}

// XBOX360_CI_WATCH_JOB=address (hex): that block's compile jobs, what each returned and what adopt did.
static bool job_watched(u64 ea) {
    static const u64 at = test_env("XBOX360_CI_WATCH_JOB") ? std::strtoull(test_env("XBOX360_CI_WATCH_JOB"), nullptr, 16) : ~0ull;
    return (ea & 0xffffffffull) == (at & 0xffffffffull);
}

block *engine::build(core &c, u64 ea, u32 physical, bool sf) {
    const compile_timer timed{compile_ns};
    const compile_timer first_run_timed{build_ns};
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return nullptr;
    note_built(physical >> 12);
    // Real mode in 64-bit mode: a keyed block, built at the key-folded address (its low word: the
    // caller's PC folds, or is below 4 GB), its branches and exits carrying the entry PC's key.
    const bool keyed = sf && !(c.regs.msr & MSR_IR) && m.fold_keys;
    if (keyed) ea &= 0xffffffffull;
    // (Under the engine's lock: kept from one block to the next.)
    auto &[cells, words, cell_instruction, io_extensions, charged_back, io_flags] = building;
    cells.clear(), words.clear(), cell_instruction.clear(), io_extensions.clear(), charged_back.clear(), io_flags.clear();
    cells.push_back({&h_entry, {}});
    cell_instruction.push_back(0);
    if (verify || (keyed && key_stats)) cells.push_back({}), cell_instruction.push_back(0);
    u32 n = 0;
    u64 at = ea;
    bool ended = false, interp_end = false;
    // A block stays inside its 4 KB page.
    while (!ended) {
        const u32 offset = static_cast<u32>(at - ea);
        if (((physical + offset) & 0xfff) == 0 && offset) {
            cell exit{&h_fallthrough, {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            break;
        }
        const u32 op = load_be32(ram + physical + offset);
        built b;
        const bool flagged = io_page(physical + offset) && io_instructions.contains(physical + offset), io = flagged && io_capable(op);
        if (flagged && !io) {
            // XBOX360_DEMOTE_TRACE=1: a flag left on an instruction that cannot be an I/O cell.
            static const bool trace = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
            static std::unordered_set<u32> said;
            if (trace && said.insert(physical + offset).second) {
                const op_entry *e = decode(op);
                std::fprintf(stderr, "[demote] flag on %08x ignored: %08x %s at %08llx\n", physical + offset, op, e ? e->name : "?",
                             static_cast<unsigned long long>(at));
            }
        }
        if ((io && !(m.io_read && m.io_write)) || !specialise(op, at, sf, b, io, keyed)) {
            cell exit{io ? &h_interp : interp_cell(op), {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            ++stats.interp_cells;
            interp_end = true;
            break;
        }
        words.push_back(op);
        io_flags.push_back(io);
        cells.push_back(b.first);
        cell_instruction.push_back(static_cast<u16>(n));
        if (io) {
            b.extension.p.exit.next = static_cast<u32>(at);
            b.extension.p.exit.refund = n; // for now the index: build turns it into the refund
            io_extensions.push_back(cells.size());
            ++stats.io_cells;
        }
        if (b.charge_back) charged_back.emplace_back(cells.size() - 1, n);
        if (b.uses_extension) cells.push_back(b.extension), cell_instruction.push_back(static_cast<u16>(n));
        for (u32 k = 0; k < b.links; ++k) {
            cell l{};
            l.p.raw = b.link_init[k];
            cells.push_back(l);
            cell_instruction.push_back(static_cast<u16>(n));
        }
        ++n;
        ended = b.terminator;
        at += 4;
        if (!sf) at &= 0xffffffffull;
        if (at >> 32) {
            cell exit{&h_interp, {}};
            exit.p.exit.next = 0;
            // Unreachable: a block starts below 4 GB and stops at its page's end.
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            break;
        }
    }
    (void)c;
    // The JIT's input: the CI's words, and where the CI stopped at an instruction it leaves to the
    // interpreter, the words after it up to the page's end or a branch (the JIT emits what it can of
    // them: X360_PPC_JIT_DESIGN.md section 1).
    std::vector<u32> jit_words(words.begin(), words.end());
    std::vector<bool> jit_io(io_flags.begin(), io_flags.end());
    if (jit && interp_end) {
        for (u32 k = 0; k < 128; ++k) {
            const u32 offset = static_cast<u32>(at - ea);
            if (k && ((physical + offset) & 0xfff) == 0) break;
            const u32 op = load_be32(ram + physical + offset);
            jit_words.push_back(op);
            jit_io.push_back(io_page(physical + offset) && io_instructions.contains(physical + offset) && io_capable(op));
            const u32 primary = op >> 26;
            if (primary == 18 || primary == 16 || (primary == 19 && (((op >> 1) & 0x3ff) == 16 || ((op >> 1) & 0x3ff) == 528)))
                break;
            at += 4;
            if (!sf) at &= 0xffffffffull;
            if (at >> 32) break;
        }
    }
    if (ci_watched(ea))
        std::fprintf(stderr, "[ci-watch] built %08llx: %u instructions in cells, %zu words for the JIT, %s, first cell %s\n",
                     static_cast<unsigned long long>(ea), n, jit_words.size(), interp_end ? "ends at an interpreter cell" : "ends by itself",
                     cells.size() > 1 && cells[1].fn == &h_interp ? "interp" : "other");
    auto b = std::make_unique<block>();
    b->ea = ea;
    b->physical = physical;
    b->n = n;
    b->sf = sf;
    b->words.assign(words.begin(), words.end());
    b->io.assign(io_flags.begin(), io_flags.end());
    b->jit_words = std::move(jit_words);
    b->jit_io = std::move(jit_io);
    b->cells = std::make_unique<cell[]>(cells.size());
    b->cell_count = cells.size();
    b->cell_instruction.assign(cell_instruction.begin(), cell_instruction.end());
    std::memcpy(static_cast<void *>(b->cells.get()), cells.data(), cells.size() * sizeof(cell));
    b->cells[0].p.entry.n = n;
    // Free running, the machine's idle loop (machine::charged) charged 256 times over: a chunk
    // spinning there ends after a dozen rounds, not FREE_CHUNK instructions of the CI's, and its
    // turn parks the thread. Each chunk still runs a round, so a loop about to leave does.
    if (charged(ea) && io_extensions.empty()) b->cells[0].p.entry.n = n * 256;
    for (const auto &[at_cell, place] : charged_back) b->cells[at_cell].p.raw |= static_cast<u64>(n - place - 1) << 48;
    // An I/O cell's refund: the instructions from it to the block's end, counted at its entry.
    for (size_t at_cell : io_extensions) b->cells[at_cell].p.exit.refund = n - b->cells[at_cell].p.exit.refund;
    if (verify) {
        b->cells[0].fn = &h_entry_verify;
        b->cells[1].p.raw = reinterpret_cast<u64>(b.get());
    } else if (keyed && key_stats) b->cells[0].fn = &h_entry_key;
    else if (jit && (!jit_sync || jit_sync_hot) && (!keyed || keyed_native(b->ea))) b->cells[0].fn = &h_entry_hot;
    // A keyed block stays the CI's where the tier does not carry keys.
    b->keyed = keyed;
    b->native_tried = keyed && !keyed_native(b->ea);
    stats.keyed_blocks += keyed;
    b->serial = next_serial++;
    b->rec.cells = b->cells.get();
    b->rec.entry = reinterpret_cast<handler>(entry_of(reinterpret_cast<void *>(b->cells[0].fn)));
    b->rec.p[0] = jit::code_tag(physical, sf);
    ++stats.blocks_built;
    stats.cells_built += cells.size();
    block *raw = b.get();
    const u64 store_key = (static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0);
    by_page[physical >> 12].push_back(raw);
    by_cells[reinterpret_cast<uintptr_t>(raw->cells.get())] = raw;
    blocks[store_key] = std::move(b);
    return raw;
}
