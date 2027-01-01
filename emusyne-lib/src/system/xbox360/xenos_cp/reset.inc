// (A replay's command processor is never reset: it asks for this itself.)
void core::read_keep_budget() {
    keep_budget = u64{test_env("XBOX360_KEEP_MB") ? static_cast<u64>(std::strtoull(test_env("XBOX360_KEEP_MB"), nullptr, 10)) : 256} << 20;
}

void core::reset() {
    file.fill(0);
    rb_base = rb_cntl = rb_rptr_addr = rb_wptr_delay = rptr = wptr = rb_rptr_wr = 0;
    me_cntl = REG::ME_CNTL_HALT;
    scratch_umsk = scratch_addr = 0;
    cpu_int_status = cpu_int_cntl = 0;
    bin_mask = bin_select = ~0ull;
    // Resolves kept on the GPU: into RAM, as the hardware's RAM holds them through a reset (and
    // the renderer's copies let go, so none stands for RAM after it).
    if (renderer.release_kept) {
        char failed[200] = {};
        u32 b = 0, e = 0;
        if (!renderer.release_kept(renderer.context, 0, ~0u, &b, &e, failed, sizeof failed))
            std::fprintf(stderr, "[xenos CP] at a reset, kept resolves not put into RAM: %s\n", failed);
    }
    if (port.kept_pages) port.kept_pages(port.context, 0, static_cast<u32>(std::min<u64>(port.ram_size, 0xffffffffu)), false);
    pending.clear();
    taken_back = {};
    late_interrupts.clear();
    late_writes.clear();
    pending_job = handed_job = ram_job = data_job = sync_job = 0;
    jobs_unsettled = false;
    textures = {};
    batch_resolves = false;
    zpd_count = zpd_draws = 0;
    zpd_open = zpd_missed = zpd_unhanded = false;
    zpd_waiting.clear(), zpd_lines = {};
    resolve_trace = test_env("XBOX360_RESOLVE_TRACE") != nullptr;
    keep_resolves = !(test_env("XBOX360_RESOLVE_READBACK") && test_env("XBOX360_RESOLVE_READBACK")[0] == '1');
    keep_paused = false;
    read_keep_budget();
    keep_over_budget = false;
    draw_trace = resolve_trace && (test_env("XBOX360_RESOLVE_TRACE")[0] == '2' || test_env("XBOX360_RESOLVE_TRACE")[0] == '3');
    waiting = false;
    posted.store(false, std::memory_order_relaxed);
    posted_wptr.store(0, std::memory_order_relaxed);
    run_owed = false;
    loaded = {};
    held_ib = {};
    ib_held = false;
    commands.clear();
}
