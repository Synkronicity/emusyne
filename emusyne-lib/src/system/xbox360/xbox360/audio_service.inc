// The devices through `step` machine cycles: each millisecond's (the SMC's clock, USB, XMA, audio,
// the guest patches, the GPU's tick), the display's events, a held command ring's poll, the stop
// switch, and the time base's ticks.
// The XMA decoder's service and the audio engines' playing, up to `now`, each under its own lock;
// the audio's interrupt where it rises (the interrupt controller's lock; a suspended thread's wake
// waits for the timeline without the machine's).
void core::audio_service(u64 now) {
    {
        const xma_guard held(*this);
        if (u32 contexts; xma.peek(0x0, contexts)) xmad.service(ram, RAM_SIZE, contexts, now);
    }
    const audio_guard held(*this);
    const u32 before[2] = {audio.engines[0].control, audio.engines[1].control};
    audio.advance(now, audio_memory());
    audio_publish();
    const bool raised = audio_interrupt();
    if (raised || before[0] != audio.engines[0].control || before[1] != audio.engines[1].control) audio_note('p', 0, 0, raised);
}

// Free running, the timeline's millisecond: the audio owed up to `now`, a job queued where none is.
void core::queue_audio(u64 now) {
    audio_owed.store(now, std::memory_order_release);
    if (audio_queued.exchange(true, std::memory_order_acq_rel)) return;
    audio_queued_at = host_clock.counter();
    submit_shared([this] { audio_work(); });
}

// The audio's millisecond, claimed: by the queued job on an idle thread, or by thread 0 where none
// took it (the other then finds it claimed).
void core::queue_xma() {
    if (!xma_queued.exchange(true, std::memory_order_acq_rel)) submit_shared([this] { xma_work(); });
}
// The decoder's lock let go between contexts: a CPU's lock of another one waits for one context's frames at most.
void core::xma_work() {
    xma_queued.store(false, std::memory_order_release);
    for (;;) {
        const xma_guard held(*this);
        u32 contexts;
        if (!xma.peek(0x0, contexts) ||
            !xmad.serve_next(ram, RAM_SIZE, contexts, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire)))
            return;
    }
}
void core::audio_work(bool by_thread0) {
    if (!audio_queued.exchange(false, std::memory_order_acq_rel)) return;
    (by_thread0 ? audio_by_thread0 : audio_by_pool).fetch_add(1, std::memory_order_relaxed);
    audio_service(audio_owed.load(std::memory_order_acquire));
}
