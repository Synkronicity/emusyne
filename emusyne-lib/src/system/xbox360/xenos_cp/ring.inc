bool core::run(char *why, size_t why_size) {
    // For the frontend's and the slow pictures' lines: its time, what it waits for the renderer in it counted in renderer_ticks.
    struct run_timer {
        std::atomic<u64> &total;
        u64 from;
        static u64 now() {
            u64 t;
            t = emu_rdtsc();
            return t;
        }
        ~run_timer() { total.fetch_add(now() - from, std::memory_order_relaxed); }
    } timed{run_ticks, run_timer::now()};
    // A session of the RAM write log, opened by the run's first texture (texture_index::session,
    // capture): the pages written since the last folded in then, those its textures were read from
    // armed at the run's end. A run that reads no texture (a held ring's poll) opens none. Without
    // the log, textures hashed in the last run may have been written since: hashed again.
    struct log_session {
        texture_index &t;
        ~log_session() {
            if (t.session_open) jsm::g_ram_write_log.end_session();
            t.session_open = false;
        }
    } session{textures};
    textures.blocks = renderer.keeps_blocks;
    textures.pictures_shown(flips.load(std::memory_order_acquire), front_resolves.load(std::memory_order_acquire));

    if (!jsm::g_ram_write_log.active()) textures.forget_reads();
    if ((!late_interrupts.empty() || !late_writes.empty()) && !raise_late(why, why_size)) return false;
    if (halted()) {
        report_unmodelled("xenos CP", "the ring written while the micro-engine is halted (CP_ME_CNTL bit 28): held");
        return true;
    }
    if (!rb_base) {
        std::snprintf(why, why_size, "Xenos CP: the ring run with no CP_RB_BASE");
        return false;
    }
    if (ib_held) {
        bool held = false;
        stream s = held_ib;
        ib_held = false;
        if (!run_indirect(s, held, why, why_size)) return false;
        if (held) {
            waiting = true;
            return true;
        }
    }
    stream s{rb_base, ring_dwords(), rptr, wptr, (rb_cntl >> 16) & 3, true, words_of(rb_base, ring_dwords())};
    while (s.at != s.end) {
        const u32 start = s.at;
        bool held = false;
        if (!packet(s, held, why, why_size)) {
            rptr = start;
            return false;
        }
        if (held) {
            waiting = true;
            // Held in an indirect buffer: the ring goes on past the packet that called it, and
            // the buffer resumes first. Held in the ring: the wait is read again.
            if (ib_held) rptr = s.at;
            break;
        }
        rptr = s.at;
    }
    // Query writes go to the renderer now, not with the next full batch: the CPU may be waiting
    // for them with nothing more on the ring.
    if (zpd_unhanded) flush_batch(4);
    write_back_rptr();
    return true;
}

bool core::indirect(u32 address, u32 dwords, bool &held, char *why, size_t why_size) {
    if (address & 3)
        report_unmodelled("xenos CP", "an indirect buffer's address with low bits set (an endian mode?): its words swapped as the ring's", address & 3);
    stream s{address & ~3u, 0, 0, dwords, (rb_cntl >> 16) & 3, false, words_of(address & ~3u, dwords)};
    return run_indirect(s, held, why, why_size);
}

bool core::run_indirect(stream &s, bool &held, char *why, size_t why_size) {
    while (s.at != s.end) {
        const u32 start = s.at;
        if (!packet(s, held, why, why_size)) {
            return false;
        }
        if (held) {
            if (ib_held) {
                // Held in a buffer inside this one: this one's rest would be lost.
                    std::snprintf(why, why_size, "Xenos CP: a WAIT_REG_MEM waits in an indirect buffer two deep (%08x): resuming there is not modelled", s.base);
                return false;
            }
            s.at = start;
            held_ib = s;
            ib_held = true;
            report_unmodelled("xenos CP", "a WAIT_REG_MEM holds an indirect buffer (resumed before the ring)");
            break;
        }
    }
    return true;
}

bool core::packet(stream &s, bool &held, char *why, size_t why_size) {
    u32 header = 0;
    if (!read(s, header, why, why_size)) return false;
    // A zero word: Xenia skips it as one word; Direct3D pads with them.
    if (header == 0) return true;
    watching_opcode = 0x100; // (a type-3 packet's own opcode below)
    switch (header >> 30) {
        case 0: {
            const u32 count = ((header >> 16) & 0x3fff) + 1, base = header & 0x7fff;
            const bool one = header & 0x8000;
            if (left(s) < count) {
                std::snprintf(why, why_size, "Xenos CP: a type-0 packet (%08x) of %u words with %u left", header, count, left(s));
                return false;
            }
            if (!one) return write_registers(s, base, count, why, why_size);
            for (u32 n = 0; n < count; ++n) {
                u32 v = 0;
                if (!read(s, v, why, why_size) || !write_register(base, v, why, why_size)) return false;
            }
            return true;
        }
        case 1: {
            u32 a = 0, b = 0;
            return read(s, a, why, why_size) && read(s, b, why, why_size) && write_register(header & 0x7ff, a, why, why_size) &&
                   write_register((header >> 11) & 0x7ff, b, why, why_size);
        }
        case 2: return true;
        default: return type3(s, header, held, why, why_size);
    }
}
