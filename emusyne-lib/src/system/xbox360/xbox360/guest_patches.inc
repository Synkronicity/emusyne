// The guest patches (xbox360_patches.h), each once its expected words hold and the boot chain has
// handed over: before that the hypervisor and kernel in RAM are CD's base image, which an update's CF
// hashes byte for byte (CF 5766 at 0x3C0638: SHA-1 of RAM from 0, against the hash CG carries) and
// refuses where a patch has changed it.
void core::apply_guest_patches() {
    if (!ram || !chain_done) return;
    const auto &list = guest_patches();
    const auto word = [&](u32 at) { return u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3]; };
    for (size_t n = 0; n < list.size(); ++n) {
        if (guest_patched >> n & 1) continue;
        const guest_patch &p = list[n];
        if (p.virtual_addresses) {
            // Translated as thread 0's code sees them; tried again later where any does not translate yet.
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            guest_patch at = p;
            bool mapped = true;
            for (auto *side : {&at.expect, &at.write})
                for (auto &[a, value] : *side) {
                    const translation t = translate(a, access::fetch);
                    if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) mapped = false;
                    else a = static_cast<u32>(t.physical);
                }
            running = was;
            if (!mapped) continue;
            bool holds = true;
            for (const auto &[a, value] : at.expect) holds = holds && word(a) == value;
            if (!holds) continue;
            for (const auto &[a, value] : at.write)
                for (u32 i = 0; i < 4; ++i) ram[a + i] = static_cast<u8>(value >> (24 - 8 * i));
            for (const auto &[a, value] : at.write) {
                ci.invalidate_page(a >> 12);
            }
            guest_patched |= u64{1} << n;
            report_unmodelled(p.component, p.report);
            continue;
        }
        if (host_calls_off && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return (w.second >> 26) == (PPC::HOST_CALL >> 26); }))
            continue;
        // The yield's patch only where it can act: real time, XBOX360_YIELD_US set or the poll park on.
        if ((!yield_ticks || (yield_by_default && !core_mode)) && !poll_park &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::delay_yield); }))
            continue;
        // (Written once free running has begun, the kernel's image in RAM before that. With three host threads the thread's
        // turns pass it by for the wait: free_turn's yield park.)
        if ((!yield_now_ticks || !free_running.load(std::memory_order_acquire) || (yield_now_by_default && !core_mode)) &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::yield_now); }))
            continue;
        // The halt report in real time only (the fixed clock's code and state hashes unchanged).
        if (!halt_report && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::halt_all); }))
            continue;
        bool holds = true;
        for (const auto &[at, value] : p.expect) holds = holds && word(at) == value;
        if (!holds) continue;
        for (const auto &[at, value] : p.write)
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        if (p.code) {
            u32 last = ~0u;
            for (const auto &[at, value] : p.write) {
                if (at >> 12 == last) continue;
                last = at >> 12;
                ci.invalidate_page(last);
            }
        }
        guest_patched |= u64{1} << n;
        report_unmodelled(p.component, p.report);
    }
}
