    static bool ci_single_clock_terminal(core<V> &cpu, u64 start_cpu, u64 start_master) {
        u64 master = start_master;
        cpu.cycles = start_cpu;
        cpu.cached_chain_active = true;
        cpu.cached_chain_master_cycles = &master;
        cpu.cached_chain_deadline = master + 1;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        cpu.cached_chain_settled_cells = 0;
#endif
        cpu.begin_ci_clock(&master);
        typename core<V>::decoded_cell terminal{};
        terminal.immediate0 = 7;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        core<V>::template cached_block_end<true, false, false>(&cpu, &terminal);
#else
        core<V>::template cached_block_end<false, false, false>(&cpu, &terminal);
#endif
        // The terminal updates only the scheduler cursor. Timestamp consumers
        // still see the correct, independently based CPU epoch before exit.
        bool ok = master == start_master + 7 && cpu.cycles == start_cpu &&
                  cpu.cpu_clock() == start_cpu + 7 && cpu.virtual_end();
        cpu.end_ci_clock();
        ok &= cpu.cycles == start_cpu + 7 && !cpu.ci_clock_source;
        cpu.cached_chain_active = false;
        cpu.cached_chain_master_cycles = nullptr;
        if (!ok) puts("FAIL CI terminal duplicated/lost CPU clock accounting");
        return ok;
    }

    static bool ci_single_clock_fault(core<V> &cpu, u64 start_cpu, u64 start_master,
                                       bool suspended_entry) {
        u64 master = start_master;
        cpu.cycles = start_cpu;
        cpu.cached_chain_master_cycles = &master;
        cpu.begin_ci_clock(&master);
        master += 7; // completed earlier CI edge, not yet materialized in cycles
        cpu.cached_chain_active = !suspended_entry;
        cpu.native_executing = false;
        cpu.executing_cell = nullptr;
        cpu.d = {};
        cpu.d.cyc = 71; // exception delivery, with no completed local prefix
        // The sensitive-entry wrapper suspends the chain while executing one
        // decoded cell. A guest fault skips its normal chain restoration.
        const u32 consumed = cpu.finish_fault_step();
        const u32 settled = cpu.settle_virtual_block_escape(consumed, true);
        master += settled;
        const bool ok = consumed == 71 && settled == 71 &&
                        master == start_master + 78 && cpu.cycles == start_cpu + 78 &&
                        cpu.cpu_clock() == start_cpu + 78 && !cpu.ci_clock_source;
        cpu.cached_chain_active = false;
        cpu.cached_chain_master_cycles = nullptr;
        if (!ok)
            printf("FAIL CI fault clock suspended=%u cpu=%llu expected=%llu master=%llu\n",
                   suspended_entry, (unsigned long long)cpu.cycles,
                   (unsigned long long)(start_cpu + 78), (unsigned long long)master);
        return ok;
    }

    static bool ci_helper_projection_permissions(core<V> &cpu, u32 linear,
                                                 bool chain, bool write) {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        cpu.cached_chain_active = chain;
        cpu.cached_chain_host_mmu = true;
        cpu.cached_chain_force_checked = false;
        const u32 page = linear >> 12;
        cpu.host_mmu_mapping_flags[page] = 0;
        cpu.host_mmu_physical_page[page] = 0;
        cpu.host_mmu_permissions[page] = 0;
        cpu.host_mmu_pte_address[page] = 0;
        cpu.tlb[page & 2047] = {};
        // native_exec_cell temporarily suspends the CI chain while invoking
        // one decoded helper. Its first read must publish the same translation
        // metadata as a fault in a live chain before either installs an alias.
        const auto access = cpu.prepare_host_access(linear, 4, write);
        const auto &owner = cpu.tlb[page & 2047];
        bool ok = access.host && access.translated && access.physical == linear &&
                  owner.tag == page + 1 &&
                  cpu.host_mmu_permissions[page] == (owner.permissions | 0x80u) &&
                  cpu.host_mmu_pte_address[page] == owner.pte_address;
        if (ok && (owner.permissions & 2)) {
            // The next raw write must reuse the valid readable mapping, not
            // treat missing host permission metadata as a guest protection fault.
            cpu.cached_chain_active = true;
            u32 physical = UINT32_MAX;
            const int reason = X86_FAULT_SETJMP(cpu.fault_context());
            if (!reason) ok = cpu.host_mmu_translate(linear, true, physical);
            ok &= !reason && physical == linear &&
                  (cpu.host_mmu_permissions[page] & 0x87u) == 0x87u;
        }
        if (!ok)
            printf("FAIL helper projection chain=%u write=%u flags=%02x perm=%02x "
                   "owner-perm=%02x pte=%08x/%08x\n", chain, write,
                   cpu.host_mmu_mapping_flags[page], cpu.host_mmu_permissions[page],
                   owner.permissions, cpu.host_mmu_pte_address[page], owner.pte_address);
        cpu.cached_chain_active = false;
        return ok;
#else
        return true;
#endif
    }

    static bool ci_helper_projection_eligibility(core<V> &cpu, u32 linear, u32 mode) {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        const u32 cr0 = cpu.regs.CR0;
        const u8 cpl = cpu.segd[SEG_CS].pl;
        cpu.cached_chain_active = false;
        cpu.cached_chain_host_mmu = true;
        const u32 page = linear >> 12;
        cpu.host_mmu_mapping_flags[page] = 0;
        cpu.host_mmu_physical_page[page] = 0;
        cpu.host_mmu_permissions[page] = 0;
        cpu.tlb[page & 2047] = {};
        if (mode == 0) cpu.segd[SEG_CS].pl = 0;
        else if (mode == 1) cpu.set_access_cpl(0);
        else cpu.regs.CR0 &= ~0x80000000u;
        const auto access = cpu.prepare_host_access(linear, 4, false);
        // Ordinary paged CPL0, including Xbox game code, where the host admits it: Windows x64
        // does through supervisor projections, which this fixture has none of.
        const bool projected = mode == 0 && cpu.host_mmu_cpl_admitted();
        const bool ok = access.translated && access.physical == linear &&
            (projected ? access.host == cpu.host_mmu_window + linear &&
                         (cpu.host_mmu_permissions[page] & 0x80u) != 0
                       : !access.host && cpu.host_mmu_mapping_flags[page] == 0 &&
                         cpu.host_mmu_permissions[page] == 0);
        cpu.clear_access_cpl();
        cpu.segd[SEG_CS].pl = cpl;
        cpu.regs.CR0 = cr0;
        if (!ok) printf("FAIL helper projection eligibility mode=%u\n", mode);
        return ok;
#else
        return true;
#endif
    }

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static bool ci_trace_frame_flush(core<V> &cpu) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) || (defined(__APPLE__) && defined(__aarch64__))
        FILE *files[3] = {tmpfile(), tmpfile(), tmpfile()};
        if (!files[0] || !files[1] || !files[2]) {
            for (FILE *file : files) if (file) fclose(file);
            return false;
        }
        auto *old_trace = cpu.trace_hash_file;
        auto *old_fault = cpu.fault_log_file;
        auto *old_irq = cpu.interrupt_log_file;
        cpu.trace_hash_file = files[0];
        cpu.fault_log_file = files[1];
        cpu.interrupt_log_file = files[2];
        char data[32]{};
        bool ok = true;
        for (u32 n = 1; n < 3; ++n) {
            setvbuf(files[n], nullptr, _IOFBF, 4096);
            fputs("pending-record\n", files[n]);
            ok &= pread(fileno(files[n]), data, sizeof(data), 0) == 0;
        }
        cpu.trace_frame_boundary(1, 42, 0, false);
        for (u32 n = 1; n < 3; ++n)
            ok &= pread(fileno(files[n]), data, sizeof(data), 0) == 15 &&
                memcmp(data, "pending-record\n", 15) == 0;
        cpu.trace_hash_file = old_trace;
        cpu.fault_log_file = old_fault;
        cpu.interrupt_log_file = old_irq;
        for (FILE *file : files) fclose(file);
        return ok;
#else
        return true;
#endif
    }

#endif

    static bool ci_native_rf_entry(core<V> &cpu, u8 *mem, bool prefix) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        constexpr u32 entry = 0x1000;
        const u8 code[] = {0x40, 0xE9, 0xFA, 0x3F, 0, 0}; // INC EAX; JMP 5000
        memcpy(mem + entry, code, sizeof(code));
        cpu.native_threshold = 100000;
        cpu.set_native_enabled(true);
        cpu.cached_decode_cfg_enabled = false;
        cpu.cached_decode_cycle_divisor = 0;
        cpu.regs.EIP = entry;
        cpu.begin_virtual_block();
        cpu.compile_pending_cached_block();
        auto *owner = cpu.active_cached_block;
        if (!owner || owner->instruction_count != 2 || !cpu.native_state) return false;
        auto *arena = owner->cells.data();
        cpu.regs.EAX = 10;
        cpu.regs.F.unpack(0x10002);
        cpu.rf_pending_clear = true;
        cpu.native_mask_refresh();
        cpu.cycles = 0;
        cpu.cached_chain_active = true;
        cpu.virtual_end() = false;
        u64 master = 0; const i64 event = 1;
        cpu.begin_scheduler_slice(&master, &event, 1);
        cpu.cached_chain_master_cycles = &master;
        cpu.begin_ci_clock(&master);
        cpu.cached_chain_next_event = &event;
        cpu.cached_chain_fallback_deadline = cpu.cached_chain_deadline = 1;
        // Model the native driver's rejected admission returning a CI owner.
        // This bypasses run()'s scheduler-entry handling deliberately: the
        // dedicated crossing must handle the returned owner's RF state itself.
        struct alignas(16) prefix_storage {
            typename core<V>::decoded_block *owner;
            typename core<V>::cached_insfunc exec;
            u64 body[2];
        } landing{owner, nullptr, {}};
        const int reason = X86_FAULT_SETJMP(cpu.fault_context());
        if (!reason) {
            if (prefix)
                core<V>::template cached_block_prefix_entry<true, false>(
                    &cpu, reinterpret_cast<typename core<V>::decoded_cell *>(landing.body));
            else
                core<V>::template cached_block_tier_entry<true, false>(
                    &cpu, reinterpret_cast<typename core<V>::decoded_cell *>(&owner->jit_dispatch));
        }
        cpu.end_ci_clock();
        const bool ok = !reason && !cpu.regs.F.RF && !cpu.rf_pending_clear &&
            cpu.regs.EAX == 11 && cpu.regs.EIP == 0x5000 && master &&
            cpu.cycles == master && owner->cells.data() == arena && cpu.virtual_end();
        if (!ok) printf("FAIL native-to-CI RF entry prefix=%u rf=%u pending=%u "
                        "eip=%x eax=%u fault=%d\n", prefix, cpu.regs.F.RF,
                        cpu.rf_pending_clear, cpu.regs.EIP, cpu.regs.EAX, reason);
        cpu.end_virtual_block();
        return ok;
#else
        return true;
#endif
    }

    static bool ci_hot_mapping_qualification(core<V> &cpu) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const u32 cr0 = cpu.regs.CR0;
        cpu.regs.CR0 &= ~0x80000000u;
        cpu.native_mask_refresh();
        const bool rejected = !cpu.native_host_dispatch_prepare_user_bank() &&
                              cpu.native_host_dispatch_seen_keys == 0;
        cpu.regs.CR0 = cr0;
        cpu.native_mask_refresh();
        return rejected && cpu.native_host_dispatch_prepare_user_bank();
#else
        return true;
#endif
    }

    static bool ci_cold_owner_hot_binding(core<V> &cpu, u8 *mem, u64 &cases) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        constexpr u32 entry = 0x1000, data = 0x40000, delta = 0x1000;
        cpu.set_native_enabled(false);
        cpu.cached_decode_cfg_enabled = false;
        cpu.cached_decode_cycle_divisor = 0;
        if (!cpu.native_host_dispatch_prepare_user_bank()) return false;
        const u8 code[] = {0xA1,0,0,4,0, 0xA3,4,0,4,0, 0xE9,0xF1,0x3F,0,0};
        memcpy(mem + entry, code, sizeof(code));
        cpu.segd[SEG_DS].base = delta;
        cpu.segd[SEG_DS].flat = cpu.segd[SEG_DS].flat_write = false;
        cpu.native_mask_refresh();
        cpu.regs.EIP = entry;
        cpu.begin_virtual_block();
        cpu.compile_pending_cached_block();
        auto *const owner = cpu.active_cached_block;
        if (!owner || owner->instruction_count != 3) return false;
        auto *const arena = owner->cells.data();
        const auto original = owner->cells;
        const auto unqualified = arena[0].exec;
        bool ok = true;
        for (u32 phase = 0; phase < 4; ++phase) {
            const bool cold = !(phase & 1);
            cpu.segd[SEG_DS].base = cold ? delta : 0;
            cpu.segd[SEG_DS].flat = cpu.segd[SEG_DS].flat_write = !cold;
            cpu.native_mask_refresh();
            const u32 expected = cold ? 0x55667788 : 0x11223344;
            memcpy(mem + data + (cold ? delta : 0), &expected, 4);
            memset(mem + data + 4, 0, 4); memset(mem + data + delta + 4, 0, 4);
            cpu.regs.EIP = entry; cpu.regs.EAX = 0;
            cpu.cycles = 0; cpu.virtual_end() = false;
            cpu.cached_chain_active = true;
            cpu.cached_chain_settled_cycles = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_settled_cells = cpu.cached_chain_retired = 0;
#endif
            u64 master = 0; const i64 event = 1;
            cpu.begin_scheduler_slice(&master, &event, 1);
            cpu.cached_chain_master_cycles = &master;
            cpu.begin_ci_clock(&master);
            cpu.cached_chain_next_event = &event;
            cpu.cached_chain_fallback_deadline = cpu.cached_chain_deadline = 1;
            const int reason = X86_FAULT_SETJMP(cpu.fault_context());
            if (!reason) {
                cpu.native_publish_dispatch(*owner);
                owner->ci_dispatch.exec(&cpu,
                    reinterpret_cast<typename core<V>::decoded_cell *>(&owner->ci_dispatch));
            }
            cpu.end_ci_clock();
            u32 actual = 0;
            memcpy(&actual, mem + data + (cold ? delta : 0) + 4, 4);
            ++cases;
            ok &= !reason && actual == expected && cpu.regs.EAX == expected &&
                cpu.regs.EIP == 0x5000 && master && cpu.virtual_end() &&
                arena == owner->cells.data() && owner->cells.size() == original.size();
            for (u32 n = 0; n < original.size(); ++n) {
                auto cell = arena[n]; cell.exec = original[n].exec;
                ok &= memcmp(&cell, &original[n], sizeof(cell)) == 0;
            }
            if (!cold) {
                ++cases;
                ok &= owner->ci_required_mask != 0 && arena[0].exec != unqualified &&
                    !owner->ci_checked_bound() && owner->host_dispatch_ci_landing;
            }
        }
        cpu.end_virtual_block();
        if (!ok) printf("FAIL cold-compiled owner did not acquire HOT CI templates\n");
        return ok;
#else
        return true;
#endif
    }

    static bool ci_prefix_selection(core<V> &cpu, u8 *mem, u64 &cases) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        constexpr u32 entry = 0x1fff, destination = 0x5000;
        cpu.set_native_enabled(false);
        cpu.cached_decode_cfg_enabled = false;
        cpu.cached_decode_instruction_limit = 64;
        cpu.cached_decode_cycle_divisor = 0;
        // One instruction spans the boundary; its owner requires BOTH fetch proofs.
        const u8 code[] = {0xB8,0x78,0x56,0x34,0x12,0xE9,0xF7,0x2F,0,0};
        memcpy(mem + entry, code, sizeof(code));
        cpu.regs.EIP = entry;
        cpu.begin_virtual_block();
        cpu.compile_pending_cached_block();
        auto *const owner = cpu.active_cached_block;
        if (!owner || owner->page_count != 2) return false;
        auto *const arena = owner->cells.data();
        const auto cold = &core<V>::template cached_block_fetch_prefix_entry<false>;
        const auto selected = [&] { return cpu.template select_ci_block_entry<true, false>(*owner); };
        const auto pte_address = [&](u32 linear) {
            u32 pde = 0;
            memcpy(&pde, mem + (cpu.regs.CR3 & ~0xfffu) + ((linear >> 22) * 4), 4);
            return (pde & ~0xfffu) + (((linear >> 12) & 1023) * 4);
        };
        const auto clear_a = [&](u32 linear) { mem[pte_address(linear)] &= ~0x20u; };
        const auto has_a = [&](u32 linear) { return (mem[pte_address(linear)] & 0x20u) != 0; };
        const auto run_entry = [&] {
            cpu.regs.EIP = entry; cpu.regs.EAX = 0;
            cpu.cycles = 0; cpu.virtual_end() = false;
            cpu.cached_chain_active = true;
            cpu.cached_chain_settled_cycles = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_settled_cells = cpu.cached_chain_retired = 0;
#endif
            u64 master = 0; const i64 event = 1;
            cpu.begin_scheduler_slice(&master, &event, 1);
            cpu.cached_chain_master_cycles = &master;
            cpu.begin_ci_clock(&master);
            cpu.cached_chain_next_event = &event;
            cpu.cached_chain_fallback_deadline = cpu.cached_chain_deadline = 1;
            struct alignas(16) prefix {
                typename core<V>::decoded_block *owner;
                typename core<V>::cached_insfunc exec;
                u64 body[2];
            } landing{owner, selected(), {}};
            const int reason = X86_FAULT_SETJMP(cpu.fault_context());
            if (!reason)
                landing.exec(&cpu, reinterpret_cast<typename core<V>::decoded_cell *>(landing.body));
            cpu.end_ci_clock();
            return !reason && cpu.virtual_end() && master && cpu.regs.EAX == 0x12345678 &&
                cpu.regs.EIP == destination && cpu.active_cached_block == owner &&
                owner->cells.data() == arena;
        };
        bool ok = true;
        const auto check = [&](bool pass) { ++cases; ok &= pass; };
        cpu.invalidate_fetch_a_cache(); clear_a(entry); clear_a(entry + 1);
        check(selected() == cold);
        check(run_entry());
        check(has_a(entry) && has_a(entry + 1) && cpu.cached_block_fetch_proven(*owner));
        const auto warm = selected();
        check(warm != cold);
        check(run_entry() && selected() == warm);

        // Revoke ONLY the suffix proof: the start page alone must not qualify P.
        cpu.fetch_a_cache[((entry + 1) >> 12) & (cpu.fetch_a_cache_size - 1)].tag = 0;
        clear_a(entry + 1);
        check(cpu.fetch_a_entry_proven(entry) && selected() == cold);
        check(run_entry() && has_a(entry + 1) && selected() == warm);

        // The synthetic backend can refuse the watch. This must stay cold without
        // recursively redispatching P, recompiling, or skipping the second page.
        auto saved_track = cpu.host_mmu_track_page_table;
        cpu.host_mmu_track_page_table = nullptr;
        cpu.invalidate_fetch_a_cache(); clear_a(entry + 1);
        check(run_entry() && has_a(entry + 1) && selected() == cold);
        check(run_entry() && selected() == cold);
        cpu.host_mmu_track_page_table = saved_track;
        check(run_entry() && selected() == warm);

        // A cold native family selects its warm-up template. CI-only does not.
        cpu.native_threshold = 100000;
        cpu.set_native_enabled(true);
        cpu.native_attach(*owner);
        check(cpu.native_state && owner->native_family && !owner->native_live &&
              selected() != cold && selected() != warm);
        check(run_entry());
        cpu.end_virtual_block();
        if (!ok) printf("FAIL CI structural prefix selection (%llu checks)\n",
                        static_cast<unsigned long long>(cases));
        return ok;
#else
        return true;
#endif
    }

    // Same-owner policy transitions must select another template, not another
    // decoded graph or a runtime branch in each raw instruction body.
    static bool ci_binding_roundtrip(core<V> &cpu, u8 *mem, bool cfg, bool prefix,
                                     bool promote_while_checked, u64 &cases) {
        constexpr u32 entry = 0x1000, data = 0x40000, delta = 0x1000;
        cpu.set_native_enabled(false);
        cpu.extended_mode_key_enabled = true;
        cpu.software_mmu_enabled = true;
        cpu.cached_decode_instruction_limit = 64;
        cpu.cached_decode_cycle_divisor = cfg ? 2200 : 0;
        cpu.cached_decode_cfg_enabled = cfg;
        if (cfg && !cpu.configure_cached_block_clock(300'000'000)) return false;
        // Keep the graph-binding test eligible for native CFG lowering. Moffs
        // A1/A3 deliberately select linear owners; their coverage belongs to
        // the production CFG-fallback contract, not this rebinding test.
        std::vector<u8> code = cfg
            ? std::vector<u8>{0x8B,0x05,0,0,4,0, 0x89,0x05,4,0,4,0,
                              0x89,0x05,8,0,4,0}
            : std::vector<u8>{0xA1,0,0,4,0, 0xA3,4,0,4,0, 0xA3,8,0,4,0};
        if (cfg) code.insert(code.end(), {0x85,0xC0,0x74,3,0x43,0xEB,1,0x42});
        code.insert(code.end(), {0xE9,0,0,0,0});
        const u32 displacement = 0x5000 - (entry + code.size());
        memcpy(code.data() + code.size() - 4, &displacement, 4);
        memcpy(mem + entry, code.data(), code.size());
        cpu.regs.EIP = entry;
        cpu.native_mask_refresh();
        cpu.begin_virtual_block();
        cpu.compile_pending_cached_block();
        auto *const owner = cpu.active_cached_block;
        if (!owner || bool(owner->region_data()) != cfg || !owner->ci_required_mask) {
            printf("FAIL CI callable setup cfg=%u prefix=%u checked-promotion=%u "
                   "owner=%u graph=%u mask=%llx\n", cfg, prefix, promote_while_checked,
                   owner != nullptr, owner && owner->region_data(),
                   owner ? static_cast<unsigned long long>(owner->ci_required_mask) : 0ull);
            cpu.end_virtual_block();
            return false;
        }
        auto *const arena = owner->cells.data();
        auto *const graph = owner->region_data();
        const auto original = owner->cells;
        const u32 promoted = graph ? graph->node_cells[1] : 1;
        const u32 other_store = graph ? graph->node_cells[2] : 2;
        const auto fingerprint = core<V>::logical_key_of(*owner);
        bool ok = true;
        for (u32 phase = 0; phase < 6; ++phase) {
            const bool checked = phase == 1 || phase == 4;
            if (phase == 3 && !promote_while_checked)
                cpu.promote_ci_checked_write(*owner, promoted);
            cpu.segd[SEG_DS].base = checked ? delta : 0;
            cpu.segd[SEG_DS].flat = cpu.segd[SEG_DS].flat_write = !checked;
            cpu.native_mask_refresh();
            const u32 expected = checked ? 0x55667788u : 0x11223344u;
            const u32 other = checked ? 0x11223344u : 0x55667788u;
            memcpy(mem + data + (checked ? delta : 0), &expected, 4);
            memcpy(mem + data + (checked ? 0 : delta), &other, 4);
            memset(mem + data + 4, 0, 8); memset(mem + data + delta + 4, 0, 8);
            cpu.regs.EIP = entry; cpu.regs.EAX = 0;
            cpu.cycles = 0; cpu.virtual_end() = false;
            cpu.cached_chain_active = true;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_retired = cpu.cached_chain_settled_cells = 0;
#endif
            cpu.cached_chain_settled_cycles = 0;
            u64 master = 0; const i64 event = 1;
            cpu.begin_scheduler_slice(&master, &event, 1);
            cpu.cached_chain_master_cycles = &master;
            cpu.begin_ci_clock(&master);
            cpu.cached_chain_next_event = &event;
            cpu.cached_chain_fallback_deadline = cpu.cached_chain_deadline = 1;
            const int reason = X86_FAULT_SETJMP(cpu.fault_context());
            if (!reason) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                if (prefix) {
                    // Exercise the exact P-16/P-8 prefix ABI. The real published
                    // landing's callable is also checked below when present.
                    struct alignas(16) test_prefix {
                        typename core<V>::decoded_block *owner;
                        typename core<V>::cached_insfunc exec;
                        u64 body[2];
                    } landing{owner, cpu.template select_ci_block_entry<true, false>(*owner), {}};
                    landing.exec(&cpu, reinterpret_cast<typename core<V>::decoded_cell *>(landing.body));
                } else
#endif
                owner->ci_dispatch.exec(&cpu,
                    reinterpret_cast<typename core<V>::decoded_cell *>(&owner->ci_dispatch));
            }
            ++cases;
            cpu.end_ci_clock();
            ok &= !reason && cpu.regs.EAX == expected && cpu.virtual_end() && master &&
                arena == owner->cells.data() && graph == owner->region_data() &&
                fingerprint == core<V>::logical_key_of(*owner) &&
                owner->ci_checked_bound() == checked && owner->cells.size() == original.size();
            for (u32 offset : {4u, 8u}) {
                u32 value = 0, untouched = 0;
                memcpy(&value, mem + data + (checked ? delta : 0) + offset, 4);
                memcpy(&untouched, mem + data + (checked ? 0 : delta) + offset, 4);
                ok &= value == expected && untouched == 0;
            }
            ok &= (arena[0].exec != original[0].exec) == checked;
            ok &= (arena[other_store].exec != original[other_store].exec) == checked;
            ok &= (arena[promoted].exec != original[promoted].exec) ==
                (checked || phase >= (promote_while_checked ? 2u : 3u));
            for (u32 n = 0; n < original.size(); ++n) {
                auto actual = arena[n];
                actual.exec = original[n].exec;
                actual.prefix_cycles &= ~core<V>::decoded_cell_checked_write;
                ok &= memcmp(&actual, &original[n], sizeof(actual)) == 0;
            }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if (owner->host_dispatch_ci_landing) {
                typename core<V>::cached_insfunc installed;
                memcpy(&installed, static_cast<u8 *>(owner->host_dispatch_ci_landing) - 8, 8);
                ok &= installed == cpu.template select_ci_block_entry<true, false>(*owner);
            }
#endif
            if (!ok) {
                printf("FAIL CI callable roundtrip cfg=%u prefix=%u phase=%u fault=%d "
                    "eax=%08x expected=%08x bound=%u mask=%llx\n", cfg, prefix, phase,
                    reason, cpu.regs.EAX, expected, owner->ci_checked_bound(),
                    (unsigned long long)(cpu.native_state_mask & owner->ci_required_mask));
                break;
            }
            // Promotion may happen while originals are saved by temporary
            // rejection. Restoration must not resurrect this store's raw copy.
            if (phase == 1 && promote_while_checked)
                cpu.promote_ci_checked_write(*owner, promoted);
        }
        cpu.end_virtual_block();
        return ok;
    }
