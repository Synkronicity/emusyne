#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static void activate_compile_frame_schedule(state *st) {
        if (st->compile_frame_schedule_configured) return;
        st->compile_frame_schedule_configured = true;
        const char *record = st->diagnostics.compile_schedule.record_path.empty()
            ? nullptr : st->diagnostics.compile_schedule.record_path.c_str();
        const char *replay = st->diagnostics.compile_schedule.replay_path.empty()
            ? nullptr : st->diagnostics.compile_schedule.replay_path.c_str();
        if (record) {
            if (st->diagnostics.compile_schedule.frame_gated) {
                fprintf(stderr,
                        "[x86-native-frame-schedule] the reference must be an ungated run\n");
                std::abort();
            }
            st->compile_frame_record = fopen(record, "w");
            if (!st->compile_frame_record) {
                fprintf(stderr, "[x86-native-frame-schedule] cannot create %s: %s\n",
                        record, strerror(errno));
                std::abort();
            }
            fprintf(st->compile_frame_record,
                    "# x86-native-frame-schedule-v1\n"
                    "# frame wall_ns submitted started completed adopted compile_ns\n");
            fflush(st->compile_frame_record);
            fprintf(stderr, "[x86-native-frame-schedule] recording ungated reference to %s\n",
                    record);
        }
        if (replay) {
            if (!st->diagnostics.compile_schedule.frame_gated) {
                fprintf(stderr,
                        "[x86-native-frame-schedule] replay requires an explicit frame gate\n");
                std::abort();
            }
            FILE *f = fopen(replay, "r");
            if (!f) {
                fprintf(stderr, "[x86-native-frame-schedule] cannot open %s: %s\n",
                        replay, strerror(errno));
                std::abort();
            }
            char line[512];
            u64 expected = 0;
            while (fgets(line, sizeof line, f)) {
                if (line[0] == '#') continue;
                unsigned long long frame, wall, submitted, started, completed, adopted, compile;
                if (sscanf(line, "%llu %llu %llu %llu %llu %llu %llu",
                           &frame, &wall, &submitted, &started, &completed, &adopted,
                           &compile) != 7 || frame != expected || !wall) {
                    fprintf(stderr,
                            "[x86-native-frame-schedule] malformed/nonsequential row %llu in %s\n",
                            static_cast<unsigned long long>(expected), replay);
                    fclose(f);
                    std::abort();
                }
                st->compile_frame_replay.push_back({
                    static_cast<u64>(wall), static_cast<u64>(submitted),
                    static_cast<u64>(started), static_cast<u64>(completed),
                    static_cast<u64>(adopted), static_cast<u64>(compile)});
                expected++;
            }
            fclose(f);
            if (st->compile_frame_replay.empty()) {
                fprintf(stderr, "[x86-native-frame-schedule] no frame rows in %s\n", replay);
                std::abort();
            }
            fprintf(stderr,
                    "[x86-native-frame-schedule] replaying %zu real-time frame budgets from %s\n",
                    st->compile_frame_replay.size(), replay);
        }
    }

    static bool replay_budget_open(state *st) {
        if (st->compile_frame_replay.empty()) return true;
        if (st->draining.load(std::memory_order_acquire)) return true;
        return st->replay_frame_open.load(std::memory_order_acquire) &&
               st->worker_started.load(std::memory_order_relaxed) <
                   st->replay_start_limit.load(std::memory_order_acquire);
    }

    static bool claim_replay_start(state *st) {
        if (st->draining.load(std::memory_order_acquire)) {
            st->worker_started.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        u64 started = st->worker_started.load(std::memory_order_relaxed);
        const u64 limit = st->replay_start_limit.load(std::memory_order_acquire);
        while (started < limit) {
            if (st->worker_started.compare_exchange_weak(
                    started, started + 1, std::memory_order_acq_rel,
                    std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    static void run_replay_worker(state *st, i32 wid) {
        const size_t idx = static_cast<size_t>(wid) < st->worker_ctx.size()
                               ? static_cast<size_t>(wid) : 0;
        while (replay_budget_open(st)) {
            if (!claim_replay_start(st)) break;
            native_block *nb = pend_pop(st);
            if (!nb) {
                st->worker_started.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            st->dbg_jobs.fetch_add(1, std::memory_order_relaxed);
            st->dbg_pops.fetch_add(1, std::memory_order_relaxed);
#endif
            const bool ok = supported_block(st, nb);
            if (ok) compile_in(st->worker_ctx[idx], st, nb, idx + 1);
            else {
                nb->cells = {};
#if defined(PC_CI_RUNTIME_PROFILES)
                if (st->compile_report) {
                    std::lock_guard<std::mutex> lk(st->compile_report_m);
                    st->compile_report_pending.erase(nb);
                }
#endif
            }
            nb->async_state.store(ok ? 2 : 3, std::memory_order_release);
            on_complete(st);
        }
        st->replay_workers_active.fetch_sub(1, std::memory_order_acq_rel);
    }

    static void kick_replay_workers(state *st) {
        if (st->compile_frame_replay.empty() || !replay_budget_open(st)) return;
        const u64 pending = outstanding(st);
        const u64 allowance = st->replay_start_limit.load(std::memory_order_acquire) -
                              st->worker_started.load(std::memory_order_relaxed);
        const u32 wanted = static_cast<u32>(
            std::min<u64>(std::min<u64>(pending, allowance), st->worker_ctx.size()));
        u32 active = st->replay_workers_active.load(std::memory_order_relaxed);
        while (active < wanted) {
            if (!st->replay_workers_active.compare_exchange_weak(
                    active, active + 1, std::memory_order_acq_rel,
                    std::memory_order_relaxed))
                continue;
            g_work_pool.submit_low([st](i32 wid) { run_replay_worker(st, wid); });
            active = st->replay_workers_active.load(std::memory_order_relaxed);
        }
    }
#endif
