// The graphics interrupt (the display's vertical blank): the Xenos bridge's graphics routing
// (+0x104004C, the kernel's code 0x42: bit 31 on, the target threads' mask in bits 8-13, the vector
// divided by 4 in bits 0-5; 1888's 0x80000496, vector 0x58 at thread 2, its handler 0x8009DAC0).
bool core::graphics_interrupt(char *why, size_t why_size) {
    u32 route = 0;
    // Not yet written, the routing reads as power-on 0 (inferred), its enable off.
    xenos_bridge.peek(0x104004c, route);
    if (!(route >> 31)) {
        // The routing's enable (bit 31) off: the interrupt goes nowhere. Free running, the kernel's
        // mask and routing writes and a vertical blank can meet in any order; taking turns, they
        // never did.
        report_unmodelled("xbox360 Xenos", "the graphics interrupt raised while its routing (+0x104004C) is disabled or not yet written: dropped (inferred: bit 31 its enable, 0 at power-on)");
        return true;
    }
    interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    return true;
}

// Xenos's command processor interrupting the CPUs an INTERRUPT packet names (a bit per hardware
// thread): each through its own XPS routing on the Xenos bridge (+0x1040058 + 4n, the kernel's code
// 0x45 + n: bit 31 on, the target threads' mask in bits 8-13, the vector divided by 4 in bits 0-5;
// 1888's are vector 0x54 at thread n). The 1888 kernel connects its per-CPU handler there
// (0x8009DC50, from 0x800DE8AC), whose DPC calls Direct3D's callback with source 1 (the command
// stream's); its graphics handler (0x8009DAC0, vector 0x58 on thread 2, +0x104004C) calls it with 0.
bool core::gpu_interrupt(u32 cpu_mask, char *why, size_t why_size) {
    for (u32 n = 0; n < 6; ++n) {
        if (!(cpu_mask & (1u << n))) continue;
        u32 route = 0;
        if (!xenos_bridge.peek(0x1040058 + 4 * n, route) || !(route >> 31)) {
            std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) to thread %u, whose XPS interrupt is not routed (+0x%x %08x)", cpu_mask, n,
                          0x1040058 + 4 * n, route);
            return false;
        }
        interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    }
    report_unmodelled("xbox360 Xenos", "the command processor's INTERRUPT: each named thread's XPS routing (+0x1040058 + 4n) raised");
    return true;
}
