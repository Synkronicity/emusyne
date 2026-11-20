#if defined(PC_CI_RUNTIME_PROFILES)
    static void note_admission_event(state *st, native_block *nb,
                                     admission_reason reason, u64 rejected_bits = 0) {
        if (!st || !st->admission_census) return;
        auto &sample = st->admission_frame;
        sample.reasons[reason]++;
        if (reason >= AR_DEADLINE) return;

        sample.rejected++;
        if (rejected_bits) {
            sample.mask_rejected++;
            for (u64 bits = rejected_bits; bits; bits &= bits - 1)
                sample.mask_bits[static_cast<u32>(__builtin_ctzll(bits))]++;
            if (nb && (rejected_bits & C::NSM_X87_NARROW))
                st->admission_x87_narrow_rejected[nb]++;
        }
        if (!nb) return;
        const bool first_rejection = st->admission_unique_rejected.insert(nb).second;
        if (first_rejection) {
            bool has_x87 = false;
            bool has_mmx = false;
            for (const auto &cell : nb->cells) {
                has_x87 |= cell.opcode >= 0xD8 && cell.opcode <= 0xDF;
                has_mmx |= cell.opcode == 0x0F && original_mmx_0f(cell.opcode2);
            }
            if (has_x87) st->admission_unique_x87.insert(nb);
            if (has_mmx) st->admission_unique_mmx.insert(nb);
        }
        if (st->admission_unique_x87.find(nb) != st->admission_unique_x87.end())
            sample.x87_rejected++;
        if (st->admission_unique_mmx.find(nb) != st->admission_unique_mmx.end())
            sample.mmx_rejected++;
    }
#endif
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
    [[gnu::always_inline]] static inline void cprof_write_result(C *c, u64 seg64,
                                                                 u64 off64, u32 size) {
        auto *st = S(c);
        const u32 seg = static_cast<u32>(seg64);
        const u32 linear = c->segd[seg].base + static_cast<u32>(off64);
        if (!c->tlb) {
            st->ccall_write_phys_unresolved++;
            return;
        }
        const auto &entry = c->tlb[(linear >> 12) & 2047];
        if (entry.tag != (linear >> 12) + 1) {
            st->ccall_write_phys_unresolved++;
            return;
        }
        const u32 physical = entry.physical_page | (linear & 0xfff);
        if (!c->ram_at(physical, size)) st->ccall_write_phys_nonram++;
        const u32 page_tag = (physical >> 12) + 1;
        u32 slot = (page_tag * 2654435761u) & (state::ccall_write_page_slots - 1);
        for (u32 probe = 0; probe < 8; probe++) {
            auto &sample = st->ccall_write_phys_pages[
                (slot + probe) & (state::ccall_write_page_slots - 1)];
            if (sample.page_tag == page_tag) {
                sample.count++;
                return;
            }
            if (!sample.page_tag) {
                sample.page_tag = page_tag;
                sample.count = 1;
                return;
            }
        }
        st->ccall_write_phys_page_overflow++;
    }
#endif

#if defined(PC_CI_RUNTIME_PROFILES)
    static void note_rejected_artifact_detail(state *st, native_block *nb) {
        if (!st || !st->admission_census || !nb) return;
        auto found = st->admission_reject_class.find(nb);
        if (found == st->admission_reject_class.end()) {
            artifact_reject_reason reason = ARR_OTHER;
            u16 representative = UINT16_MAX;
            for (u32 n = 0; n < nb->icount; n++) {
                const cell_t &cell = nb->cells[n];
                const bool reserved_hypercall =
                    cell.opcode == 0x0F && cell.opcode2 == 0xFF &&
                    (cell.immediate0 & (C::decoded_native_hypercall_interior |
                                        C::decoded_native_hypercall_service |
                                        C::decoded_native_hypercall_terminal)) == 0;
                if (reserved_hypercall) {
                    reason = ARR_RESERVED_HYPERCALL;
                    representative = static_cast<u16>(bail_key(cell));
                    break;
                }
                const u64 family = classify(cell);
                const bool last = n + 1 == nb->icount;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                if (family && !(st->diagnostics.family_mask & family)) {
                    reason = ARR_DISABLED_FAMILY;
                    representative = static_cast<u16>(bail_key(cell));
                    break;
                }
#endif
                if (family) continue;
                if (!st->ccall) {
                    reason = ARR_CCALL_DISABLED;
                    representative = static_cast<u16>(bail_key(cell));
                    break;
                }
                if (!last && mutates_dispatch_state(cell)) {
                    reason = ARR_MIDBLOCK_STATE_MUTATOR;
                    representative = static_cast<u16>(bail_key(cell));
                    break;
                }
            }
            const u32 packed = (static_cast<u32>(reason) << 16) | representative;
            found = st->admission_reject_class.emplace(nb, packed).first;
        }
        const auto reason = static_cast<artifact_reject_reason>((found->second >> 16) & 0xFFu);
        const u16 opcode = static_cast<u16>(found->second);
        st->admission_frame.rejected_artifact[reason]++;
        if (opcode < 512) st->admission_frame.rejected_opcode[opcode]++;
    }
#endif
