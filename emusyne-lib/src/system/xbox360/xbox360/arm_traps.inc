void core::arm_traps() {
    if (!trap_count) {
        const char *e = test_env("XBOX360_TRAP");
        trap_from = std::strtoull(e, nullptr, 0);
        for (const char *p = std::strchr(e, ','); p && trap_count < TRAPS; p = std::strchr(p + 1, ','))
            trap_sites[trap_count++].ea = std::strtoull(p + 1, nullptr, 16);
    }
    if (frames < trap_from) return;
    PPC::core *was = running;
    if (!tls_cpu) running = &threads[0];
    if (!(cpu().regs.msr & PPC::MSR_IR)) return void(running = was); // (its addresses are RAM's now: another frame's end)
    for (u32 n = 0; n < trap_count; ++n) {
        trap_site &s = trap_sites[n];
        const u32 call = PPC::HOST_CALL | (TRAP_CALL_BASE + n);
        if (s.armed) {
            // Still ours? A load may have written the image over it, or another program's page may be there now.
            const u8 *q = ram + s.physical;
            const translation now = translate(s.ea, access::fetch);
            const bool moved = now.what == translation::kind::ram && now.physical != s.physical;
            if (!moved && (u32{q[0]} << 24 | u32{q[1]} << 16 | u32{q[2]} << 8 | q[3]) == call) continue;
            s.armed = false;
        }
        const translation t = translate(s.ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        u8 *p = ram + t.physical;
        const u32 there = u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
        if (!there) continue;
        s.physical = t.physical;
        if (there == call) {
            s.armed = true;
            continue;
        }
        s.displaced = there;
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        s.armed = true;
        char text[64];
        PPC::disassemble(s.displaced, s.ea, text, sizeof text);
        std::fprintf(stderr, "[xbox360] trap %u armed at %08llx (physical %08llx, displaced: %s) frame %llu\n", n, static_cast<unsigned long long>(s.ea),
                     static_cast<unsigned long long>(t.physical), text, static_cast<unsigned long long>(frames));
    }
    running = was;
}
