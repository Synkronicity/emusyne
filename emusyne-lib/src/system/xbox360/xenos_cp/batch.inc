bool core::batch_has_sync() const {
    return std::any_of(commands.begin(), commands.end(), [](const render_command &c) {
        return (c.what == render_command::kind::resolve && !c.keep) || (c.what == render_command::kind::memory_export && !c.keep);
    });
}

bool core::batch_writes_ram() const {
    return !commands.queries.empty() || batch_has_sync();
}

bool core::batch_full() const {
    // A batch ends the pass open at its end: the targets written out, and read back in by the next. Red Dead Redemption's
    // pictures of ~3,700 draws, cut each 256, had ~27 such ends (its scene's target alone 12 MB each way). So where the
    // renderer has work waiting (the last batch not recorded yet, or the GPU two behind) the commands are gathered on, up to
    // XBOX360_BATCH_MOST (1,024, the most a batch holds; 256: as before 2026-12-16).
    static const size_t most = [] {
        const char *e = test_env("XBOX360_BATCH_MOST");
        return e ? std::clamp<size_t>(std::strtoul(e, nullptr, 0), 256, 1024) : size_t{1024};
    }();
    const size_t n = commands.size();
    if (commands.queries.size() >= 4 * most) return true;
    if (n < 256 || (n < most && n % 256)) return false;
    return n >= most || !renderer_behind();
}

bool core::renderer_behind() const {
    if (!renderer.recorded || !renderer.finished || !handed_job) return false;
    return !renderer.recorded(renderer.context, handed_job) || (handed_job > 1 && !renderer.finished(renderer.context, handed_job - 1));
}

// A fence's word after nothing in the batch being recorded but queries' results, while the renderer has work waiting: it need not
// end the batch, which would only wait behind the others. (Saints Row: Gat out of Hell writes ~30 such words a picture among its
// queries: ~36 batches a picture, each with its passes' ends.) XBOX360_HOLD_FENCES=0 (a test's): each ends its batch.
bool core::fence_can_wait() const {
    static const bool off = test_env("XBOX360_HOLD_FENCES") && test_env("XBOX360_HOLD_FENCES")[0] == '0';
    return !off && !batch_resolves && commands.size() < 512 && !batch_has_sync() && renderer_behind();
}
