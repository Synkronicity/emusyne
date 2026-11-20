    static bool upgrade_source_current(const native_block *base) {
        if (!base || !base->family || base->state != 1 || base->optimization_level != 0)
            return false;
        const u8 memory = base->checked_memory ? 2 : base->checked_write ? 1 : 0;
        return base->family->memory_tier == memory &&
               base->family->artifact[base->fp_variant][memory].get() == base;
    }

    static void request_upgrade(state *st, native_block *base) {
        if (!st->tiered_compilation || !st->mir_upgrades || base->optimization_level != 0 ||
            base->upgrade_requested ||
            (base->family && base->family->deferred_tail))
            return;
        base->upgrade_requested = true;
        st->upgrade_waiting.push_back(base);
    }

    static std::unique_ptr<native_block> snapshot_upgrade([[maybe_unused]] state *st, native_block &base) {
        auto next = std::make_unique<native_block>();
        next->key = base.key;
        next->family = base.family;
        next->upgrade_from = &base;
        next->optimization_level = default_mir_optimization_level;
        next->hotness.store(base.hotness.load(std::memory_order_relaxed), std::memory_order_relaxed);
        next->modeled_sum = base.modeled_sum;
        next->icount = base.icount;
        next->mutates_mask = base.mutates_mask;
        next->synchronous_exit = base.synchronous_exit;
        next->snap_mask = base.snap_mask;
        next->cs_pin_limit = base.cs_pin_limit;
        next->snap_x87mode = base.snap_x87mode;
        next->fp_variant = base.fp_variant;
        for (u32 n = 0; n < 2; ++n) {
            next->source_span_start[n] = base.source_span_start[n];
            next->source_span_end[n] = base.source_span_end[n];
        }
        next->source_count = base.source_count;
        next->extra_source_spans = base.extra_source_spans;
        next->checked_write = base.checked_write;
        next->checked_memory = base.checked_memory;
        next->checked_write_all = base.checked_write_all;
        next->checked_write_cells = base.checked_write_cells;
        next->checked_memory_cells = base.checked_memory_cells;
        next->sse_exact_cells = base.sse_exact_cells;
        next->owner_vp = base.owner_vp;
        next->rs_call = base.rs_call;
        next->rs_ret = base.rs_ret;
        next->rs_fallthrough = base.rs_fallthrough;
        next->wait_loop = base.wait_loop;
        next->wait_cycle_delta = base.wait_cycle_delta;
        next->wait_cycle_cost = base.wait_cycle_cost;
        next->wait_cycle_icount = base.wait_cycle_icount;
        next->wait_cycle_window = base.wait_cycle_window;
        next->cells = base.cells;
        if (base.region) next->region = std::make_unique<native_region_layout>(*base.region);
        next->dbg_eip = base.dbg_eip;
        next->catalog_compiled_linear = base.catalog_compiled_linear;
        next->catalog_current_order = base.catalog_current_order;
        next->host_dispatch_owner_cell.owner = __atomic_load_n(
            &base.host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->profile_map && st->profile_map_code) {
            std::lock_guard<std::mutex> lock(st->profile_map_m);
            const auto found = st->profile_guest_snapshots.find(&base);
            if (found != st->profile_guest_snapshots.end() &&
                st->profile_guest_snapshots.size() < state::profile_capacity)
                st->profile_guest_snapshots.try_emplace(next.get(), found->second);
        }
#endif
        return next;
    }
