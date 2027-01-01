// A compile's result attached to its block (under the lock).
void engine::note_compiled(block *b, std::unique_ptr<jit::native_block> nb, u32 ended_at) {
    if (ended_at) {
        const op_entry *e = decode(ended_at);
        std::string key = e ? e->name : "(unknown)";
        // An SPR's move: which SPR (its number), to see which to make native next.
        if (key == "mfspr" || key == "mtspr") key += ":" + std::to_string(((ended_at >> 16) & 31) | (((ended_at >> 11) & 31) << 5));
        ++stats.native_ends[key];
    }
    if (nb) {
        nb->end_op = ended_at;
        jit::set_cells(*nb, b->cells.get());
        by_code[reinterpret_cast<uintptr_t>(nb->code)] = nb.get();
        ++stats.native_blocks;
        stats.native_instructions_compiled += nb->n;
        if (b->native && b->native->first) {
            for (const auto &[from, offset] : b->linked) jit::link(*from, offset, *nb);
            b->linked = {};
            jit::lead_on(*b->native, *nb, true); // (the hot exit puts the trace into the aperture)
            b->led = std::move(b->native);
        }
        else if (b->native) natives_gone.fetch_add(1, std::memory_order_acq_rel), forget_returns();
        b->native = std::move(nb);
        link_native(b);
    } else ++stats.native_refused;
}

void engine::link_fill(cell *link, void *const *p) {
    engine *const e = tls.self;
    if (!e || static_cast<const void *>(p) == static_cast<const void *>(miss_record.p)) return; // a miss: linked later
    const std::lock_guard held(e->lock);
    if (__atomic_load_n(&link->p.raw, __ATOMIC_ACQUIRE) != 0) return;
    const auto found = e->by_cells.find(reinterpret_cast<uintptr_t>(p[-2]));
    if (found == e->by_cells.end()) return;
    // The block this leaves dropped meanwhile (its page written while a thread ran it): not linked. Its cells go once the thread
    // is out, and a link kept in the other block's list would be written there when that gets its native code (link_native):
    // memory freed, and by then perhaps another's.
    auto from = e->by_cells.upper_bound(reinterpret_cast<uintptr_t>(link));
    if (from == e->by_cells.begin()) return;
    const block *const source = std::prev(from)->second;
    if (link < source->cells.get() || link >= source->cells.get() + source->cell_count) return;
    block *const t = found->second;
    // (Of one page, so that they go together: not where the page's address shows another now.)
    if (source->physical >> 12 != t->physical >> 12) return;
    t->links_in.push_back(link);
    __atomic_store_n(&link->p.raw, reinterpret_cast<u64>(t->native ? t->native->P() : t->P()), __ATOMIC_RELEASE);
    ++e->ci_links;
}
