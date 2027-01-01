bool core::write_register(u32 index, u32 value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet writes register %04x (%08x), past the register file", index, value);
        return false;
    }
    // The context and the constants (most of a ring's writes): kept, once each has been reported (below).
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    if (index >= render_command::CONTEXT_BASE && !watched && written_reported[index]) {
        file[index] = value;
        if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u); // (as below)
        return true;
    }
    // XBOX360_REG_WATCH=first,last[,from frame] (hex register indices): each write into that range, with
    // the frame and the packet writing it (its opcode; 0x100 a type-0 register write), the first 4,000.
    static u32 watch_first = 1, watch_last = 0;
    static unsigned long long watch_from = 0;
    static long watch_left = [] {
        const char *e = test_env("XBOX360_REG_WATCH");
        if (!e) return 0L;
        if (std::sscanf(e, "%x,%x,%llu", &watch_first, &watch_last, &watch_from) < 2) watch_last = watch_first;
        return 4000L;
    }();
    if (watch_left > 0 && index >= watch_first && index <= watch_last && frame.load(std::memory_order_relaxed) >= watch_from) {
        --watch_left;
        std::fprintf(stderr, "[xenos reg watch] frame %llu: %04x = %08x (%g) by packet %02x\n",
                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), index, value, std::bit_cast<float>(value), watching_opcode);
    }
    if (port.board_register) {
        // XBOX360_DISPLAY_TRACE=1: a display register written from the ring (a swap's flip, the
        // display's lookup table), with what the CP held.
        static const bool display_trace = test_env("XBOX360_DISPLAY_TRACE") != nullptr;
        if (display_trace && index >= REG::DISPLAY_FIRST && index < REG::DISPLAY_END)
            std::fprintf(stderr, "[xenos cp] display register +0x%04x = %08x from the ring (frame %llu), %zu commands held, %u resolves\n",
                         index * 4, value, static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), commands.size(),
                         resolves_held);
        bool handled = false;
        if (!port.board_register(port.context, index, true, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    static const bool packet_trace = test_env("XBOX360_RESOLVE_TRACE") && test_env("XBOX360_RESOLVE_TRACE")[0] == '3';
    if (packet_trace && tracing.load(std::memory_order_relaxed) && ((index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) || index == 0x5c8))
        std::fprintf(stderr, "[xenos cp] %.3f ms register %04x = %08x\n", trace_ms(), index, value);
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        file[index] = value;
        const u32 n = index - REG::SCRATCH_REG0;
        // Written back where SCRATCH_UMSK has its bit (Xenia: big-endian, whatever SCRATCH_ADDR's low bits).
        if (scratch_umsk & (1u << n)) return ram_write(((scratch_addr & ~3u) + 4 * n) | 2, value, why, why_size, prompt_interrupts());
        return true;
    }
    switch (index) {
        case REG::CP_CPU_INT_ACK:
            // Direct3D's stream acknowledges its own INTERRUPT right after it, the XPS line
            // already raised.
            cpu_int_status &= ~value;
            note_int('A', value);
            return true;
        case REG::COHER_STATUS_HOST:
            // A coherency request (Direct3D waits on bit 31 after it). No GPU caches are modelled:
            // done at once.
            file[index] = value & 0x7fffffffu;
            report_unmodelled("xenos CP", "a coherency request (COHER_STATUS_HOST): done at once, no GPU caches modelled", value);
            return true;
        case REG::SCRATCH_UMSK:
        case REG::SCRATCH_ADDR:
            // Direct3D sets the scratch writeback through the ring (1888's bootanim).
            (index == REG::SCRATCH_UMSK ? scratch_umsk : scratch_addr) = value;
            return true;
        case REG::CP_RB_BASE: case REG::CP_RB_CNTL: case REG::CP_RB_RPTR_ADDR: case REG::CP_RB_RPTR:
        case REG::CP_RB_WPTR: case REG::CP_RB_WPTR_DELAY: case REG::CP_RB_RPTR_WR: case REG::CP_ME_CNTL:
            std::snprintf(why, why_size, "Xenos CP: a packet writes the CP's own register %04x (%08x)", index, value);
            return false;
    }
    file[index] = value;
    if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u);
    if (!written_reported[index]) {
        written_reported[index] = true;
        report_unmodelled("xenos CP", "a register written by a packet: kept in the register file (by index)", index);
    }
    return true;
}

bool core::read_register(u32 index, u32 &value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet reads register %04x, past the register file", index);
        return false;
    }
    if (port.board_register) {
        bool handled = false;
        if (!port.board_register(port.context, index, false, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    bool handled = false;
    if (!mmio(index, false, value, handled, why, why_size)) return false;
    if (!handled) value = file[index];
    return true;
}
