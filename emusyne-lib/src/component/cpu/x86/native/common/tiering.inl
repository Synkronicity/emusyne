namespace X86 {
template<variants V>
void core<V>::native_service_compilation() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->tiered_compilation) return;
        assert(!native_executing);
        const auto offer = [&](typename J::native_block *base) {
            base->upgrade_trigger = 0;
            if (!base->upgrade_requested && J::upgrade_source_current(base) &&
                !(base->family && base->family->deferred_tail))
                st->upgrade_candidates.push_back(base);
        };
        if (auto *ring = st->upgrade_ring.get(); ring && ring->pushes != st->upgrade_ring_drained) {
            constexpr u64 capacity = J::state::UPGRADE_RING;
            const u64 pushes = ring->pushes;
            u64 next = st->upgrade_ring_drained;
            const bool lost = pushes - next > capacity;
            if (lost) {
                st->upgrade_ring_lost += pushes - next - capacity;
                next = pushes - capacity;
            }
            for (; next != pushes; ++next)
                offer(reinterpret_cast<typename J::native_block *>(
                    reinterpret_cast<u8 *>(ring->slot[next % capacity]) -
                    offsetof(typename J::native_block, hotness)));
            st->upgrade_ring_drained = pushes;
            if (lost) {
                for (auto &family : st->cache)
                    for (auto &precision : family.second->artifact)
                        for (auto &artifact : precision)
                            if (artifact && artifact->upgrade_trigger &&
                                artifact->hotness.load(std::memory_order_relaxed) >=
                                    artifact->upgrade_trigger)
                                offer(artifact.get());
            }
        }
        auto *ready = st->upgrade_ready.exchange(nullptr, std::memory_order_acquire);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->upgrade_deferred) {
            auto *tail = st->upgrade_deferred;
            while (tail->ready_next) tail = tail->ready_next;
            tail->ready_next = ready;
            ready = st->upgrade_deferred;
            st->upgrade_deferred = nullptr;
        }
#endif
        std::vector<std::pair<void *, typename J::native_block *>> replacements;
        std::unordered_set<u32> pages;
        std::vector<typename J::native_block *> adopted;
        while (ready) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (!st->compile_frame_replay.empty() &&
                st->adopted >= st->replay_adopt_limit.load(std::memory_order_acquire)) {
                st->upgrade_deferred = ready;
                break;
            }
#endif
            auto *next = ready;
            ready = next->ready_next;
            auto *base = next->upgrade_from;
            const bool requirements_compatible = base &&
                (next->required_mask == base->required_mask || base->copied_baseline);
            if (next->async_state.load(std::memory_order_acquire) != 2 ||
                !J::upgrade_source_current(base) || base->optimized.get() != next ||
                !requirements_compatible) {
                next->state = 2;
                next->async_state.store(0, std::memory_order_relaxed);
                st->upgrades_discarded++;
                continue;
            }
            auto *owner = __atomic_load_n(&base->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if (!J::try_bind_dispatch_body(st, next, owner)) {
                J::publish_upgrade_ready(st, next);
                continue;
            }
#endif
            if (!J::publish_fault_sites(st, next)) {
                next->state = 2;
                next->async_state.store(0, std::memory_order_relaxed);
                st->upgrades_discarded++;
                continue;
            }
            __atomic_store_n(&next->host_dispatch_owner_cell.owner, owner, __ATOMIC_RELEASE);
            const u8 memory = base->checked_memory ? 2 : base->checked_write ? 1 : 0;
            auto &slot = base->family->artifact[base->fp_variant][memory];
            auto optimized = std::move(base->optimized);
            base->family->retired_artifacts.push_back(std::move(slot));
            slot = std::move(optimized);
            next->entry = next->async_entry;
            next->state = 1;
            next->async_state.store(0, std::memory_order_relaxed);
            replacements.emplace_back(base->entry, next);
            base->required_mask = ~0ull;
            if (owner && owner->valid && owner->native_family == next->family && owner->native == base) {
                owner->native = next;
                owner->native_live = true;
            }
            pages.insert(next->key.physical_start >> 12);
            adopted.push_back(next);
            st->upgrades_adopted++;
            st->adopted++;
        }
        if (!adopted.empty()) {
#if defined(__aarch64__)
            asm volatile("isb" ::: "memory");
#endif
            const u32 bits = static_cast<u32>(std::bit_width(replacements.size() * 4 - 1));
            const size_t mask = (size_t{1} << bits) - 1;
            std::vector<u32> table(mask + 1, UINT32_MAX);
            uintptr_t lowest = UINTPTR_MAX, highest = 0;
            const auto home = [&](uintptr_t at) {
                return static_cast<size_t>((at * 0x9e3779b97f4a7c15ull) >> (64 - bits));
            };
            for (u32 n = 0; n < replacements.size(); ++n) {
                const auto at = reinterpret_cast<uintptr_t>(replacements[n].first);
                lowest = std::min(lowest, at);
                highest = std::max(highest, at);
                size_t slot = home(at);
                while (table[slot] != UINT32_MAX) slot = (slot + 1) & mask;
                table[slot] = n;
            }
            const auto replacement = [&](void *old_entry) -> typename J::native_block * {
                const auto at = reinterpret_cast<uintptr_t>(old_entry);
                if (at < lowest || at > highest) return nullptr;
                for (size_t slot = home(at); table[slot] != UINT32_MAX; slot = (slot + 1) & mask)
                    if (replacements[table[slot]].first == old_entry)
                        return replacements[table[slot]].second;
                return nullptr;
            };
            const auto replace_entry = [&](auto &entry) {
                auto *next = replacement(entry.entry);
                if (!next) return;
                entry.req = next->required_mask;
                entry.entry = next->entry;
            };
            if (st->lcache)
                for (u32 n = 0; n < st->lc_entries; ++n) replace_entry(st->lcache[n]);
            if (st->slcache)
                for (u32 n = 0; n < st->sl_entries; ++n) {
                    auto &entry = st->slcache[n];
                    auto *next = replacement(entry.entry);
                    if (!next) continue;
                    next->note_slow_set(n / st->sl_assoc);
                    entry.req = next->required_mask;
                    entry.entry = next->entry;
                }
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            for (auto &family : st->cache)
                for (auto &precision : family.second->artifact)
                    for (auto &artifact : precision) {
                        if (!artifact) continue;
                        for (u32 n = 0; n < 2; ++n) {
                            auto *next = replacement(artifact->edge_entry[n]);
                            if (!next) continue;
                            artifact->edge_entry[n] = next->entry;
                            artifact->edge_tgt[n] = next;
                            artifact->edge_req[n] = next->required_mask;
                        }
                        if (auto *next = replacement(artifact->redge_entry)) {
                            artifact->redge_entry = next->entry;
                            artifact->redge_req = next->required_mask;
                        }
                    }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            if (st->host_dispatch && host_dispatch_invalidate)
                for (u32 page : pages) {
                    host_dispatch_invalidate(bus_ptr, page);
#if defined(PC_CHURN_CENSUS)
                    churn.tier_retire++;
#endif
                }
#endif
            for (auto *next : adopted) {
                auto *owner = __atomic_load_n(&next->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
                if (owner && owner->valid && owner->native == next)
                    native_publish_dispatch(*owner);
            }
        }

        auto &candidates = st->upgrade_candidates;
        std::erase_if(candidates, [](auto *base) {
            return base->upgrade_requested || !J::upgrade_source_current(base);
        });
        const auto hotter = [](auto *a, auto *b) {
            return a->hotness.load(std::memory_order_relaxed) >
                   b->hotness.load(std::memory_order_relaxed);
        };
        const u64 busy = J::outstanding(st);
        const size_t slots = busy < J::state::ASYNC_CAP / 2
            ? static_cast<size_t>(J::state::ASYNC_CAP / 2 - busy) : 0;
        size_t queued = 0;
        if (slots && !candidates.empty()) {
            const size_t take = std::min(slots, candidates.size());
            std::nth_element(candidates.begin(), candidates.begin() + (take - 1),
                             candidates.end(), hotter);
            for (; queued < take; ++queued) {
                auto *base = candidates[queued];
                base->optimized = J::snapshot_upgrade(st, *base);
                J::renote_wait_cycle(this, *base->optimized);
                if (!J::enqueue(st, base->optimized.get())) {
                    base->optimized.reset();
                    break;
                }
                base->upgrade_requested = true;
            }
            candidates.erase(candidates.begin(), candidates.begin() + queued);
        }
        if (candidates.size() > J::state::UPGRADE_CANDIDATES) {
            const auto bound = candidates.begin() + J::state::UPGRADE_CANDIDATES;
            std::nth_element(candidates.begin(), bound, candidates.end(), hotter);
            for (auto at = bound; at != candidates.end(); ++at) {
                const u32 count = (*at)->hotness.load(std::memory_order_relaxed);
                (*at)->upgrade_trigger = count < UINT32_MAX / 4 ? count * 4 : UINT32_MAX;
            }
            candidates.erase(bound, candidates.end());
        }
        while (!st->upgrade_waiting.empty() && J::outstanding(st) < J::state::ASYNC_CAP / 2) {
            auto *base = st->upgrade_waiting.front();
            st->upgrade_waiting.pop_front();
            if (!J::upgrade_source_current(base)) continue;
            base->optimized = J::snapshot_upgrade(st, *base);
            J::renote_wait_cycle(this, *base->optimized);
            if (!J::enqueue(st, base->optimized.get())) {
                base->optimized.reset();
                st->upgrade_waiting.push_front(base);
                break;
            }
        }
    }
}
} // namespace X86
