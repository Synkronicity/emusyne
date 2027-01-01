bool core::hand_over(bool settle, char *why, size_t why_size) {
    // A batch holding resolves (XBOX360_RESOLVE_BATCH) goes as flush_batch hands it: its job is
    // the one the next wait waits for.
    u64 job;
    if (batch_resolves || zpd_unhanded) {
        flush_batch(7);
        job = pending_job;
    } else {
        job = renderer.flush(renderer.context, commands);
        handed_job = std::max(handed_job, job);
        commands.clear();
    }
    if (!settle) return true;
    return renderer.settle(renderer.context, job, port.ram, port.ram_size, why, why_size);
}
