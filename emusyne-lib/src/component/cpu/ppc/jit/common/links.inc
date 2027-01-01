bool can_link() { return g_jit_guards.code_writable; }

void put_before_code(native_block &b, u8 *mem) {
    const u64 header[2] = {b.ea, reinterpret_cast<u64>(&b)};
    std::memcpy(mem, header, 16);
    b.rec = new (mem + 16) native_block::p_record;
    b.rec->entry = b.code;
    b.rec->p[0] = code_tag(b.physical, b.sf);
}

void set_cells(native_block &b, const void *cells) {
    // (A word of data before the code. Where code memory is writable as it is, the VM's, nothing more: made executable again it had the
    // whole block's instruction cache invalidated a second time, under the engine's lock.)
    if (can_link()) return __atomic_store_n(&b.rec->cells, cells, __ATOMIC_RELEASE);
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (alloc && alloc->mem_protect) alloc->mem_protect(b.allocation, b.allocation_bytes, PROT_WRITE_EXEC, alloc->user_data);
    b.rec->cells = cells;
    if (alloc && alloc->mem_protect) alloc->mem_protect(b.allocation, b.allocation_bytes, PROT_READ_EXEC, alloc->user_data);
}

bool place_code(native_block &b, const void *code, size_t bytes) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !bytes) return false;
    const size_t total = BEFORE_CODE + bytes;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(total, alloc, b.first);
    }
    if (!mem) return false;
    b.allocation = mem;
    b.allocation_bytes = static_cast<u32>(total);
    b.code = mem + BEFORE_CODE;
    b.code_bytes = static_cast<u32>(bytes);
    // Writable first: MIR's own code allocation may have left this thread's MAP_JIT pages
    // execute-only (a host process's code memory, as the Xenia harness's).
    if (alloc->mem_protect) alloc->mem_protect(mem, total, PROT_WRITE_EXEC, alloc->user_data);
    put_before_code(b, mem);
    std::memcpy(b.code, code, bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, total, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + total));
    return true;
}

bool lead_on(native_block &from, const native_block &to, bool leave) {
    // At its start, and past the guard, where links enter: each an instruction of 8 bytes or more, on 8 bytes of its own, so that
    // a thread runs either it or the jump.
    for (const u32 offset : {0u, 16u}) {
        u8 *const at = from.code + offset;
        const i64 distance = reinterpret_cast<i64>(leave && !offset ? from.code + from.spent : to.code) - reinterpret_cast<i64>(at + 5);
        if (distance != static_cast<i32>(distance) || reinterpret_cast<u64>(at) & 7) return false;
        const u64 jump = 0xe9ull | u64{static_cast<u32>(static_cast<i32>(distance))} << 8 | 0x001f0full << 40;
        __atomic_store_n(reinterpret_cast<u64 *>(at), jump, __ATOMIC_RELEASE);
    }
    return true;
}

bool link(native_block &b, u32 offset, const native_block &to) {
    static const bool dry = test_env("XBOX360_JIT_LINK_DRY") != nullptr;
    if (dry) return false;
    // Where to enter. Exact: always past the budget's load (live in x15); the guard skipped where
    // the source runs only in contexts the target's guard passes (its class at least the target's:
    // FP 1, VMX 2). Free running: always past the count's reset (live in x15); a forward link past
    // the guard too where it is covered so; a backward one at the guard, so every cycle of links has
    // one (time to exit). Layouts never mix. A MIR block's prologue is this layout too, less the
    // cycle tally's count (none links there).
    if (b.free_layout != to.free_layout) return false;
    if (b.keyed != to.keyed) return false; // (an exit without a key leaves the PC to the block it enters: dispatch)
    if (cycle_tally && (b.mir || to.mir)) return false;
    if (b.x64 && (offset & native_block::link::NOTE)) { // (entered as by the aperture: from its start)
        u8 *const at = b.code + (offset & ~native_block::link::NOTE);
        const i64 distance = reinterpret_cast<i64>(to.code) - reinterpret_cast<i64>(at + 4);
        if (distance != static_cast<i32>(distance)) return false;
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(distance), __ATOMIC_RELEASE);
        return true;
    }
    const bool covered = (b.page & to.page) == to.page;
    // The prologue's sizes: AArch64's words; a MIR block's on x86-64 its own (mir_prologue_*).
    const u32 budget_bytes = to.mir ? mir_prologue_budget_bytes() : 4, guard_bytes = to.mir ? word_kicks && to.free_layout ? to.guard_bytes : mir_prologue_guard_bytes(to.free_layout) : 4;
    u32 skip;
    if (!to.free_layout) skip = to.guarded && covered ? budget_bytes + guard_bytes : budget_bytes;
    else skip = (to.entry_guard && to.ea > b.ea && covered ? guard_bytes : 0) + (cycle_tally ? 4 : 0);
    const u8 *target = to.code + skip;
    // An x86-64 tier's exit: its jmp's displacement, written whole (an aligned word).
    if (b.x64) {
        u8 *const at = b.code + offset;
        const i64 distance = reinterpret_cast<i64>(target) - reinterpret_cast<i64>(at + 4);
        if (distance != static_cast<i32>(distance)) return false;
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(distance), __ATOMIC_RELEASE);
        return true;
    }
    // A MIR block's exit jumps to what its link word holds.
    if (b.mir) {
        if (!b.link_words) return false;
        __atomic_store_n(&b.link_words[offset], reinterpret_cast<u64>(target), __ATOMIC_RELEASE);
        return true;
    }
    u32 *slot = reinterpret_cast<u32 *>(b.code) + offset;
    const i64 delta = (reinterpret_cast<i64>(target) - reinterpret_cast<i64>(slot)) / 4;
    if (delta < -(1 << 25) || delta >= (1 << 25)) return false;
    __atomic_store_n(slot, 0x14000000u | (static_cast<u32>(delta) & 0x3ffffff), __ATOMIC_RELEASE);
    __builtin___clear_cache(reinterpret_cast<char *>(slot), reinterpret_cast<char *>(slot + 1));
    return true;
}

void unlink(native_block &b, u32 offset) {
    if (b.x64 && (offset & native_block::link::NOTE)) {
        u8 *const at = b.code + (offset & ~native_block::link::NOTE);
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(static_cast<const u8 *>(by_table_stub()) - (at + 4)), __ATOMIC_RELEASE);
    } else if (b.x64) __atomic_store_n(reinterpret_cast<i32 *>(b.code + offset), 0, __ATOMIC_RELEASE);
    else if (b.mir) {
        if (b.link_words) __atomic_store_n(&b.link_words[offset], u64{0}, __ATOMIC_RELEASE);
    } else {
        u32 *const slot = reinterpret_cast<u32 *>(b.code) + offset;
        __atomic_store_n(slot, 0x14000000u | ((b.way_out - offset) & 0x3ffffff), __ATOMIC_RELEASE); // b, to the way through the aperture
        __builtin___clear_cache(reinterpret_cast<char *>(slot), reinterpret_cast<char *>(slot + 1));
    }
}
