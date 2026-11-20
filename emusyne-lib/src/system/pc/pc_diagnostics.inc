#if defined(PC_BOARD_DIAGNOSTICS)
void core::configure_diagnostics(const diagnostic_config &options, bool benchmark) {
#if PC_EVENT_PROFILE || PC_AUDIO_STATE_PROFILE || PC_NONRAM_CENSUS
    const auto ranges = [](const auto &source, auto &target, bool &enabled) {
        enabled = source.has_value();
        if (!source) return;
        if (!diagnostic_config::valid_ranges(*source)) {
            fprintf(stderr, "[pc-diagnostic] frame ends must be positive and strictly increasing\n");
            std::abort();
        }
        std::copy(source->begin(), source->end(), target);
    };
#endif
#if PC_EVENT_PROFILE
    ranges(options.events, event_profile_frame_end, event_profile_enabled);
#endif
#if PC_AUDIO_STATE_PROFILE
    ranges(options.audio, audio_profile_frame_end, audio_profile_enabled);
    if (audio_txn_file) {
        audio_txn_flush();
        fclose(audio_txn_file);
        audio_txn_file = nullptr;
    }
    if (!options.audio_transactions.empty()) {
        audio_txn_file = fopen(options.audio_transactions.c_str(), "w");
        if (!audio_txn_file) {
            perror("[pc-diagnostic] audio transaction stream");
            std::abort();
        }
    }
#if PC_AUDIO_PER_SAMPLE
    audio_shadow = options.audio_shadow;
#endif
    irq_lat_enabled = options.irq_latency;
#endif
#if PC_NONRAM_CENSUS
    ranges(options.nonram, nonram_frame_end, nonram_census_enabled);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    guest_debug_log = options.guest_console;
    if (!options.frame_gate_path.empty() && clock.dynamic_cpu) {
        std::fprintf(stderr, "[pc-frame-gate] requires a fixed guest clock\n");
        std::abort();
    }
    diagnostic_frame_gate.configure(options.frame_gate_path, options.frame_gate_ram_hash);
#endif
#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
    scheduler.deadline_diagnostic.configure(options.scheduler_deadlines, benchmark, clock.timing_hz());
#else
#endif
}
#endif
