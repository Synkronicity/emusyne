// Real time (XBOX360_PROMPT_INTERRUPTS=0 turns it off): Direct3D's interrupt handshake not held for
// the host's GPU (Xenia's way). The scratch registers' writebacks land in RAM at once and an INTERRUPT is
// raised as the CP reaches it, not once the renderer has done the work before it: what that work
// read the CP captured as it recorded it, so only its writes into RAM (resolves, fences) come later,
// and the fences (EVENT_WRITE, MEM_WRITE) still wait for it.
bool core::prompt_interrupts() const {
    static const bool prompt = [] {
        const char *v = test_env("XBOX360_PROMPT_INTERRUPTS");
        return !v || v[0] != '0';
    }();
    return prompt && async_resolves.load(std::memory_order_relaxed);
}

bool core::ram_write(u32 address, u32 value, char *why, size_t why_size, bool now) {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    if (keep_resolves && any_page_kept(at, u64{at} + 4))
        for (const auto &p : pending)
            if (p.kept && at < p.end && at + 4 > p.begin) {
                if (!release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 4)) return false;
                break;
            }
    // A write the CPU can see comes after the resolves before it, as the GPU's fences do: in real
    // time handed to the renderer to make once they are done, else made once they are.
    // XBOX360_RPTR_LATE=1 (a bisecting aid): the read pointer's writeback too, as fences are (else at
    // once: the CP's progress, not the GPU's work).
    static const bool rptr_late = test_env("XBOX360_RPTR_LATE") != nullptr;
    if ((address != rb_rptr_addr || rptr_late) && jobs_unsettled && !now) {
        // XBOX360_FENCES_AFTER_ALL=1: after every job handed over (as before 2026-12-14), else only after the
        // jobs that write RAM themselves (data_job): what a CPU can see of the GPU's work before it. Draws
        // into EDRAM it cannot see, and their inputs were copied as they were recorded. Far Cry 3 writes
        // ~2,100 such words a second and calls back after them ~170 times; each waited for every draw
        // before it, 3.5 ms.
        static const bool after_all = test_env("XBOX360_FENCES_AFTER_ALL") && test_env("XBOX360_FENCES_AFTER_ALL")[0] == '1';
        if (!after_all && async_resolves.load(std::memory_order_relaxed) && renderer.finished) {
            const u32 word = gpu_swap(value, address);
            if (batch_resolves || zpd_unhanded || batch_writes_ram()) {
                if (fence_can_wait()) {
                    late_writes.push_back({0, at, word}); // (its job's number once the batch goes: flush_batch)
                    if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                    else deferred_overflow = true;
                    return true;
                }
                flush_batch(3);
            }
            if (late_writes.empty() && (!data_job || renderer.finished(renderer.context, data_job))) {
                // None pending: made now (below).
            } else {
                if (draw_trace && tracing.load(std::memory_order_relaxed))
                    std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the GPU's writes into RAM)\n", address, value);
                late_writes.push_back({data_job, at, word});
                ram_job = std::max(ram_job, data_job), ram_job_kind = data_job_kind;
                if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                else deferred_overflow = true;
                return true;
            }
        } else if (async_resolves.load(std::memory_order_relaxed) && renderer.write_later) {
            if (draw_trace && tracing.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the renderer)\n", address, value);
            // After the batch being recorded, whose resolves and query writes come before it.
            if (batch_resolves || zpd_unhanded) flush_batch(3);
            u64 w0, w1;
            w0 = emu_rdtsc();
            pending_job = renderer.write_later(renderer.context, at, gpu_swap(value, address));
            renderer_writes_later = true;
            handed_job = std::max(handed_job, pending_job);
            ram_job = sync_job = pending_job, ram_job_kind = sync_job_kind = 4;
            if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = gpu_swap(value, address);
            else deferred_overflow = true; // too many to list: any poll waits
            w1 = emu_rdtsc();
            renderer_ticks.fetch_add(w1 - w0, std::memory_order_relaxed);
            renderer_calls[2].fetch_add(1, std::memory_order_relaxed);
            renderer_call_ticks[2].fetch_add(w1 - w0, std::memory_order_relaxed);
            return true;
        } else if (!settle_pending("a CPU-visible write", why, why_size)) return false;
    }
    // XBOX360_RESOLVE_TRACE=2: the CPU-visible writes packets make (not the read pointer's).
    if (draw_trace && address != rb_rptr_addr && tracing.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos cp] memory write %08x = %08x\n", address, value);
    const u32 v = gpu_swap(value, address);
    u8 *p = port.ram + at;
    for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
    written_counts[address == rb_rptr_addr ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    if (port.memory_written && !quiet_writes) port.memory_written(port.context);
    return true;
}

void core::write_back_rptr() {
    if ((rb_cntl & REG::CNTL_NO_UPDATE) || !rb_rptr_addr) return;
    char why[160];
    if (!ram_write(rb_rptr_addr, rptr, why, sizeof why)) {
        report_unmodelled("xenos CP", "the read pointer's writeback address is outside RAM: not written", rb_rptr_addr);
        return;
    }
    report_unmodelled("xenos CP", "read pointer written back where the CP stops (RB_BLKSZ's cadence not modelled)");
}
