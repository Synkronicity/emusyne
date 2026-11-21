    static state *S(C *c) { return static_cast<state *>(c->native_state); }
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
    [[gnu::always_inline]] static inline void cprof(C *c, ccall_helper_kind kind) {
        auto *st = S(c);
        st->ccall_helper[kind]++;
        const uintptr_t pc = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        u32 slot = static_cast<u32>(((pc >> 2) * UINT64_C(11400714819323198485)) &
                                    (state::ccall_site_slots - 1));
        for (u32 probe = 0; probe < 8; probe++) {
            auto &sample = st->ccall_sites[(slot + probe) & (state::ccall_site_slots - 1)];
            if (sample.pc == pc) {
                sample.count++;
                return;
            }
            if (!sample.pc) {
                sample.pc = pc;
                sample.kind = kind;
                sample.count = 1;
                return;
            }
        }
        st->ccall_site_overflow++;
    }

    [[gnu::always_inline]] static inline void cprof_mem(C *c, u32 family, u64 seg64,
                                                        u64 off64, u32 size, bool write,
                                                        bool checked = false) {
        auto *st = S(c);
        const u32 seg = static_cast<u32>(seg64);
        const u32 off = static_cast<u32>(off64);
        if (family >= 4 || seg >= 6) return;
        st->ccall_mem_seg[family][seg]++;
        const u32 wi = size == 1 ? 0 : size == 2 ? 1 : size == 4                          ? 2 : 3;
        st->ccall_mem_width[family][wi]++;
        if (write ? c->segd[seg].flat_write : c->segd[seg].flat)
            st->ccall_mem_flat[family]++;
        if (checked) st->ccall_mem_checked[family]++;
        const u32 linear = c->segd[seg].base + off;
        if (size > 1 && (linear >> 12) != ((linear + size - 1) >> 12))
            st->ccall_mem_straddle[family]++;
        st->ccall_mem_linear_bin[family][linear >> 28]++;
        if (family == 1) {
            const u32 page_tag = (linear >> 12) + 1;
            u32 slot = (page_tag * 2654435761u) &
                       (state::ccall_write_page_slots - 1);
            for (u32 probe = 0; probe < 8; probe++) {
                auto &sample = st->ccall_write_pages[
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
            st->ccall_write_page_overflow++;
        }
    }
#endif
    static u64 h_read8(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 1, false);
#endif
        return c->template cached_read<u8, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_read16(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 2, false);
#endif
        return c->template cached_read<u16, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_read32(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 4, false);
#endif
        return c->template cached_read<u32, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_checked_read64(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 8, false, true);
#endif
        c->span_chk(static_cast<u32>(seg), static_cast<u32>(off), 8);
        const u32 lo = c->template cached_read<u32, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off));
        const u32 hi = c->template cached_read<u32, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off) + 4);
        return static_cast<u64>(lo) | (static_cast<u64>(hi) << 32);
    }

    static u64 h_checked_read8(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 1, false, true);
#endif
        return c->template cached_read<u8, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_checked_read16(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 2, false, true);
#endif
        return c->template cached_read<u16, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_checked_read32(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_CACHED);
        cprof_mem(c, 0, seg, off, 4, false, true);
#endif
        return c->template cached_read<u32, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static void h_write8(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 1, true);
#endif
        c->template cached_write<u8, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off), static_cast<u8>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 1);
#endif
    }

    static void h_write16(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 2, true);
#endif
        c->template cached_write<u16, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off), static_cast<u16>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 2);
#endif
    }

    static void h_write32(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 4, true);
#endif
        c->template cached_write<u32, false, false, false, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off), static_cast<u32>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 4);
#endif
    }

    static void h_checked_write8(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 1, true, true);
#endif
        c->template cached_write<u8, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u8>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 1);
#endif
    }

    static void h_checked_write16(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 2, true, true);
#endif
        c->template cached_write<u16, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u16>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 2);
#endif
    }

    static void h_checked_write32(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_CACHED);
        cprof_mem(c, 1, seg, off, 4, true, true);
#endif
        c->template cached_write<u32, false, false, false, false, false, true>(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u32>(v));
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof_write_result(c, seg, off, 4);
#endif
    }

    static u64 h_rd8(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_DIRECT);
        cprof_mem(c, 2, seg, off, 1, false);
#endif
        return c->rd8(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_rd16(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_DIRECT);
        cprof_mem(c, 2, seg, off, 2, false);
#endif
        return c->rd16(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static u64 h_rd32(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_READ_DIRECT);
        cprof_mem(c, 2, seg, off, 4, false);
#endif
        return c->rd32(static_cast<u32>(seg), static_cast<u32>(off));
    }

    static void h_wr8(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_DIRECT);
        cprof_mem(c, 3, seg, off, 1, true);
#endif
        c->wr8(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u8>(v));
    }

    static void h_wr16(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_DIRECT);
        cprof_mem(c, 3, seg, off, 2, true);
#endif
        c->wr16(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u16>(v));
    }

    static void h_wr32(C *c, u64 seg, u64 off, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_DIRECT);
        cprof_mem(c, 3, seg, off, 4, true);
#endif
        c->wr32(static_cast<u32>(seg), static_cast<u32>(off), static_cast<u32>(v));
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static void h_lockstep_raw_record(C *c, u32 linear, u64 value, u32 size, bool write) {
        if (!c->native_lockstep || !c->native_lockstep->active ||
            c->native_lockstep->replaying)
            return;
        auto &ls = *c->native_lockstep;
        ls.raw_access_seen = true;
        const auto translate = [&](u32 at) {
            u32 physical{};
            const bool valid = c->peek_translate(at, physical);
            if (!valid) [[unlikely]] {
                const u32 mapped = c->host_mmu_physical_page
                    ? __atomic_load_n(&c->host_mmu_physical_page[at >> 12], __ATOMIC_ACQUIRE)
                    : 0;
                physical = mapped ? ((mapped - 1) << 12) | (at & 0xFFFu) : 0xFFFFF000u;
                static u32 reports = 0;
                if (reports++ < 16)
                    fprintf(stderr,
                            "[x86-native-lockstep] raw recorder missing map lin=%08x "
                            "eip=%08x before=%u write=%u slot=%u/%08x\n",
                            at, c->regs.EIP, c->native_lockstep_retired_hint,
                            write ? 1u : 0u, mapped ? 1u : 0u, physical);
            }
            if ((physical >> 12) == 0) [[unlikely]] {
                static u32 zero_reports = 0;
                if (zero_reports++ < 16)
                    fprintf(stderr,
                            "[x86-native-lockstep] raw recorder page-zero lin=%08x phys=%08x "
                            "eip=%08x before=%u write=%u size=%u value=%016llx\n",
                            at, physical, c->regs.EIP, c->native_lockstep_retired_hint,
                            write ? 1u : 0u, size,
                            static_cast<unsigned long long>(value));
            }
            return physical;
        };
        auto &fifo = write ? ls.writes : ls.reads;
        u32 physical = translate(linear);
        for (u32 n = 0; n < size; n++) {
            if (n && ((linear + n) & 0xFFFu) == 0) physical = translate(linear + n) - n;
            fifo.push_back({physical + n, static_cast<u8>(value >> (n * 8)),
                            c->native_lockstep_retired_hint, 1});
        }
    }

    static void h_native_watch_raw_write(C *c, u32 linear, u64 value, u64 meta) {
        const auto &cfg = c->native_memory_watch_options;
        if (cfg.physical_bytes.empty()) return;
        const u64 master = c->cached_chain_master_cycles ? *c->cached_chain_master_cycles : 0;
        if (master < cfg.master_cycle_from || master >= cfg.master_cycle_to) return;
        FILE *out = cfg.output ? cfg.output : stderr;
        const u32 size = static_cast<u32>(meta & 0xffu);
        const u32 cell = static_cast<u32>((meta >> 8) & 0xffffu);
        const u32 site_eip = static_cast<u32>(meta >> 32);
        for (u32 n = 0; n < size; n++) {
            u32 physical{};
            if (!c->peek_translate(linear + n, physical)) continue;
            if (std::find(cfg.physical_bytes.begin(), cfg.physical_bytes.end(), physical) ==
                cfg.physical_bytes.end())
                continue;
            fprintf(out,
                    "[x86-native-watch] phys=%08x value=%02x linear=%08x size=%u "
                    "site=%08x cell=%u master=%llu cpu=%llu\n",
                    physical, static_cast<u8>(value >> (n * 8)), linear + n, size,
                    site_eip, cell, static_cast<unsigned long long>(master),
                    static_cast<unsigned long long>(c->cycles));
            fflush(out);
            if (cfg.stop_on_write) {
                fflush(stderr);
                std::_Exit(88);
            }
        }
    }

    static u64 h_lockstep_raw_read(C *c, u64 linear, u64 value, u64 size) {
        h_lockstep_raw_record(c, static_cast<u32>(linear), value, static_cast<u32>(size), false);
        return value;
    }

    static u64 h_native_watch_load(C *c, u64 host, u64 packed_address, u64 value) {
        const u32 offset = static_cast<u32>(packed_address);
        const u32 seg = static_cast<u32>(packed_address >> 32);
        const u32 linear = seg < 6 ? c->segd[seg].base + offset : offset;
        const auto &cfg = c->native_memory_watch_options;
        if (c->cycles < cfg.load_cpu_cycle_from ||
            (cfg.load_linear && linear != *cfg.load_linear)) return value;
        const u32 page = linear >> 12;
        const u32 off = linear & 0xFFFu;
        const auto &te = c->tlb[page & 2047u];
        u32 walked_physical{};
        const bool walked = c->peek_translate(linear, walked_physical);
        const u32 mapped = c->host_mmu_physical_page
            ? __atomic_load_n(&c->host_mmu_physical_page[page], __ATOMIC_ACQUIRE) : 0;
        u32 aperture_linear = 0xFFFF'FFFFu;
        aperture_linear = static_cast<u32>(host - reinterpret_cast<u64>(c->host_mmu_window));
        u32 dtlb_value{};
        const bool dtlb_value_valid = te.host_page && off <= 4096 - sizeof(dtlb_value);
        if (dtlb_value_valid) memcpy(&dtlb_value, te.host_page + off, sizeof(dtlb_value));
        FILE *out = cfg.output ? cfg.output : stderr;
        fprintf(out,
                "[x86-native-load-watch] eip=%08x linear=%08x aperture-linear=%08x "
                "host=%016llx raw=%08x walk-ok=%u walk-phys=%08x slot=%08x "
                "tlb-index=%u tag=%08x user-tag=%08x phys-page=%08x "
                "host-page=%016llx dtlb-value=%08x dtlb-value-valid=%u perm=%08x master=%llu cpu=%llu\n",
                cfg.load_eip.value_or(c->regs.EIP), linear, aperture_linear,
                static_cast<unsigned long long>(host), static_cast<u32>(value),
                walked ? 1u : 0u, walked_physical, mapped,
                page & 2047u, te.tag, te.user_tag, te.physical_page,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(te.host_page)),
                dtlb_value, dtlb_value_valid ? 1u : 0u, te.permissions,
                static_cast<unsigned long long>(c->cached_chain_master_cycles
                                                    ? *c->cached_chain_master_cycles : 0),
                static_cast<unsigned long long>(c->cycles));
        fflush(out);
        std::_Exit(89);
    }

    static void h_lockstep_raw_write(C *c, u64 linear, u64 value, u64 meta) {
        const u32 size = static_cast<u32>(meta & 0xffu);
        h_lockstep_raw_record(c, static_cast<u32>(linear), value, size, true);
        h_native_watch_raw_write(c, static_cast<u32>(linear), value, meta);
    }

    static void h_lockstep_raw_host_write(C *c, u64 host, u64 value, u64 meta) {
        const u32 linear = static_cast<u32>(
            host - reinterpret_cast<u64>(c->host_mmu_write_window));
        const u32 size = static_cast<u32>(meta & 0xffu);
        h_lockstep_raw_record(c, linear, value, size, true);
        h_native_watch_raw_write(c, linear, value, meta);
    }
#endif
    template<typename T, bool Checked>
    static u64 h_rmw_resolve(C *c, u64 seg, u64 off) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RMW_RESOLVE);
#endif
        if constexpr (!Checked) c->native_checked_write_self_invalidated = false;
        auto &access = [&]() -> typename C::template rmw_access<T> & {
            if constexpr (sizeof(T) == 1) return S(c)->rmw8;
            else if constexpr (sizeof(T) == 2) return S(c)->rmw16;
            else if constexpr (sizeof(T) == 4) return S(c)->rmw32;
            else return S(c)->rmw64;
        }();
        access = c->template resolve_rmw<T, false, false, true>(
            static_cast<u32>(seg), static_cast<u32>(off));
        c->native_rmw_direct_host =
            c->native_rmw_direct_commit_ok(access) ? access.ram : nullptr;
        return access.value;
    }

    static u64 h_rmw_resolve8(C *c, u64 seg, u64 off) { return h_rmw_resolve<u8, false>(c, seg, off); }
    static u64 h_rmw_resolve16(C *c, u64 seg, u64 off) { return h_rmw_resolve<u16, false>(c, seg, off); }
    static u64 h_rmw_resolve32(C *c, u64 seg, u64 off) { return h_rmw_resolve<u32, false>(c, seg, off); }
    static u64 h_rmw_resolve64(C *c, u64 seg, u64 off) { return h_rmw_resolve<u64, false>(c, seg, off); }
    static u64 h_checked_rmw_resolve8(C *c, u64 seg, u64 off) { return h_rmw_resolve<u8, true>(c, seg, off); }
    static u64 h_checked_rmw_resolve16(C *c, u64 seg, u64 off) { return h_rmw_resolve<u16, true>(c, seg, off); }
    static u64 h_checked_rmw_resolve32(C *c, u64 seg, u64 off) { return h_rmw_resolve<u32, true>(c, seg, off); }
    static u64 h_checked_rmw_resolve64(C *c, u64 seg, u64 off) { return h_rmw_resolve<u64, true>(c, seg, off); }

    static void h_rmw_commit8(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RMW_COMMIT);
#endif
        c->commit_rmw(S(c)->rmw8, static_cast<u8>(v));
    }

    static void h_rmw_commit16(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RMW_COMMIT);
#endif
        c->commit_rmw(S(c)->rmw16, static_cast<u16>(v));
    }

    static void h_rmw_commit32(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RMW_COMMIT);
#endif
        c->commit_rmw(S(c)->rmw32, static_cast<u32>(v));
    }

    static void h_rmw_commit64(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RMW_COMMIT);
#endif
        c->commit_rmw(S(c)->rmw64, v);
    }

    static u64 h_write_resolve(C *c, u64 seg, u64 off, u64 size) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_RESOLVE);
#endif
        c->native_checked_write_self_invalidated = false;
        const u32 s = static_cast<u32>(seg), o = static_cast<u32>(off);
        switch (size) {
            case 1:
                S(c)->rmw8 = c->template resolve_write<u8, false, false, true>(s, o);
                return 0;
            case 2:
                S(c)->rmw16 = c->template resolve_write<u16, false, false, true>(s, o);
                return 0;
            case 4:
                S(c)->rmw32 = c->template resolve_write<u32, false, false, true>(s, o);
                return 0;
            default:
                S(c)->rmw64 = c->template resolve_write<u64, false, false, true>(s, o);
                return 0;
        }
    }

    static u64 h_checked_write_resolve(C *c, u64 seg, u64 off, u64 size) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_WRITE_RESOLVE);
#endif
        const u32 s = static_cast<u32>(seg), o = static_cast<u32>(off);
        switch (size) {
            case 1: S(c)->rmw8 = c->template resolve_write<u8, false, false, true>(s, o); break;
            case 2: S(c)->rmw16 = c->template resolve_write<u16, false, false, true>(s, o); break;
            case 4: S(c)->rmw32 = c->template resolve_write<u32, false, false, true>(s, o); break;
            default: S(c)->rmw64 = c->template resolve_write<u64, false, false, true>(s, o); break;
        }
        return 0;
    }

    static void h_push32(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_PUSH32);
#endif
        c->push32(static_cast<u32>(v));
    }

    static u64 h_pop32(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_POP32);
#endif
        return c->pop32();
    }

    static void h_push16(C *c, u64 v) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_PUSH16);
#endif
        c->push16(static_cast<u16>(v));
    }

    static u64 h_pop16(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_POP16);
#endif
        return c->pop16();
    }

    static u64 h_mask_refresh(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_MASK_REFRESH);
#endif
        c->native_mask_refresh();
        return 0;
    }

    static u64 h_irq_boundary(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_IRQ_BOUNDARY);
#endif
        c->request_pending_interrupt_boundary();
        return 0;
    }

    static void h_ret_near32(C *c, u64 imm) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_RET32);
#endif
        const u32 target = (C::traits::isa386 && c->segd[SEG_SS].db)
                               ? c->rd32s(c->regs.ESP)
                               : c->rd32(SEG_SS, c->regs.SP);
        if (C::traits::isa386 && target > c->segd[SEG_CS].limit) c->fault(13);
        if (C::traits::isa386 && c->segd[SEG_SS].db) c->regs.ESP += 4 + static_cast<u32>(imm);
        else c->regs.SP += static_cast<u16>(4 + imm);
        c->regs.EIP = target;
    }

    // DIV/IDIV #DE rolls EIP back to the DIV and leaves the pre-instruction
    // registers/flags standing.
    static u64 h_div_de(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_DIV_DE);
#endif
        c->fault_keep_flags(0);
        return 1;
    }

    static u64 h_gp13(C *c) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_GP13);
#endif
        c->fault(13);
        return 1;
    }

    static u64 h_set_seg(C *c, u64 idx, u64 selector) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_SEG_LOAD);
#endif
        c->set_seg(static_cast<u32>(idx), static_cast<u16>(selector), true);
        if (idx == SEG_SS) c->interrupt_inhibit = true;
        return 0;
    }

    static u64 h_x87_apply_host_control(C *c) {
        c->fpu.apply_host_control();
        return 0;
    }

    static u64 h_mxcsr_take_host_status(C *c) { c->mxcsr_take_host_status(); return 0; }
    static u64 h_mxcsr_drop_host_status(C *c) { c->mxcsr_drop_host_status(); return 0; }

    static u64 h_sse_apply_rounding(C *c) {
        return c->fpu.apply_sse_rounding(c->mxcsr >> 13) ? 0 : 1;
    }

    static u64 X86_PARA_C_ABI h_para_exec_cell(C *c, u64 cell, u64 idx) {
        return c->native_exec_cell(reinterpret_cast<cell_t *>(cell), static_cast<u32>(idx), true);
    }

    static u64 X86_PARA_C_ABI h_para_device(C *c, u64 linear, u64 size, u64 mode) {
        return c->native_device_access(static_cast<u32>(linear), static_cast<u32>(size),
                                       static_cast<u32>(mode));
    }

    static u64 X86_PARA_C_ABI h_para_port(C *c, u64 port, u64 value, u64 mode) {
        return c->native_port_access(static_cast<u16>(port), static_cast<u32>(value),
                                     static_cast<u32>(mode));
    }

    static u64 X86_PARA_C_ABI h_para_invlpg(C *c, u64 linear) {
        c->native_invlpg(static_cast<u32>(linear));
        return 0;
    }

    static u64 X86_PARA_C_ABI h_para_cr0(C *c, u64 value) {
        c->native_write_cr0(static_cast<u32>(value));
        return 0;
    }

    static u64 h_exec_cell(C *c, u64 cell, u64 idx) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_EXEC_CELL);
#endif
        auto *decoded = reinterpret_cast<cell_t *>(cell);
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const u32 key = bail_key(*decoded) * 256u + decoded->modrm;
        S(c)->ccall_exec[key]++;
        const u32 op = decoded->opcode;
        if (op == 0x0F && decoded->opcode2 == 0xFF)
            S(c)->hypercall_exec[decoded->immediate0 & 0xFFu]++;
        if ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) {
            const u32 string_op = op <= 0xA7 ? op - 0xA4 : 4 + op - 0xAA;
            const u32 rep = decoded->rep == 0xF2 ? 1 : decoded->rep == 0xF3 ? 2 : 0;
            const u32 skey = (((string_op * 3 + rep) * 2 + decoded->osize32) * 2 +
                              decoded->asize32);
            S(c)->string_exec[skey]++;
        }
#endif
        return c->native_exec_cell(decoded, static_cast<u32>(idx));
    }

    static void h_hypercall(C *c, u64 fn) {
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_HYPERCALL);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        S(c)->hypercall_exec[fn & 0xFFu]++;
#endif
        c->executing_cell = nullptr;
        c->native_settle_dynamic = 0;
        if (!c->hypercall || !c->call_hypercall(static_cast<u8>(fn)))
            c->fault(6);
    }
#if defined(EMUSYNE_X64_PARA) && !defined(_WIN32)
    static void X86_PARA_C_ABI h_para_hypercall(C *c, u64 fn) { h_hypercall(c, fn); }
#endif

#include "../mir/helpers_x87.inc"
    enum : u32 {
        NP_TLB,
        NP_CPV,
        NP_CPS,
        NP_CWSTAMP,
        NP_CWBSTAMP,
        NP_PARITY,
        NP_HELPER_BASE,
    };
    enum class helper_call_policy : u8 {
        memory_slow_path,
        stack_slow_path,
        generic_cell_dispatch,
        host_service,
        ordinary_semantic_debt,
        x87_semantic_debt,
        state_slow_path,
        exception_slow_path,
        diagnostic,
    };
    struct helper_pointer {
        const void *target;
        helper_call_policy policy;
        constexpr helper_pointer(const void *target_, helper_call_policy policy_)
            : target(target_), policy(policy_) {}
    };
    static const auto &helper_pointers() {
#define X86_JIT_HELPER(target, policy) \
        helper_pointer{reinterpret_cast<const void *>(&target), helper_call_policy::policy}
        static const std::array p = {
            X86_JIT_HELPER(h_read8, memory_slow_path),
            X86_JIT_HELPER(h_read16, memory_slow_path),
            X86_JIT_HELPER(h_read32, memory_slow_path),
            X86_JIT_HELPER(h_checked_read8, memory_slow_path),
            X86_JIT_HELPER(h_checked_read16, memory_slow_path),
            X86_JIT_HELPER(h_checked_read32, memory_slow_path),
            X86_JIT_HELPER(h_checked_read64, memory_slow_path),
            X86_JIT_HELPER(h_write8, memory_slow_path),
            X86_JIT_HELPER(h_write16, memory_slow_path),
            X86_JIT_HELPER(h_write32, memory_slow_path),
            X86_JIT_HELPER(h_checked_write8, memory_slow_path),
            X86_JIT_HELPER(h_checked_write16, memory_slow_path),
            X86_JIT_HELPER(h_checked_write32, memory_slow_path),
            X86_JIT_HELPER(h_rd8, memory_slow_path),
            X86_JIT_HELPER(h_rd16, memory_slow_path),
            X86_JIT_HELPER(h_rd32, memory_slow_path),
            X86_JIT_HELPER(h_wr8, memory_slow_path),
            X86_JIT_HELPER(h_wr16, memory_slow_path),
            X86_JIT_HELPER(h_wr32, memory_slow_path),
            X86_JIT_HELPER(h_rmw_resolve8, memory_slow_path),
            X86_JIT_HELPER(h_rmw_resolve16, memory_slow_path),
            X86_JIT_HELPER(h_rmw_resolve32, memory_slow_path),
            X86_JIT_HELPER(h_rmw_resolve64, memory_slow_path),
            X86_JIT_HELPER(h_checked_rmw_resolve8, memory_slow_path),
            X86_JIT_HELPER(h_checked_rmw_resolve16, memory_slow_path),
            X86_JIT_HELPER(h_checked_rmw_resolve32, memory_slow_path),
            X86_JIT_HELPER(h_checked_rmw_resolve64, memory_slow_path),
            X86_JIT_HELPER(h_rmw_commit8, memory_slow_path),
            X86_JIT_HELPER(h_rmw_commit16, memory_slow_path),
            X86_JIT_HELPER(h_rmw_commit32, memory_slow_path),
            X86_JIT_HELPER(h_rmw_commit64, memory_slow_path),
            X86_JIT_HELPER(h_write_resolve, memory_slow_path),
            X86_JIT_HELPER(h_checked_write_resolve, memory_slow_path),
            X86_JIT_HELPER(h_push32, stack_slow_path),
            X86_JIT_HELPER(h_pop32, stack_slow_path),
            X86_JIT_HELPER(h_ret_near32, stack_slow_path),
            X86_JIT_HELPER(h_exec_cell, generic_cell_dispatch),
            X86_JIT_HELPER(h_hypercall, host_service),
            X86_JIT_HELPER(h_x87_reg<true>, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_mem<true>, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_reg<false>, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_mem<false>, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_spill32, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_spill64, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_spill_all32, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_spill_all64, x87_semantic_debt),
            X86_JIT_HELPER(h_x87_note_inline, state_slow_path),
            X86_JIT_HELPER(h_div_de, exception_slow_path),
            X86_JIT_HELPER(h_gp13, exception_slow_path),
            X86_JIT_HELPER(h_set_seg, state_slow_path),
            X86_JIT_HELPER(h_push16, stack_slow_path),
            X86_JIT_HELPER(h_pop16, stack_slow_path),
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            X86_JIT_HELPER(h_lockstep_raw_read, diagnostic),
            X86_JIT_HELPER(h_lockstep_raw_write, diagnostic),
            X86_JIT_HELPER(h_lockstep_raw_host_write, diagnostic),
            X86_JIT_HELPER(h_native_watch_load, diagnostic),
#endif
        };
#undef X86_JIT_HELPER
        return p;
    }
    static constexpr u32 helper_pointer_count =
        std::tuple_size_v<std::remove_cvref_t<decltype(helper_pointers())>>;
    static constexpr u32 NP_COUNT = NP_HELPER_BASE + helper_pointer_count;
    static_assert(NP_COUNT <= 64);
    static void install_native_pointers(C *c) {
        c->native_pointer[NP_TLB] = c->tlb.get();
        c->native_pointer[NP_CPV] = c->code_page_version.get();
        c->native_pointer[NP_CPS] = c->code_page_spans.get();
#if defined(PC_CODE_WRITE_PROFILE)
        c->native_pointer[NP_CWSTAMP] = c->code_write_frame_stamp.get();
        c->native_pointer[NP_CWBSTAMP] = c->code_write_bump_frame_stamp.get();
#else
        c->native_pointer[NP_CWSTAMP] = nullptr;
        c->native_pointer[NP_CWBSTAMP] = nullptr;
#endif
        c->native_pointer[NP_PARITY] = parity_table;
        const auto &p = helper_pointers();
        for (u32 n = 0; n < p.size(); n++)
            c->native_pointer[NP_HELPER_BASE + n] = p[n].target;
    }

    static u32 native_pointer_index(const void *p) {
        const auto &h = helper_pointers();
        for (u32 n = 0; n < h.size(); n++)
            if (h[n].target == p) return NP_HELPER_BASE + n;
        abort();
    }

    static u32 x87_fast_kind(const cell_t &c, u32 &size, bool &store) {
        size = 0;
        store = false;
        const u8 op = c.opcode;
        if (op < 0xD8 || op > 0xDF) return 0;
        const u8 m = c.modrm;
        const u8 rf = (m >> 3) & 7;
        const u32 i = m & 7;
        const u32 seg = static_cast<u32>(ea_seg(c));
        const bool is_reg = c.ea.is_reg;
        if (!is_reg) {
            switch (op) {
                case 0xD8: size = 4; return xk_pack(XK_ARITH_F32, rf, 0, false, seg, op, m);
                case 0xDC: size = 8; return xk_pack(XK_ARITH_F64, rf, 0, false, seg, op, m);
                case 0xDA: size = 4; return xk_pack(XK_ARITH_I32, rf, 0, false, seg, op, m);
                case 0xDE: size = 2; return xk_pack(XK_ARITH_I16, rf, 0, false, seg, op, m);
                case 0xD9:
                    if (rf == 0) { size = 4; return xk_pack(XK_FLD_F32, 0, 0, false, seg, op, m); }
                    if (rf == 2 || rf == 3) {
                        size = 4;
                        store = true;
                        return xk_pack(XK_FST_F32, 0, 0, rf == 3, seg, op, m);
                    }
                    if (rf == 5) { size = 2; return xk_pack(XK_FLDCW, 0, 0, false, seg, op, m); }
                    return 0; // /4,/6 env ops, /7 FSTCW
                case 0xDB:
                    if (rf == 0) { size = 4; return xk_pack(XK_FILD32, 0, 0, false, seg, op, m); }
                    if (rf == 2 || rf == 3) {
                        size = 4;
                        store = true;
                        return xk_pack(XK_FIST32, 0, 0, rf == 3, seg, op, m);
                    }
                    return 0; // /5,/7 are 80-bit
                case 0xDD:
                    if (rf == 0) { size = 8; return xk_pack(XK_FLD_F64, 0, 0, false, seg, op, m); }
                    if (rf == 2 || rf == 3) {
                        size = 8;
                        store = true;
                        return xk_pack(XK_FST_F64, 0, 0, rf == 3, seg, op, m);
                    }
                    return 0; // /4,/6 env ops, /7 FSTSW m16
                case 0xDF:
                    if (rf == 0) { size = 2; return xk_pack(XK_FILD16, 0, 0, false, seg, op, m); }
                    if (rf == 2 || rf == 3) {
                        size = 2;
                        store = true;
                        return xk_pack(XK_FIST16, 0, 0, rf == 3, seg, op, m);
                    }
                    if (rf == 5) { size = 8; return xk_pack(XK_FILD64, 0, 0, false, seg, op, m); }
                    return 0; // /4,/6 BCD, /7 FISTP64
                default: return 0;
            }
        }
        switch (op) {
            case 0xD8: return xk_pack(XK_ARITH_ST0R, rf, i, false, 0, op, m);
            case 0xDC:
                if (rf == X87::OP_cmp || rf == X87::OP_cmpp)
                    return xk_pack(XK_ARITH_ST0R, rf, i, false, 0, op, m);
                return xk_pack(XK_ARITH_STI, rf, i, false, 0, op, m);
            case 0xDE:
                if (m == 0xD9) return xk_pack(XK_FCOMPP, 0, 0, false, 0, op, m);
                return xk_pack(XK_ARITH_STI, rf, i, true, 0, op, m);
            case 0xDA:
                return m == 0xE9 ? xk_pack(XK_FUCOMPP, 0, 0, false, 0, op, m) : 0;
            case 0xD9:
                if (rf == 0) return xk_pack(XK_FLD_ST, 0, i, false, 0, op, m);
                if (rf == 1) return xk_pack(XK_FXCH, 0, i, false, 0, op, m);
                if (m == 0xE0) return xk_pack(XK_FCHS, 0, 0, false, 0, op, m);
                if (m == 0xE1) return xk_pack(XK_FABS, 0, 0, false, 0, op, m);
                if (m == 0xE4) return xk_pack(XK_FTST, 0, 0, false, 0, op, m);
                return 0; // FNOP, FXAM, constants and transcendentals
            case 0xDD:
                if (rf == 0) return xk_pack(XK_FFREE, 0, i, false, 0, op, m);
                if (rf == 2 || rf == 3) return xk_pack(XK_FST_ST, 0, i, rf == 3, 0, op, m);
                if (rf == 4 || rf == 5) return xk_pack(XK_FUCOM, 0, i, rf == 5, 0, op, m);
                return 0;
            default:
                return 0; // DB reg forms FNCLEX/FNINIT/... and DF reg forms
        }
    }
