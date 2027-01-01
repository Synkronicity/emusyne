#pragma once

#include <vector>
#include "helpers/int.h"
#include "component/cpu/x86/x86_backend_policy.h"
#include "component/cpu/x86/x86_dispatch_sources.h"
#if defined(PC_MEMORY_TIMING)
#include "component/cpu/x86/diagnostics/memory_pressure.h"
#endif

namespace X86 { struct host_dispatch_validation_chain; }

namespace X86::host_mmu {

struct client;

// old_ram may be null: the RAM then starts zeroed, without a copy.
bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out,
           u8 **read_window_out, u8 **write_window_out, u32 **physical_page_out);
void print_counters();
void teardown();
using checkpoint_handler = bool (*)(void *opaque, u64 address, u64 *gprs, u64 &pc);
void set_checkpoint_handler(const void *page, checkpoint_handler handler, void *opaque);
void flush();
void flush_all();
void invalidate(u32 linear);
bool invalidate_page(u32 linear, u32 directory);
void prepare_internal_write(u32 physical, bool before);
bool page_table_write_fault(u32 physical);
void reset_profile();
#if defined(PC_CODE_WRITE_PROFILE)
void sample_frame();
#endif
bool context_cache_active();
#if defined(PC_PARA_VIEWS)
void zero_reproject();
#endif
#if defined(PC_MEMORY_TIMING)
void memory_timing_projection(X86::memory_timing::projection_pressure &out);
#endif
bool write_alias_requires_fault(u32 physical);
bool map_write_probe_page(u32 linear, u32 physical);
bool map_page(u32 linear, u32 physical, bool write);
bool map_pages(u32 linear, u32 physical, u32 count, bool write);
u8 *mapping_flags();
u32 *pte_addresses();
u8 *translation_permissions();
const u16 *page_table_refs();
const u8 *fetch_a_pages();
bool track_page_table(u32 physical_page);
bool watch_fetch_a_page(u32 structure_physical, u32 code_physical_page);
void protect_code_page(u32 physical_page);
bool write_log_reprotect(const u64 *bits, size_t pages);
bool write_log_rearm_later(const u64 *bits, size_t pages);
bool write_log_armed_since(u64 *bits, size_t pages);
bool write_log_fetch(u64 *bits, size_t pages);
bool write_log_protected(u32 physical);
u8 *host_view();
bool write_log_take_foreign();
using dispatch_source_span = X86::host_dispatch_source_span;
void *host_dispatch_publish_sources(u8 bank, u32 linear, u32 physical,
                                   void *entry, void *fallback, void *validation,
                                   u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                                   const dispatch_source_span *sources, u32 source_count,
                                   X86::host_dispatch_validation_chain *validations);
void *host_dispatch_publish(u8 bank, u32 linear, u32 physical, void *entry, void *fallback,
                            void *validation = nullptr, u32 byte_span = 0,
                            u32 *owner_version = nullptr, u8 *owner_rearm = nullptr,
                            u32 second_physical_page = UINT32_MAX,
                            X86::host_dispatch_validation_chain *validations = nullptr);
void host_dispatch_invalidate(u32 physical_page);
void host_dispatch_code_write(u32 physical, u32 size, u32 version, u8 phase);
bool host_dispatch_invalidate_bank(u8 bank);
void host_dispatch_invalidate_all();
void host_dispatch_reset();
enum class bail_kind : u8 { translation, physical_range, legacy_hole, code_page, host_map, segment_tail, pending_ram };
void note_bail(bail_kind kind);
void note_device_bail(u32 physical, bool write);
void note_pending_settle();
void revoke_pending_ram(u32 begin, u32 end, const std::vector<u64> &pages,
                        const std::vector<u64> *write_only = nullptr);
enum class fault_outcome : u8 {
    validation_redirect, write_probe, code_unchanged, code_offsource, code_source,
    map_read, map_write, code_string_release, code_string_early, count
};
void note_fault_outcome(fault_outcome outcome);
u64 fault_outcome_count(fault_outcome outcome);
enum class string_code_store : u8 { keep, run, remembered };
string_code_store repeated_string_code_store(u32 page);
enum class code_store : u8 { unchanged, released, offsource, source, undescribed, load };
void note_code_store(code_store kind, const u8 *host_pc = nullptr, u32 origin = 0);
#if defined(PC_CODE_WRITE_PROFILE)
void note_code_page_fault(u32 physical, bool hits_decoded_chunk);
#endif
void unblock_fault_signals();

}
