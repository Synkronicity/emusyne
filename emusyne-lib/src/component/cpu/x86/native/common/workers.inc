    static u32 pend_band(u32 hotness) {
        u32 b = 0;
        for (u64 h = hotness >> 7; h && b < state::PEND_BANDS - 1; h >>= 1) b++;
        return b;
    }

    static native_block *pend_pop(state *st) {
        std::lock_guard<std::mutex> lk(st->pend_m);
        const u64 head = st->pend_head.load(std::memory_order_acquire);
        for (u64 n = st->pend_drained.load(std::memory_order_relaxed); n < head; n++) {
            native_block *nb =
                st->pend_ring[n % state::ASYNC_CAP].exchange(nullptr, std::memory_order_acquire);
            if (nb) {
                st->pend[pend_band(nb->hotness.load(std::memory_order_relaxed))].push_back(nb);
#if defined(PC_CI_RUNTIME_PROFILES)
                st->dbg_drained.fetch_add(1, std::memory_order_relaxed);
#endif
            }
        }
        st->pend_drained.store(head, std::memory_order_relaxed);

        native_block *best = nullptr;
        u32 best_heat = 0;
        i32 best_band = -1;
        size_t best_index = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 scanned = 0;
#endif
        for (i32 b = 0; b < state::PEND_BANDS; b++) {
            auto &v = st->pend[b];
            for (size_t n = 0; n < v.size();) {
                native_block *nb = v[n];
                if (nb->async_state.load(std::memory_order_relaxed) != 1) {
                    v[n] = v.back();
                    v.pop_back();
                    continue;
                }
                const u32 heat = (nb->upgrade_from ? nb->upgrade_from : nb)
                                     ->hotness.load(std::memory_order_relaxed);
#if defined(PC_CI_RUNTIME_PROFILES)
                scanned++;
#endif
                const bool first_tier = !nb->upgrade_from;
                const bool best_first_tier = best && !best->upgrade_from;
                if (!best || (first_tier && !best_first_tier) ||
                    (first_tier == best_first_tier && heat >= best_heat)) {
                    best = nb;
                    best_heat = heat;
                    best_band = b;
                    best_index = n;
                }
                n++;
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        st->scan_items.fetch_add(scanned, std::memory_order_relaxed);
        u64 mx = st->scan_max.load(std::memory_order_relaxed);
        while (scanned > mx &&
               !st->scan_max.compare_exchange_weak(mx, scanned, std::memory_order_relaxed)) {}
#endif
        if (!best) return nullptr;
        auto &v = st->pend[best_band];
        v[best_index] = v.back();
        v.pop_back();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (best->enqueue_hotness < st->threshold && best_heat >= st->threshold)
            st->promoted_pops.fetch_add(1, std::memory_order_relaxed);
#endif
        return best;
    }

    static u64 outstanding(state *st) {
        const u64 sub = st->submitted.load(std::memory_order_acquire);
        const u64 don = st->completed.load(std::memory_order_acquire);
        return sub > don ? sub - don : 0;
    }

    static void on_complete(state *st) {
        st->completed.fetch_add(1, std::memory_order_acq_rel);
        if (st->draining.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(st->idle_m);
            st->idle_cv.notify_all();
        }
    }

    static void publish_upgrade_ready(state *st, native_block *nb) {
        auto *head = st->upgrade_ready.load(std::memory_order_relaxed);
        do { nb->ready_next = head; }
        while (!st->upgrade_ready.compare_exchange_weak(
            head, nb, std::memory_order_release, std::memory_order_relaxed));
    }

    static void run_one_worker(state *st, i32 wid) {
        const size_t idx = static_cast<size_t>(wid) < st->worker_ctx.size()
                               ? static_cast<size_t>(wid) : 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        st->dbg_jobs.fetch_add(1, std::memory_order_relaxed);
#endif
        native_block *nb = pend_pop(st);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (nb) st->dbg_pops.fetch_add(1, std::memory_order_relaxed);
        else st->dbg_nullpops.fetch_add(1, std::memory_order_relaxed);
#endif
        if (nb) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            st->worker_started.fetch_add(1, std::memory_order_relaxed);
#endif
            const bool ok = supported_block(st, nb) &&
                (!st->para_only || try_compile_para(st->worker_ctx[idx], st, nb, idx + 1));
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
            if (nb->upgrade_from) publish_upgrade_ready(st, nb);
        }
        on_complete(st);
    }

    static void drain(state *st) {
        st->catalog_stop.store(true, std::memory_order_release);
        if (!st->async) return;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (!st->compile_frame_replay.empty()) {
            st->replay_frame_open.store(false, std::memory_order_release);
            std::unique_lock<std::mutex> lk(st->idle_m);
            while (st->replay_workers_active.load(std::memory_order_acquire))
                st->idle_cv.wait_for(lk, std::chrono::milliseconds(1));
            st->draining.store(true, std::memory_order_release);
            const u64 remaining = outstanding(st);
            lk.unlock();
            for (u64 n = 0; n < remaining; n++)
                g_work_pool.submit_low([st](i32 wid) { run_one_worker(st, wid); });
            lk.lock();
            st->idle_cv.wait(lk, [st] {
                return st->completed.load(std::memory_order_acquire) >=
                       st->submitted.load(std::memory_order_acquire);
            });
            st->draining.store(false, std::memory_order_release);
            return;
        }
#endif
        st->draining.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lk(st->idle_m);
        st->idle_cv.wait(lk, [st] {
            return st->completed.load(std::memory_order_acquire) >=
                   st->submitted.load(std::memory_order_acquire);
        });
        st->draining.store(false, std::memory_order_release);
    }

    static void ensure_worker_contexts(state *st) {
        for (auto &c : st->worker_ctx)
            if (!c) c = create_mir_context();
    }

    static void finish_worker_contexts(state *st) {
        for (auto &c : st->worker_ctx) {
            if (!c) continue;
            MIR_gen_finish(c);
            MIR_finish(c);
            c = nullptr;
        }
    }

    static bool enqueue(state *st, native_block *nb) {
        ensure_worker_contexts(st);
        if (outstanding(st) >= state::ASYNC_CAP) {
#if defined(PC_CI_RUNTIME_PROFILES)
            st->enqueue_full.fetch_add(1, std::memory_order_relaxed);
#endif
            return false;
        }
        nb->async_state.store(1, std::memory_order_release);
        const u64 slot = st->pend_head.load(std::memory_order_relaxed);
        st->pend_ring[slot % state::ASYNC_CAP].store(nb, std::memory_order_release);
        st->pend_head.store(slot + 1, std::memory_order_release);
#if defined(PC_CI_RUNTIME_PROFILES)
        const u64 out = st->submitted.fetch_add(1, std::memory_order_acq_rel) + 1 -
                        st->completed.load(std::memory_order_acquire);
#else
        st->submitted.fetch_add(1, std::memory_order_acq_rel);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->compile_report) {
            const bool gameplay = st->gameplay_compile_base_valid;
            if (gameplay) st->gameplay_submitted_artifacts.push_back(nb);
            std::lock_guard<std::mutex> lk(st->compile_report_m);
            st->compile_report_pending[nb] = {
                st->compile_report_frame.load(std::memory_order_relaxed), gameplay};
        }
        u64 pk = st->peak_depth.load(std::memory_order_relaxed);
        while (out > pk && !st->peak_depth.compare_exchange_weak(pk, out, std::memory_order_relaxed)) {}
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (!st->compile_frame_replay.empty()) {
            kick_replay_workers(st);
            return true;
        }
#endif
        g_work_pool.submit_low([st](i32 wid) { run_one_worker(st, wid); });
        return true;
    }
