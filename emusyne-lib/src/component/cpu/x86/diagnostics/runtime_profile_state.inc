#if defined(PC_CI_RUNTIME_PROFILES)
struct block_current_profile_state {
    u64 calls[3]{};
    u64 identity_stale[4]{};
    u64 page_checks{};
    u64 unchanged{};
    u64 version_mismatch_blocks{};
    u64 version_mismatch_pages{};
    u64 hash_calls{};
    u64 hash_bytes{};
    u64 hash_equal{};
    u64 hash_different{};
    u64 mark_calls{};
    u64 protection_rearms{};
    u64 page_versions_advanced{};
    u64 native_reattach{};

    void reset() { *this = block_current_profile_state{}; }
};


#endif

#if defined(PC_CI_RUNTIME_PROFILES)
struct ci_profile_state {
    u64 retired{};
    u64 block_entries{};
    u64 step_cached_cells{};
    u64 step_ordinary_decode{};
    u64 step_forced_generic{};
    u64 pending_block_builds{};
    u64 pending_block_successes{};
    u64 pending_block_physical_misses{};
    u64 pending_block_compile_failures{};
    u64 pending_block_quarantine_bails{};
    u64 pending_block_failure_page_tail[16]{};
    u64 ordinary_opcode[256]{};
    u64 ordinary_opcode0f[256]{};
    u64 failed_start_opcode[256]{};
    u64 failed_start_opcode0f[256]{};
    u64 block_miss_empty{};
    u64 block_miss_physical_alias{};
    u64 block_miss_mapping_alias{};
    u64 block_miss_mode_alias{};
    u64 block_miss_code_change{};
    u64 persistent_front_probes[2]{};
    u64 persistent_front_hits[2]{};
    u64 persistent_front_empty[2]{};
    u64 persistent_front_rejected[2]{};
    u64 persistent_current_hits[2]{};
    u64 persistent_history_hits[2]{};
    u64 chain_guard_no_host_mmu{};
    u64 chain_guard_required_mask{};
    u64 chain_guard_native_bail{};
    u64 mode_retired[4]{}; // real, protected/unpaged, protected/paged, VM86
    u64 xlate_calls{};
    u64 paged_xlate_calls{};
    u64 software_mmu_lookups{};
    u64 software_mmu_hits{};
    u64 software_mmu_write_lookups{};
    u64 software_mmu_write_hits{};
    u64 string_batch_calls{};
    u64 string_batch_iterations{};
    u64 string_batch_bytes{};
    std::unordered_map<u32, u64> rep_entry_hist{};
    std::unordered_map<u32, u64> rep_slice_hist{};
    std::unordered_map<u32, u64> rep_budget_hist{};
    std::unordered_map<u32, u64> rep_logical_requested_hist{};
    std::unordered_map<u32, u64> rep_logical_retired_hist{};
    std::unordered_map<u64, u64> rep_entry_opcode_hist{};
    std::unordered_map<u64, u64> rep_slice_opcode_hist{};
    bool rep_logical_active{};
    bool rep_entry_active{};
    u8 rep_logical_opcode{};
    u8 rep_entry_opcode{};
    u32 rep_logical_linear{};
    u32 rep_logical_requested{};
    u64 rep_logical_retired{};
    u32 rep_entry_remaining{};
    u64 rep_logical_abandoned{};
    u64 simulated_hits[3]{};
    u64 simulated_misses[3]{};
    u64 cr3_writes{};
    u64 invlpgs{};
    u64 page_straddling_reads{};
    u64 page_straddling_writes{};
    u64 page_table_pages{};
    u64 host_ns{};
    u64 opcode[256]{};
    u64 opcode0f[256]{};
    u64 mov_form[4][2][2][4]{};
    u64 mov_fixed_a32[4]{};
    u64 x87_memory_guard_cells[3]{};
    u64 mov_memory_shape[2][4]{};
    u64 mov_ea_shape[4][2][8]{};
    u64 mov_ea_register[4][2][9]{};
    u64 mov_ea_displacement[4][3]{};
    u64 mov_ea_scale[4][4]{};
    u64 mov_ea_segment[4][8]{};
    u64 mov_ea_page_shape[4][2]{};
    u64 mov_ea_joint[4][2][4][2][4][2][8]{};
    u32 tags_1024[1024]{};
    u32 tags_2048[2048]{};
    u32 tags_4096[4096]{};
    u32 tags_2048_ret[2048]{};
    u64 ret_hits{}, ret_misses{};
    // x86 without PAE has at most 2^20 physical 4 KiB pages.
    u64 page_table_page_bits[1 << 14]{};
    std::vector<u32> distinct_cr3{};

    void reset();
    void note_xlate(u32 lin, bool paging);
    void note_page_table_page(u32 physical_address);
    void note_cr3_write(u32 value);
    void note_invlpg(u32 lin);
    void note_rep_begin(u8 opcode, u32 linear, u32 remaining, u32 budget,
                        u32 unbounded_budget);
    void note_rep_end(u32 remaining, bool scheduler_yield, bool aborted);
    void note_opcode(u8 primary, u8 secondary) {
        opcode[primary]++;
        if (primary == 0x0F) opcode0f[secondary]++;
    }
};

struct tlb_profile_state {
    u64 reset_flushes{};
    u64 cr3_writes{};
    u64 cr3_same{};
    u64 cr0_paging_changes{};
    u64 invlpgs{};
    u64 dirty_transitions{};
    u64 cr3_sequence{1469598103934665603ull};

    void note_cr3(u32 old_value, u32 new_value, u32 linear_pc) {
        cr3_writes++;
        cr3_same += old_value == new_value;
        const u64 sample = (static_cast<u64>(linear_pc) << 32) | new_value;
        cr3_sequence ^= sample;
        cr3_sequence *= 1099511628211ull;
    }
};

#endif

#if defined(PC_CI_RUNTIME_PROFILES)
enum class flag_producer : u8 {
    add,
    adc,
    sub_cmp,
    sbb,
    logic_test,
    inc_dec,
    shift,
    rotate,
    mul_div,
    bcd,
    count,
};

enum class flag_consumer : u8 {
    jcc_o,
    jcc_b,
    jcc_e,
    jcc_be,
    jcc_s,
    jcc_p,
    jcc_l,
    jcc_le,
    carry,
    rep,
    loop,
    into,
    lahf,
    materialize,
    bcd,
    count,
};

struct flag_profile_state {
    static constexpr u32 flag_count = 6;
    static constexpr u32 age_buckets = 24;
    static constexpr u32 producer_count = static_cast<u32>(flag_producer::count);
    static constexpr u32 consumer_count = static_cast<u32>(flag_consumer::count);

    struct flag_state {
        u64 instruction{};
        u64 block{};
        u64 generation{};
        flag_producer producer{};
        bool valid{};
        bool dirty{};
    };

    u64 instructions{};
    u64 blocks{};
    u64 generations{};
    u64 produced[flag_count]{};
    u64 first_resolved[flag_count]{};
    u64 total_reads[flag_count]{};
    u64 cached_reads[flag_count]{};
    u64 killed_unread[flag_count]{};
    u64 overwritten_after_read[flag_count]{};
    u64 cross_block_resolves[flag_count]{};
    u64 first_use_age[flag_count][age_buckets]{};
    u64 kill_age[flag_count][age_buckets]{};
    u64 producer_consumer[producer_count][consumer_count]{};
    u64 read_masks[64]{};
    u64 write_masks[64]{};
    u64 live_generation_hist[7]{};
    u64 max_live_generations{};

    u8 one_dirty{};
    u64 one_read_resolves{};
    u64 one_forced_resolves{};
    u64 one_forced_events{};

    u64 two_flag_generation[flag_count]{};
    u64 two_read_resolves{};
    u64 two_forced_resolves{};
    u64 two_forced_events{};

    flag_state flags[flag_count]{};

    void reset();
    void begin_instruction();
    void begin_block();
    void read(u8 mask, flag_consumer consumer);
    void write(u8 mask, flag_producer producer);
    void overwrite(u8 mask);
};


#endif
