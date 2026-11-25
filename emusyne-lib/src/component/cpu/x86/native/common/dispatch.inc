    template<typename F>
    static void for_each_decoded_owner(C &cpu, native_family &family, F &&fn) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        const u64 key = C::persistent_block_key(
            family.key.physical_start, family.compiled_linear, family.key.mode, 0);
        auto [first, last] = cpu.persistent_index.equal_range(key);
        for (auto it = first; it != last; ++it) {
            block_t &decoded = *it->second;
            if (decoded.valid && decoded.native_family == &family) fn(decoded);
        }
#else
        cpu.for_each_retained_decoded([&](block_t &decoded) {
            if (decoded.valid && decoded.native_family == &family) fn(decoded);
        });
#endif
    }

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    static constexpr u64 host_dispatch_volatile_mask = C::NSM_DISPATCH_VOLATILE;
    struct host_dispatch_prefix {
        typename C::decoded_block *owner{};
        typename C::cached_insfunc ci{};
    };
    static_assert(sizeof(host_dispatch_prefix) == 16);
    static_assert(offsetof(host_dispatch_prefix, owner) == 0);
    static_assert(offsetof(host_dispatch_prefix, ci) == 8);

    static void initialize_dispatch_prefix(
        MIR_context_t mc, void *entry, typename C::decoded_block *owner,
        typename C::cached_insfunc ci) {
        const host_dispatch_prefix prefix{owner, ci};
        MIR_update_thunk_prefix(mc, entry, 0, &prefix, sizeof(prefix));
    }

    static bool try_bind_dispatch_body(state *st, native_block *nb,
                                       typename C::decoded_block *owner) {
        auto **slot = reinterpret_cast<void **>(static_cast<u8 *>(nb->async_entry) - 16);
        if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) == owner) return true;
        std::unique_lock<std::mutex> lock(st->code_context_mutex[nb->code_context], std::defer_lock);
        if (nb->code_context && !lock.try_lock()) return false;
        MIR_context_t mc = nb->code_context ? st->worker_ctx[nb->code_context - 1] : st->ctx;
        initialize_dispatch_prefix(mc, nb->async_entry, owner, &C::cached_block_native_prefix_entry);
        return true;
    }

    static void update_dispatch_ci_callable(
        MIR_context_t mc, void *entry, typename C::cached_insfunc ci) {
        typename C::cached_insfunc current;
        memcpy(&current,
               static_cast<const u8 *>(entry) - sizeof(current),
               sizeof(current));
        if (current == ci) return;
        MIR_update_thunk_prefix(
            mc, entry, offsetof(host_dispatch_prefix, ci), &ci, sizeof(ci));
    }

    static void *make_dispatch_landing(
        MIR_context_t mc, C *cpu, typename C::decoded_block *owner,
        typename C::cached_insfunc ci) {
#if X86_JIT_X64_PIN
        if (owner != cpu->host_dispatch_resolver_block.get())
            return make_dispatch_ci_landing(mc, cpu, owner, ci);
#endif
        const u64 resolver_offset = static_cast<u64>(
            reinterpret_cast<const u8 *>(&cpu->native_host_dispatch_resolver) -
            reinterpret_cast<const u8 *>(cpu));
        if (resolver_offset > UINT32_MAX) {
            fprintf(stderr, "[x86-host-dispatch] core resolver offset is too large\n");
            abort();
        }
#if defined(__aarch64__)
        // movz/movk x9,offset; add x9,x19,x9; ldr x9,[x9]; br x9.
        const u32 lo = static_cast<u32>(resolver_offset) & 0xffffu;
        const u32 hi = static_cast<u32>(resolver_offset) >> 16;
        const u32 code[] = {
            0xd2800009u | (lo << 5),
            0xf2a00009u | (hi << 5),
            0x8b090269u,
            0xf9400129u,
            0xd61f0120u,
        };
        void *entry = _MIR_publish_thunk(
            mc, reinterpret_cast<const u8 *>(code), sizeof(code));
#elif defined(__x86_64__)
        // jmp *disp32(%rbx)
#if X86_JIT_X64_PIN
        u8 code[] = {0x41, 0xff, 0xa7, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(resolver_offset);
        memcpy(code + 3, &off, sizeof(off));
#else
        u8 code[] = {0xff, 0xa3, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(resolver_offset);
        memcpy(code + 2, &off, sizeof(off));
#endif
        void *entry = _MIR_publish_thunk(mc, code, sizeof(code));
#else
        return nullptr;
#endif
        if (!entry) return nullptr;
        initialize_dispatch_prefix(mc, entry, owner, ci);
        return entry;
    }

#if X86_JIT_X64_PIN && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    static void retarget_dispatch_entries(typename C::decoded_block &owner, void *entry,
                                         i32 bank = -1, void *expected_entry = nullptr) {
        for (auto *proof = owner.host_dispatch_validations.first; proof; proof = proof->next) {
            if ((bank >= 0 && proof->bank != bank) || proof->linear != owner.start_linear ||
                (expected_entry && proof->entry != expected_entry)) continue;
            void *previous = proof->entry;
            if (previous == entry) continue;
            proof->entry = entry;
            if (!proof->primary_invalid && !proof->suffix_invalid && !proof->rearm)
                __atomic_compare_exchange_n(proof->slot, &previous, entry, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }

    static bool retire_dispatch_owner(C *cpu, typename C::decoded_block &owner) {
        if (!owner.host_dispatch_validations.first) return true;
        const auto mc = static_cast<MIR_context_t>(cpu->native_host_dispatch_landing_context);
        if (!mc) return false;
        const auto ci = cpu->template select_ci_block_entry<true, true>(owner);
        if (!owner.host_dispatch_guarded_landing)
            owner.host_dispatch_guarded_landing = make_dispatch_ci_landing(mc, cpu, &owner, ci);
        else update_dispatch_ci_callable(mc, owner.host_dispatch_guarded_landing, ci);
        if (!owner.host_dispatch_guarded_landing) return false;
        retarget_dispatch_entries(owner, owner.host_dispatch_guarded_landing);
        return true;
    }
#endif

    static void *make_dispatch_ci_landing(
        MIR_context_t mc, C *cpu, typename C::decoded_block *owner,
        typename C::cached_insfunc ci) {
        const u64 handoff_offset = static_cast<u64>(
            reinterpret_cast<const u8 *>(&cpu->native_host_dispatch_owner_handoff) -
            reinterpret_cast<const u8 *>(cpu));
        if (handoff_offset > UINT32_MAX) {
            fprintf(stderr, "[x86-host-dispatch] core owner-handoff offset is too large\n");
            abort();
        }
#if defined(__aarch64__)
        const u32 lo = static_cast<u32>(handoff_offset) & 0xffffu;
        const u32 hi = static_cast<u32>(handoff_offset) >> 16;
        const u32 code[] = {
            0x10000018u, // adr x24, .
            0xd2800009u | (lo << 5), // movz x9, #offset[15:0]
            0xf2a00009u | (hi << 5), // movk x9, #offset[31:16], lsl #16
            0x8b090269u, // add x9, x19, x9
            0xf9400129u, // ldr x9, [x9]
            0xd61f0120u, // br x9
        };
        void *entry = _MIR_publish_thunk(
            mc, reinterpret_cast<const u8 *>(code), sizeof(code));
#elif defined(__x86_64__)
        // lea P(%rip),%rdi
#if X86_JIT_X64_PIN
        u8 code[] = {0x4c, 0x8d, 0x35, 0xf9, 0xff, 0xff, 0xff,
                     0x41, 0xff, 0xa7, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(handoff_offset);
        memcpy(code + 10, &off, sizeof(off));
#else
        u8 code[] = {0x48, 0x8d, 0x3d, 0xf9, 0xff, 0xff, 0xff,
                     0xff, 0xa3, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(handoff_offset);
        memcpy(code + 9, &off, sizeof(off));
#endif
        void *entry = _MIR_publish_thunk(mc, code, sizeof(code));
#else
        return nullptr;
#endif
        if (!entry) return nullptr;
        initialize_dispatch_prefix(mc, entry, owner, ci);
        return entry;
    }

    static void *make_dispatch_validation_landing(
        MIR_context_t mc, C *cpu, typename C::decoded_block *owner,
        typename C::cached_insfunc ci) {
        const auto handoff = owner->region_data()
            ? &cpu->native_host_dispatch_validation_region_handoff
            : owner->page_count > 2
            ? &cpu->native_host_dispatch_validation_many_handoff
            : &cpu->native_host_dispatch_validation_handoff;
        const u64 handoff_offset = static_cast<u64>(
            reinterpret_cast<const u8 *>(handoff) -
            reinterpret_cast<const u8 *>(cpu));
        if (handoff_offset > UINT32_MAX) {
            fprintf(stderr, "[x86-host-dispatch] validation-handoff offset is too large\n");
            abort();
        }
        const auto publish_or_update = [&](const u8 *code, size_t size) -> void * {
            if (void *entry = owner->host_dispatch_validation_landing) {
                if (memcmp(entry, code, size))
                    _MIR_change_code(mc, static_cast<u8 *>(entry), code, size);
                return entry;
            }
            return _MIR_publish_thunk(mc, code, size);
        };
#if defined(__aarch64__)
        const u32 lo = static_cast<u32>(handoff_offset) & 0xffffu;
        const u32 hi = static_cast<u32>(handoff_offset) >> 16;
        const u32 code[] = {
            0x10000018u, // adr x24, .
            0xd2800009u | (lo << 5),
            0xf2a00009u | (hi << 5),
            0x8b090269u,
            0xf9400129u,
            0xd61f0120u,
        };
        void *entry = publish_or_update(reinterpret_cast<const u8 *>(code), sizeof(code));
#elif defined(__x86_64__)
#if X86_JIT_X64_PIN
        u8 code[] = {0x4c, 0x8d, 0x35, 0xf9, 0xff, 0xff, 0xff,
                     0x41, 0xff, 0xa7, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(handoff_offset);
        memcpy(code + 10, &off, sizeof(off));
#else
        u8 code[] = {0x48, 0x8d, 0x3d, 0xf9, 0xff, 0xff, 0xff,
                     0xff, 0xa3, 0, 0, 0, 0};
        const u32 off = static_cast<u32>(handoff_offset);
        memcpy(code + 9, &off, sizeof(off));
#endif
        void *entry = publish_or_update(code, sizeof(code));
#else
        return nullptr;
#endif
        if (!entry) return nullptr;
        if (!owner->host_dispatch_validation_landing)
            initialize_dispatch_prefix(mc, entry, owner, ci);
        return entry;
    }

#endif

    static u64 x87_precision_req(const state *st, u8 variant) {
        if (st->x87precision != X87::core::NATIVE_MIXED) return C::NSM_FP_MASKED;
        return variant == FPV_32 || variant == FPV_32_WIDE
                   ? C::NSM_FP32 : C::NSM_FP64;
    }

    static u8 select_precision_variant(const state *st, const native_family *family,
                                       u8 pc, bool wide) {
        if (!family->precision_variants) return FPV_ANY;
        if (st->x87precision == X87::core::NATIVE_FP32) {
            return wide ? FPV_32_WIDE : FPV_32;
        }
        if (st->x87precision == X87::core::NATIVE_FP64) return FPV_64;
        return pc == 0 ? FPV_32 : FPV_64;
    }

    static u32 bail_key(const cell_t &c) {
        return c.opcode == 0x0F ? 256u + c.opcode2 : c.opcode;
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    enum term_kind : u32 { TK_RET, TK_CALL, TK_JCC, TK_JMP, TK_IND, TK_FAR, TK_OTHER, TK_CAPACITY };
    static constexpr const char *term_kind_name[8] = {"ret", "call", "jcc", "jmp",
                                                      "ind", "far", "other", "capacity"};
    static u32 terminal_kind(const native_block &nb) {
        if (!nb.icount || nb.cells.size() < nb.icount) return TK_OTHER;
        const cell_t &c = nb.cells[nb.icount - 1];
        const u8 op = c.opcode;
        if (op == 0xC2 || op == 0xC3) return TK_RET;
        if (op == 0xE8) return TK_CALL;
        if ((op >= 0x70 && op <= 0x7F) || (op >= 0xE0 && op <= 0xE3) ||
            (op == 0x0F && c.opcode2 >= 0x80 && c.opcode2 <= 0x8F))
            return TK_JCC;
        if (op == 0xE9 || op == 0xEB) return TK_JMP;
        if (op == 0xFF) {
            const u8 sub = (c.modrm >> 3) & 7;
            if (sub == 2 || sub == 4) return TK_IND; // near indirect call/jmp
            if (sub == 3 || sub == 5) return TK_FAR; // far indirect call/jmp
            return TK_OTHER; // INC/DEC/PUSH
        }
        if (op == 0xCA || op == 0xCB || op == 0xCF || op == 0x9A || op == 0xEA || op == 0xCC ||
            op == 0xCD || op == 0xCE)
            return TK_FAR; // far RET/IRET/far transfers/INT
        return TK_OTHER;
    }

#endif
    static void forget_slow_links(state &st, native_block *const *blocks, u32 count) {
        if (!st.slcache) return;
        const auto old_code = [&](const void *entry) {
            for (u32 n = 0; entry && n < count; ++n)
                if (blocks[n] && entry == blocks[n]->entry) return true;
            return false;
        };
        const auto forget = [&](u32 first, u32 number) {
            for (u32 n = first; n < first + number; ++n)
                if (old_code(st.slcache[n].entry)) st.slcache[n].entry = nullptr;
        };
        for (u32 n = 0; n < count; ++n)
            if (blocks[n] && blocks[n]->slow_set_count > native_block::slow_sets_kept) {
                forget(0, st.sl_entries);
                return;
            }
        for (u32 n = 0; n < count; ++n)
            for (u32 set = 0; blocks[n] && set < blocks[n]->slow_set_count; ++set)
                forget(blocks[n]->slow_sets[set] * st.sl_assoc, st.sl_assoc);
    }

    static u32 slow_link_set(u32 eip, u64 generation, u32 entries, u32 assoc) {
        const u32 mixed = (eip >> 2) ^ static_cast<u32>(generation) ^
                          static_cast<u32>(generation >> 32);
        return mixed & (entries / assoc - 1);
    }
