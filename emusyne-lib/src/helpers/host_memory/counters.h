#pragma once

struct host_mmu_counters : policy_counters {
    u64 pending_revokes{}, pending_settles{}, pending_write_revokes{};
#if defined(PC_MEMORY_TIMING)
    u64 pressure_new_live_maps{};
#endif
    u64 read_maps{}, write_maps{}, flush_ranges{};
    u64 faults{}, map_calls{}, batched_pages{};
    u64 invlpgs{};
    u32 largest_batch{};
    u64 mprotect_fallbacks{}, code_revokes{};
    u64 dispatch_fetch_a_parks{}, dispatch_fetch_a_unparks{};
    u64 dispatch_fault_maps{}, dispatch_page_maps{};
    u64 dispatch_publish_requests{};
    u64 dispatch_publish_completions{};
    u64 dispatch_slot_updates{};
    u64 dispatch_same_target{};
    u64 dispatch_invalidates{}, dispatch_alias_page_maps{};
    u64 dispatch_explicit_invalidates{}, dispatch_code_invalidates[4]{};
    u64 dispatch_global_invalidates{}, dispatch_hard_resets{};
    u64 dispatch_bank_invalidates{}, dispatch_bank_pages{}, dispatch_bank_slots{};
    u64 write_log_protections{}, write_log_stores{};
    // RAM write faults another thread's fault had already cleared (page_table_write_fault).
    u64 spurious_ram_faults{};
};
static host_mmu_counters g_counters;
