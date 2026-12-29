// Units made before the game comes to them (look_ahead.h).

template<variants V>
u32 core<V>::code_check_at(u32 physical) const {
    const u32 count = std::min<u32>(look_ahead::check_bytes, 0x1000u - (physical & 0xfffu));
    const u8 *bytes = ram_at(physical, count);
    return bytes ? look_ahead::check_of(bytes, count) : 0;
}

// Makes the list's next units until `stop` says so. Between runs only: the CPU is at an instruction's edge and nothing of the
// guest's changes, neither its registers nor its page tables' accessed bits; no unit is made where its bytes are not mapped
// RAM, so nothing here faults or reaches a device.
template<variants V>
void core<V>::make_ahead(bool (*stop)(void *), void *context) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        auto &a = ahead;
        if (!a.waiting() || a.making || native_executing || cached_chain_active || pending_decode_block ||
            !segd[SEG_CS].db || !(regs.CR0 & 0x80000000u) || regs.F.VM || cpl()) return;
        a.making = true;
        const auto kept_eip = regs.EIP;
        const auto kept_d = d;
        const auto kept_active = active_cached_block;
        const auto kept_executing = executing_cell;
        const auto kept_start = cached_block_start_eip;
        const auto kept_index = cached_cell_index, kept_offset = cached_cell_offset;
        const auto kept_settled = cached_chain_settled_cycles;
        const auto kept_burst = native_burst_ci_cell;
        const auto kept_validation = native_dispatch_validation_owner;
        while (a.waiting() && !stop(context)) {
            const look_ahead::place p = a.list[a.at++];
            u32 first, last;
            d.fetch_phys_valid = false;
            if (!probe_translate_fetch(p.linear, first) || !probe_translate_fetch(p.linear + 15, last) || !ram_at(first, 1) ||
                !ram_at(last, 1) || code_check_at(first) != p.check) {
                a.later.push_back(p);
                continue;
            }
            a.done.emplace(look_ahead::key(p), p.frame);
            regs.EIP = p.linear - segd[SEG_CS].base;
            begin_cached_block();
            if (!pending_decode_block) {
                a.known++;
                continue;
            }
            compile_pending_cached_block();
            if (!active_cached_block || active_cached_block->cells.empty()) continue;
            if (native_state && active_cached_block->native_family) native_note_entry(*active_cached_block);
            a.made++;
        }
        pending_decode_block = nullptr;
        discard_pending_persistent_block();
        regs.EIP = kept_eip;
        d = kept_d;
        active_cached_block = kept_active;
        executing_cell = kept_executing;
        cached_block_start_eip = kept_start;
        cached_cell_index = kept_index;
        cached_cell_offset = kept_offset;
        cached_chain_settled_cycles = kept_settled;
        native_burst_ci_cell = kept_burst;
        native_dispatch_validation_owner = kept_validation;
        a.making = false;
    }
}
