#if defined(PC_CI_RUNTIME_PROFILES)

void ci_profile_state::reset() {
    *this = ci_profile_state{};
}

void ci_profile_state::note_xlate(u32 lin, bool paging) {
    xlate_calls++;
    if (!paging) return;
    paged_xlate_calls++;
    const u32 tag = (lin >> 12) + 1;
    u32 *tables[] = {tags_1024, tags_2048, tags_4096};
    constexpr u32 masks[] = {1023, 2047, 4095};
    for (u32 n = 0; n < 3; n++) {
        u32 &slot = tables[n][(lin >> 12) & masks[n]];
        if (slot == tag) simulated_hits[n]++;
        else {
            simulated_misses[n]++;
            slot = tag;
        }
    }
    u32 &rslot = tags_2048_ret[(lin >> 12) & 2047];
    if (rslot == tag) ret_hits++;
    else {
        ret_misses++;
        rslot = tag;
    }
}

void ci_profile_state::note_page_table_page(u32 physical_address) {
    const u32 page = physical_address >> 12;
    u64 &word = page_table_page_bits[page >> 6];
    const u64 bit = 1ull << (page & 63);
    if (!(word & bit)) {
        word |= bit;
        page_table_pages++;
    }
}

void ci_profile_state::note_cr3_write(u32 value) {
    cr3_writes++;
    if (std::find(distinct_cr3.begin(), distinct_cr3.end(), value) == distinct_cr3.end())
        distinct_cr3.push_back(value);
    memset(tags_1024, 0, sizeof(tags_1024));
    memset(tags_2048, 0, sizeof(tags_2048));
    memset(tags_4096, 0, sizeof(tags_4096));
}

void ci_profile_state::note_invlpg(u32 lin) {
    invlpgs++;
    const u32 tag = (lin >> 12) + 1;
    u32 *tables[] = {tags_1024, tags_2048, tags_4096};
    constexpr u32 masks[] = {1023, 2047, 4095};
    for (u32 n = 0; n < 3; n++) {
        u32 &slot = tables[n][(lin >> 12) & masks[n]];
        if (slot == tag) slot = 0;
    }
    u32 &rslot = tags_2048_ret[(lin >> 12) & 2047];
    if (rslot == tag) rslot = 0;
}

void ci_profile_state::note_rep_begin(u8 opcode, u32 linear, u32 remaining, u32 budget,
                                      u32 unbounded_budget) {
    rep_entry_hist[remaining]++;
    rep_entry_opcode_hist[(static_cast<u64>(opcode) << 32) | remaining]++;
    if (budget != unbounded_budget) rep_budget_hist[budget]++;

    if (!rep_logical_active || rep_logical_opcode != opcode || rep_logical_linear != linear) {
        if (rep_logical_active) rep_logical_abandoned++;
        rep_logical_active = true;
        rep_logical_opcode = opcode;
        rep_logical_linear = linear;
        rep_logical_requested = remaining;
        rep_logical_retired = 0;
    }
    rep_entry_active = true;
    rep_entry_opcode = opcode;
    rep_entry_remaining = remaining;
}

void ci_profile_state::note_rep_end(u32 remaining, bool scheduler_yield, bool aborted) {
    if (!rep_entry_active) return;
    const u32 retired = rep_entry_remaining >= remaining ? rep_entry_remaining - remaining : 0;
    rep_slice_hist[retired]++;
    rep_slice_opcode_hist[(static_cast<u64>(rep_entry_opcode) << 32) | retired]++;
    rep_logical_retired += retired;
    rep_entry_active = false;

    if ((scheduler_yield && remaining) || aborted) return;
    rep_logical_requested_hist[rep_logical_requested]++;
    rep_logical_retired_hist[static_cast<u32>(
        std::min<u64>(rep_logical_retired, std::numeric_limits<u32>::max()))]++;
    rep_logical_active = false;
}

static u32 flag_age_bucket(u64 age) {
    if (age < 16) return static_cast<u32>(age);
    u32 bucket = 16;
    age >>= 5;
    while (age && bucket + 1 < flag_profile_state::age_buckets) {
        bucket++;
        age >>= 1;
    }
    return bucket;
}

static u32 flag_count_bits(u8 mask) {
    return static_cast<u32>(__builtin_popcount(mask));
}

void flag_profile_state::reset() {
    *this = flag_profile_state{};
}

void flag_profile_state::begin_instruction() {
    instructions++;
}

void flag_profile_state::begin_block() {
    blocks++;
}

void flag_profile_state::read(u8 mask, flag_consumer consumer) {
    mask &= FP_ALL;
    if (!mask) return;
    read_masks[mask]++;

    const u8 one_resolved = one_dirty & mask;
    one_read_resolves += flag_count_bits(one_resolved);
    one_dirty &= ~mask;

    for (u32 n = 0; n < flag_count; n++) {
        const u8 bit = 1u << n;
        if (!(mask & bit)) continue;
        total_reads[n]++;
        if (two_flag_generation[n]) {
            two_read_resolves++;
            two_flag_generation[n] = 0;
        }
        auto &state = flags[n];
        if (!state.valid) continue;
        if (!state.dirty) {
            cached_reads[n]++;
            continue;
        }
        state.dirty = false;
        first_resolved[n]++;
        first_use_age[n][flag_age_bucket(instructions - state.instruction)]++;
        if (state.block != blocks) cross_block_resolves[n]++;
        producer_consumer[static_cast<u32>(state.producer)][static_cast<u32>(consumer)]++;
    }
}

void flag_profile_state::write(u8 mask, flag_producer producer) {
    mask &= FP_ALL;
    if (!mask) return;
    write_masks[mask]++;
    const u64 generation = ++generations;

    const u8 one_preserved = one_dirty & ~mask;
    if (one_preserved) {
        one_forced_events++;
        one_forced_resolves += flag_count_bits(one_preserved);
    }
    one_dirty = mask;

    for (u32 n = 0; n < flag_count; n++)
        if (mask & (1u << n)) two_flag_generation[n] = 0;
    u64 oldest = 0;
    u64 newest = 0;
    for (u64 active : two_flag_generation) {
        if (!active) continue;
        if (!oldest || active < oldest) oldest = active;
        if (active > newest) newest = active;
    }
    if (oldest && newest != oldest) {
        u32 forced = 0;
        for (u64 &active : two_flag_generation) {
            if (active != oldest) continue;
            active = 0;
            forced++;
        }
        two_forced_events++;
        two_forced_resolves += forced;
    }
    for (u32 n = 0; n < flag_count; n++)
        if (mask & (1u << n)) two_flag_generation[n] = generation;

    for (u32 n = 0; n < flag_count; n++) {
        const u8 bit = 1u << n;
        if (!(mask & bit)) continue;
        auto &state = flags[n];
        if (state.valid) {
            if (state.dirty) {
                killed_unread[n]++;
                kill_age[n][flag_age_bucket(instructions - state.instruction)]++;
            } else overwritten_after_read[n]++;
        }
        state = {instructions, blocks, generation, producer, true, true};
        produced[n]++;
    }

    u64 live[flag_count]{};
    u32 live_count = 0;
    for (const auto &state : flags) {
        if (!state.dirty) continue;
        bool seen = false;
        for (u32 n = 0; n < live_count; n++) seen |= live[n] == state.generation;
        if (!seen) live[live_count++] = state.generation;
    }
    live_generation_hist[live_count]++;
    max_live_generations = std::max<u64>(max_live_generations, live_count);
}

void flag_profile_state::overwrite(u8 mask) {
    mask &= FP_ALL;
    if (!mask) return;
    write_masks[mask]++;
    one_dirty &= ~mask;
    for (u32 n = 0; n < flag_count; n++) {
        const u8 bit = 1u << n;
        if (!(mask & bit)) continue;
        two_flag_generation[n] = 0;
        auto &state = flags[n];
        if (state.valid) {
            if (state.dirty) {
                killed_unread[n]++;
                kill_age[n][flag_age_bucket(instructions - state.instruction)]++;
            } else overwritten_after_read[n]++;
        }
        state = {};
    }
}

#endif
