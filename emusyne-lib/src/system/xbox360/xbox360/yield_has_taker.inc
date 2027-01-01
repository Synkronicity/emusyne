// Whether the 17559 kernel has another thread to run on this hardware thread's processor now: one standing as its next,
// or one ready at the running thread's priority, which NtYieldExecution or a zero-length delay switches to. The
// processor's block is r13; its queues' block at +0x100: +0 the running thread, +4 the next, +0x60 the priorities with
// ready threads; a thread's priority its byte at +0x70. Anything unreadable counts as a taker (no park).
bool core::yield_has_taker(const PPC::core &c) {
    if (!ram) return true;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea & ~3ull, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        const u8 *p = ram + t.physical;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    const u64 queues = static_cast<u32>(c.regs.gpr[13]) + 0x100;
    u32 running = 0, next = 0, ready = 0, at_priority = 0;
    if (!word(queues, running) || !word(queues + 4, next) || !word(queues + 0x60, ready) || !running) return true;
    if (next) return true;
    if (!word(running + 0x70, at_priority)) return true;
    const u32 priority = (at_priority >> (8 * (3 - ((running + 0x70) & 3)))) & 0xff;
    return priority >= 32 || ((ready >> priority) & 1);
}
