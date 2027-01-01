// The display's events due at the timeline's time (gpu_thread: on the clock's thread, as each comes, none behind the GPU).
bool core::clock_display(bool ahead) {
    const u64 before = xenos_gpu.vblanks, unseen = xenos_gpu.vblanks_unseen;
    char why[200];
    if (!xenos_gpu.display_events(ahead ? rt_machine_at(host_clock.counter()) : machine_cycles, why, sizeof why, ahead)) {
        if (ahead) {
            // (Nothing fails there today; if something comes to, the event is used up: said once.)
            static bool said = false;
            if (!said) said = true, std::fprintf(stderr, "[xbox360] a display event sent ahead of the machine's lock failed, and is not sent again: %s\n", why);
            return false;
        }
        cpu().stop("%s", why);
        return false;
    }
    if (xenos_gpu.vblanks != before) {
        blanks_ahead += ahead;
        const u64 real = rt_machine_at(host_clock.counter());
        // The field this blank leads into: when its picture is to be seen, the grid the window paces to.
        if (auto *grid = xenos_gpu.cp.renderer.field_due) {
            flip_catcher::field f{};
            u64 due = 0;
            if (pictures_at_flip() && xenos_gpu.field_at(xenos_gpu.vblank_at, f)) {
                const std::lock_guard held(catcher_lock);
                due = steady_at(catcher.soft(f));
            }
            grid->store(due, std::memory_order_relaxed);
        }
        late_blank.note(real > xenos_gpu.vblank_at ? real - xenos_gpu.vblank_at : 0, frames);
        // XBOX360_VBLANK_LOG=1: when each was due and went out, in ms of the machine's and the host's clock.
        static const bool log = test_env("XBOX360_VBLANK_LOG") != nullptr;
        // One raised with the last not acknowledged: where the thread that takes them (2) stands.
        if (log && xenos_gpu.vblanks_unseen != unseen) {
            const PPC::core &c = threads[2];
            std::fprintf(stderr, "[vblank unseen] %llu: thread 2 pc %08llx lr %08llx EE %d, priority %02llx pending %08x, where %u, parked %d, in a GPU wait %.2f ms, frame %llu\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                         static_cast<unsigned long long>(c.regs.lr & 0xffffffff), (c.regs.msr & PPC::MSR_EE) ? 1 : 0,
                         static_cast<unsigned long long>(IIC::priority(iic.blocks[2])), IIC::pending(iic.blocks[2]),
                         free_where[2].load(std::memory_order_relaxed), free_parked[2] ? 1 : 0,
                         pause_from[2].load() ? static_cast<double>(host_clock.counter() - pause_from[2].load()) * 1e3 / host_clock.counter_hz : 0.0,
                         static_cast<unsigned long long>(frames));
        }
        if (log) std::fprintf(stderr, "[vblank] %llu due %.5f out %.5f\n", static_cast<unsigned long long>(xenos_gpu.vblanks), xenos_gpu.vblank_at / 3.2e6, real / 3.2e6);
        static const bool trail = log && test_env("XBOX360_VBLANK_LOG")[0] == '2';
        if (trail && real > xenos_gpu.vblank_at + CLOCK_PERIOD) {
            const blank_trail &b = blank_trail_now;
            const u64 due = rt_counter_at(xenos_gpu.vblank_at), now = host_clock.counter();
            const auto ms = [&](u64 at) { return (static_cast<double>(at) - static_cast<double>(due)) * 1e3 / static_cast<double>(host_clock.counter_hz); };
            std::fprintf(stderr, "[late blank] %llu frame %llu: out %.2f ms late; the device thread: asked to wake at %+.2f ms, its step before did other work "
                                 "from %+.2f to %+.2f, it rose at %+.2f, had the machine's lock at %+.2f (the holder before: %d, where %u), raised the blank at %+.2f\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(frames), ms(now), b.asked ? ms(b.asked) : 0.0, ms(b.tail_from),
                         ms(b.tail_to), ms(b.rose), ms(b.got), b.owner, b.owner_where, ms(now));
            if (b.ahead_seen)
                std::fprintf(stderr, "[late blank]   while it waited for the lock a display event was due at %+.2f (the due time it saw %+.2f), its sending returned at %+.2f, "
                                     "the blanks then %llu\n", ms(b.ahead_seen), ms(rt_counter_at(b.ahead_due)), ms(b.ahead_done), static_cast<unsigned long long>(b.ahead_blanks));
            std::fprintf(stderr, "[late blank]   that other work: late interrupts to %+.2f, the round's waits to %+.2f, audio to %+.2f, the dropped blocks to %+.2f; "
                                 "the lock's holder took it at code %llx (this function at %llx)\n", ms(b.tail_parts[0]), ms(b.tail_parts[1]), ms(b.tail_parts[2]), ms(b.tail_to),
                         static_cast<unsigned long long>(b.owner_pc), static_cast<unsigned long long>(reinterpret_cast<u64>(+[] {})));
        }
    }
    return true;
}
