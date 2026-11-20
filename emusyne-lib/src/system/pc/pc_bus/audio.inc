void core::audio_catchup(u64 target_cycle, u32 reason) {
#if !PC_AUDIO_PER_SAMPLE
#if PC_AUDIO_STATE_PROFILE
    const auto profile_start = std::chrono::steady_clock::now();
    const u64 sample_start = io.sample_no;
#endif
    auto profile_finish = [&]() {
#if PC_AUDIO_STATE_PROFILE
        const auto elapsed = std::chrono::steady_clock::now() - profile_start;
        profile_audio_batch(reason, io.sample_no - sample_start,
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
#endif
    };
    const u64 due = audio_due_sample(*this, target_cycle);
    if (due <= io.sample_no) { profile_finish(); return; }

    static constexpr u32 GROUP = 1024;
    f32 output[GROUP * 2];
    while (io.sample_no < due) {
        const u32 count = static_cast<u32>(std::min<u64>(GROUP, due - io.sample_no));
        u32 produced = 0;
        for (u32 sample = 0; sample < count; sample++) {
            f32 left = 0.0f, right = 0.0f;
            if (audio_ring) {
                if (sound_type != sound_kind::none) opl3.generate(left, right);
                if (sound_type == sound_kind::sb16) sb16_generate(left, right);
                const f32 speaker = ((io.port61 & 2) && pit.ch[2].out) ? 0.20f : 0.0f;
                output[produced * 2] = left + speaker;
                output[produced * 2 + 1] = right + speaker;
#if PC_AUDIO_STATE_PROFILE
                profile_audio_sample(output[produced * 2], output[produced * 2 + 1]);
#endif
                produced++;
            }
            io.sample_no++;
        }
        if (produced) audio_ring->push_many(output, produced);
    }
    profile_finish();
#else
#endif
}

#if !PC_AUDIO_PER_SAMPLE
static void ev_sb16_audio(void *ptr, u64, u64 current_cycle, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->sb16.audio_event_id = 0;
    th->audio_catchup(current_cycle - jitter, 4);
    th->audio_reschedule_sb16();
}
#endif

void core::audio_reschedule_sb16() {
#if !PC_AUDIO_PER_SAMPLE
    u64 event_sample = 0;
    // PCM consumes one DMA unit per mono source frame and two per stereo source frame.
    // Compressed ADPCM has a variable byte/sample ratio.
    if (sound_type == sound_kind::sb16 && sb16.active && !sb16.paused &&
        sb16.codec == sb16_t::codec_t::pcm && sb16.sample_rate && sb16.block_remaining) {
        const u64 units_per_source = sb16.stereo ? 2 : 1;
        const u64 source_frames = (sb16.block_remaining + units_per_source - 1) /
                                  units_per_source;
        const u64 phase_need = source_frames * 44100u > sb16.phase
            ? source_frames * 44100u - sb16.phase : 1;
        const u64 output_samples = std::max<u64>(1,
            (phase_need + sb16.sample_rate - 1) / sb16.sample_rate);
        event_sample = io.sample_no + output_samples;
    }

    if (sb16.audio_event_live && sb16.audio_event_sample == event_sample) return;
    if (sb16.audio_event_live) scheduler.delete_if_exist(sb16.audio_event_id);
    sb16.audio_event_id = 0;
    sb16.audio_event_live = false;
    sb16.audio_event_sample = event_sample;
    if (event_sample) {
        sb16.audio_event_id = scheduler.only_add_abs(static_cast<i64>(io.sample_base +
            event_sample * clock.timing_hz() / 44100), 0, this, &ev_sb16_audio,
            &sb16.audio_event_live);
    } else if (sound_type == sound_kind::sb16 && sb16.active && !sb16.paused &&
               sb16.codec != sb16_t::codec_t::pcm && !ev_sample_live) {
        const u64 next = io.sample_no + 1;
        scheduler.only_add_abs(static_cast<i64>(io.sample_base +
            next * clock.timing_hz() / 44100), 0, this, &ev_sample, &ev_sample_live);
    }
#endif
}

void core::ev_sample(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
#if !PC_AUDIO_PER_SAMPLE
    th->pit_catchup(1u << 2);
    th->audio_catchup(th->clock.master_cycles, 0);
    if ((th->io.port61 & 2) ||
        (th->sound_type == sound_kind::sb16 && th->sb16.active && !th->sb16.paused &&
         th->sb16.codec != sb16_t::codec_t::pcm)) {
        const u64 next = th->io.sample_no + 1;
        th->scheduler.only_add_abs(static_cast<i64>(th->io.sample_base +
            next * th->clock.timing_hz() / 44100), 0, th, &ev_sample, &th->ev_sample_live);
    }
#else
#if PC_AUDIO_STATE_PROFILE
    const auto profile_start = std::chrono::steady_clock::now();
    const u64 profile_sample_start = th->io.sample_no;
#endif
    const u64 batch = (th->io.port61 & 2) ? 1 : PC_AUDIO_EVENT_BATCH;
#ifdef PC_AUDIO_BULK_RING
    f32 output[PC_AUDIO_EVENT_BATCH * 2]{};
    u32 output_count = 0;
#endif
    for (u64 sample = 0; sample < batch; sample++) {
        if (th->io.port61 & 2) th->pit_catchup(1u << 2);
#if PC_AUDIO_STATE_PROFILE
        if (th->audio_shadow) th->shadow_pred = audio_predict_completion(*th);
#endif
        if (th->audio_ring) {
            f32 left = 0.0f, right = 0.0f;
            if (th->sound_type != sound_kind::none) th->opl3.generate(left, right);
            if (th->sound_type == sound_kind::sb16) th->sb16_generate(left, right);
            const f32 speaker = ((th->io.port61 & 2) && th->pit.ch[2].out) ? 0.20f : 0.0f;
#if PC_AUDIO_STATE_PROFILE
            th->profile_audio_sample(left + speaker, right + speaker);
#endif
#ifdef PC_AUDIO_BULK_RING
            output[output_count * 2] = left + speaker;
            output[output_count * 2 + 1] = right + speaker;
            output_count++;
#else
            th->audio_ring->push(left + speaker, right + speaker);
#endif
        }
        th->io.sample_no++;
    }
#ifdef PC_AUDIO_BULK_RING
    if (output_count) th->audio_ring->push_many(output, output_count);
#endif
    const u64 next_batch = (th->io.port61 & 2) ? 1 : PC_AUDIO_EVENT_BATCH;
    const u64 next_sample = th->io.sample_no + next_batch;
    th->scheduler.only_add_abs(static_cast<i64>(th->io.sample_base + next_sample * th->clock.timing_hz() / 44100),
                               0, th, &ev_sample, &th->ev_sample_live);
#if PC_AUDIO_STATE_PROFILE
    const auto profile_elapsed = std::chrono::steady_clock::now() - profile_start;
    th->profile_audio_batch(0, th->io.sample_no - profile_sample_start,
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(profile_elapsed).count()));
#endif
#endif
}

void core::opl_timer_cancel(u8 timer_number) {
    auto &timer = io.opl_timer[timer_number & 1];
    if (timer.still_sched) scheduler.delete_if_exist(timer.sched_id);
    timer.sched_id = 0;
    timer.still_sched = false;
}

void core::opl_timer_schedule(u8 timer_number, u64 start_cycle) {
    const u8 n = timer_number & 1;
    auto &timer = io.opl_timer[n];
    opl_timer_cancel(n);
    timer.start_cycle = start_cycle;
    timer.start_value = opl3.timer_reload(n);
    const u64 tick_usec = n ? 320 : 80;
    const u64 ticks = 256u - timer.start_value;
    const u64 duration = (ticks * clock.timing_hz() * tick_usec + 999'999) / 1'000'000;
    timer.next_cycle = start_cycle + duration;
    timer.sched_id = scheduler.only_add_abs(static_cast<i64>(timer.next_cycle), n, this,
                                            &ev_opl_timer, &timer.still_sched);
}

void core::opl_timers_after_write(const bool was_enabled[2], const u8 old_reload[2]) {
    for (u8 n = 0; n < 2; ++n) {
        if (!opl3.timer_enabled(n)) {
            opl_timer_cancel(n);
        } else if (!was_enabled[n] || old_reload[n] != opl3.timer_reload(n)) {
            opl_timer_schedule(n, clock.now());
        }
    }
}

u8 core::opl_timer_value(u8 timer_number, u64 at_cycle) const {
    const u8 n = timer_number & 1;
    const auto &timer = io.opl_timer[n];
    if (!opl3.timer_enabled(n) || at_cycle <= timer.start_cycle) return timer.start_value;
    const u64 tick_usec = n ? 320 : 80;
    const u64 elapsed = at_cycle - timer.start_cycle;
    const u64 ticks = elapsed * 1'000'000 / (clock.timing_hz() * tick_usec);
    return static_cast<u8>(timer.start_value + ticks);
}

void core::ev_opl_timer(void *ptr, u64 key, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    const u8 n = static_cast<u8>(key & 1);
    if (th->sound_type == sound_kind::none || !th->opl3.timer_enabled(n)) return;
    const u64 overflow_cycle = th->io.opl_timer[n].next_cycle;
    th->opl3.timer_overflow(n);
    th->opl_timer_schedule(n, overflow_cycle);
}

