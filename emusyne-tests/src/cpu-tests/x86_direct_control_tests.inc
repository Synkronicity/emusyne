// Included inside x86_region_test_access. Synthetic one-cell differential gate:
// the existing decoded CI body is the oracle, never the ordinary interpreter.
    static bool direct_control_family(core<V> &cpu, core<V> &reference,
                                      u8 *mem, u8 *reference_mem, u64 &cases) {
        std::array<bool, 512> covered{};
        for (u32 code = 0; code < 512; ++code)
        for (bool memory : {false, true}) for (bool wide : {false, true})
        for (bool address32 : {false, true}) for (u8 mode : {0, 1, 2, 3})
        for (u32 trial = 0; trial < 16; ++trial) {
            // Modes: checked SS16/SS32, flat raw SS32, expand-down raw SS32.
            const bool ss32 = mode != 0;
            const u8 reg = trial & 7;
            typename core<V>::decoded_cell_build build{};
            build.opcode = code < 256 ? code : 0x0F;
            build.opcode2 = code < 256 ? 0 : code & 255;
            build.osize32 = wide;
            build.asize32 = build.ea.address32 = address32;
            build.modrm = memory ? (reg << 3) | 4 : 0xC0 | (reg << 3) | reg;
            build.subop = reg;
            build.ea.is_reg = !memory;
            build.ea.base = 4; // POP memory must use the post-pop ESP.
            build.ea.index = 0xFF;
            build.ea.default_seg = SEG_DS;
            build.ea.displacement = 64;
            build.has_modrm = build.has_ea = code == 0x8F || code == 0xFF;
            build.immediate_count = 1;
            build.immediate0 = (trial & 1) ? 7 : 0xFFF8;
            if (code == 0xC8) {
                build.immediate_count = 2;
                build.immediate0 = 16;
                build.ea.displacement = trial & 3;
            }
            build.length = 4;
            build.modeled_cycles = 7;
            for (auto *c : {&cpu, &reference}) {
                c->extended_mode_key_enabled = mode >= 2;
                c->software_mmu_enabled = true;
                for (u32 seg : {u32(SEG_CS), u32(SEG_DS), u32(SEG_SS)}) {
                    c->segd[seg].base = 0;
                    c->segd[seg].limit = 0xFFFFFFFFu;
                    c->segd[seg].ed = false;
                    c->segd[seg].valid = c->segd[seg].wr = true;
                    c->segd[seg].flat = c->segd[seg].flat_write = true;
                    c->segd[seg].db = true;
                }
                c->segd[SEG_SS].db = ss32;
                if (mode == 3) for (u32 seg : {u32(SEG_DS), u32(SEG_SS)}) {
                    c->segd[seg].ed = true; c->segd[seg].limit = 0x7EFF;
                    c->segd[seg].flat = c->segd[seg].flat_write = false;
                }
                c->segd[SEG_CS].db = address32;
                c->cached_chain_active = true;
                c->cached_chain_host_mmu = mode >= 2;
                c->cached_chain_force_checked = false;
                c->rf_pending_clear = false;
                c->native_executing = false;
                c->native_code_write_ci_resume_exit_after_retry = false;
                c->virtual_end() = false;
                c->cycles = 100;
                for (u32 r = 0; r < 8; ++r) *c->reg32[r] = 0x12344000u + r * 17;
                c->regs.ECX = trial & 3;
                c->regs.ESP = (trial & 4) ? 0x9001 : 0x8080;
                if (!ss32 && !memory) c->regs.ESP |= 0x12340000u;
                c->regs.EBP = 0x8200;
                c->regs.F.unpack(2 | ((trial * 0x9B) & 0xCD5));
                c->regs.EIP = 0x1234FFFE;
                c->native_mask_refresh();
            }
            auto direct = cpu.resolve_control_exec(build);
            if (!direct) {
                cpu.cached_chain_active = reference.cached_chain_active = false;
                continue;
            }
            if (memory && code != 0x8F && code != 0xFF) continue;
            covered[code] = true;
            typename core<V>::decoded_cell cells[2]{}, old_cells[2]{};
            old_cells[0] = build;
            old_cells[0].exec = reference.resolve_generic_cell_exec(build);
            auto selected = cpu.resolve_cell_exec(build);
            if (direct != selected) return false;
            cells[0] = build;
            cells[0].exec = selected;
            cells[1].exec = old_cells[1].exec = &direct_tail_stop;
            for (u32 at = 0x7F00; at < 0x9200; at += 4) {
                const u32 value = 0x202u | ((at * 13) & 0x7C00u);
                memcpy(mem + at, &value, 4);
                memcpy(reference_mem + at, &value, 4);
            }
            cpu.d.start_IP = 0xBAD00000;
            cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1];
            cpu.immediate_index = 99;
            std::array<u8, sizeof(cpu.d)> saved_decode{};
            std::array<u8, sizeof(cpu.start_regs)> saved_restart{};
            memcpy(saved_decode.data(), &cpu.d, sizeof(cpu.d));
            memcpy(saved_restart.data(), &cpu.start_regs, sizeof(cpu.start_regs));
            if (X86_FAULT_SETJMP(reference.fault_jmp)) {
                printf("FAIL direct control oracle fault op=%03x m=%u o32=%u a32=%u mode=%u trial=%u\n",
                       code, memory, wide, address32, mode, trial);
                return false;
            }
            direct_test_entry(reference, old_cells);
            if (X86_FAULT_SETJMP(cpu.fault_jmp)) {
                printf("FAIL direct control fault op=%03x m=%u o32=%u a32=%u mode=%u trial=%u\n",
                       code, memory, wide, address32, mode, trial);
                return false;
            }
            direct_test_entry(cpu, cells);
            ++cases;
            bool same = cpu.regs.EIP == reference.regs.EIP &&
                cpu.regs.F.pack() == reference.regs.F.pack() &&
                cpu.cycles == reference.cycles && cpu.cycles == 107 &&
                !memcmp(&cpu.regs.EAX, &reference.regs.EAX, 32) &&
                !memcmp(mem + 0x7F00, reference_mem + 0x7F00, 0x1300);
            const bool register_control = (code >= 0x70 && code <= 0x7F) ||
                (code >= 0x180 && code <= 0x18F) || (code >= 0xE0 && code <= 0xE3) ||
                code == 0xE9 || code == 0xEB || (code == 0xFF && !memory && reg == 4);
            // These cases provably avoid the checked/cross-page service, rather
            // than inferring that from whatever publication the body performed.
            if (register_control || (mode >= 2 && !(trial & 4))) {
                same &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                    !memcmp(saved_decode.data(), &cpu.d, sizeof(cpu.d)) &&
                    !memcmp(saved_restart.data(), &cpu.start_regs, sizeof(cpu.start_regs));
            }
            if (!same) {
                printf("FAIL direct control op=%03x m=%u o32=%u a32=%u mode=%u trial=%u "
                       "eip=%08x/%08x flags=%08x/%08x esp=%08x/%08x bp=%08x/%08x cycles=%llu/%llu\n",
                       code, memory, wide, address32, mode, trial,
                       cpu.regs.EIP, reference.regs.EIP, cpu.regs.F.pack(), reference.regs.F.pack(),
                       cpu.regs.ESP, reference.regs.ESP, cpu.regs.EBP, reference.regs.EBP,
                       (unsigned long long)cpu.cycles, (unsigned long long)reference.cycles);
                return false;
            }
            cpu.executing_cell = reference.executing_cell = nullptr;
            cpu.cached_chain_active = reference.cached_chain_active = false;
        }
        cpu.cached_chain_active = reference.cached_chain_active = false;
        cpu.executing_cell = reference.executing_cell = nullptr;
        const u32 forms = std::count(covered.begin(), covered.end(), true);
        printf("direct control: %u forms, %llu checked/raw/stack/address/operand cases\n",
               forms, (unsigned long long)cases);
        return forms >= 60 && cases >= 10000;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    // Real host faults in stack/near-control bodies. Run each cell once without
    // protection, then from the same image with one access protected. In POPA
    // the fault is deliberately after three committed GPRs; PUSHA/ENTER likewise
    // have completed stores. Exact-host-PC retry must not replay those effects.
    static bool direct_control_fault(void *opaque, uint64_t address, el1::fault_context &context) {
        // Test the unqualified handler too: it must not prepublish a restart
        // image merely because the block did not bake a flat-memory capability.
        direct_fault_ok = direct_fault_ok &&
            direct_fault_cpu->executing_cell == direct_fault_cell + 1 &&
            direct_fault_cpu->d.start_IP == 0xBAD00000;
        return direct_fault(opaque, address, context);
    }

    static bool direct_control_raw_faults(core<V> &cpu, u64 &cases) {
        constexpr size_t bytes = 0x10000;
        auto *window = el1_test_memory::anonymous(bytes, PROT_READ | PROT_WRITE);
        std::array<u8, bytes> initial{}, expected{};
        for (u32 at = 0; at < bytes; at += 4) {
            const u32 value = 0x202u | ((at * 13) & 0x7C00u);
            memcpy(initial.data() + at, &value, 4);
        }
        auto *old_read = cpu.host_mmu_window;
        auto *old_write = cpu.host_mmu_write_window;

        cpu.host_mmu_window = cpu.host_mmu_write_window = window;

        el1_test_memory::push_handler(&direct_control_fault, nullptr);
        bool ok = true;
        for (u16 form : {0x50, 0x54, 0x58, 0x5C, 0x60, 0x61, 0x68, 0x6A,
                         0x8F, 0x9C, 0x9D, 0xC2, 0xC3, 0xC8, 0xC9, 0xE8,
                         0x2FF, 0x4FF, 0x6FF}) {
            for (bool wide : {false, true}) for (bool fallback : {false, true}) {
                if (!ok) continue;
                const u32 width = wide ? 4 : 2;
                const u16 code = form & 255;
                const bool push = code == 0x50 || code == 0x54 || code == 0x68 ||
                                  code == 0x6A || code == 0x9C || code == 0xE8;
                typename core<V>::decoded_cell_build build{};
                build.opcode = code;
                build.osize32 = wide;
                build.asize32 = build.ea.address32 = true;
                build.modrm = (form >> 8) << 3 | 5;
                build.subop = form >> 8;
                build.ea.base = build.ea.index = 0xFF;
                build.ea.displacement = 0xC000;
                build.ea.default_seg = SEG_DS;
                build.has_modrm = build.has_ea = code == 0x8F || code == 0xFF;
                build.immediate0 = 16;
                build.immediate_count = 1;
                if (code == 0xC8) {
                    build.immediate_count = 2;
                    build.ea.displacement = 2;
                }
                build.length = 4;
                build.modeled_cycles = 3;
                cpu.extended_mode_key_enabled = cpu.software_mmu_enabled = true;
                cpu.cached_chain_active = cpu.cached_chain_host_mmu = true;
                cpu.cached_chain_force_checked = cpu.rf_pending_clear = false;
                cpu.native_executing = false;
                cpu.native_code_write_ci_resume_exit_after_retry = false;
                cpu.virtual_end() = false;
                for (u32 seg : {u32(SEG_CS), u32(SEG_SS), u32(SEG_DS)}) {
                    cpu.segd[seg].base = 0;
                    cpu.segd[seg].limit = 0xFFFFFFFFu;
                    cpu.segd[seg].ed = false;
                    cpu.segd[seg].flat = cpu.segd[seg].flat_write =
                        cpu.segd[seg].valid = cpu.segd[seg].wr = cpu.segd[seg].db = true;
                }
                for (u32 r = 0; r < 8; ++r) *cpu.reg32[r] = 0x12344000u + r * 17;
                cpu.regs.ESP = push ? 0xC000 + width : 0xC000;
                cpu.regs.EBP = 0xC000;
                if (code == 0x60) cpu.regs.ESP = 0xC000 + 5 * width;
                if (code == 0x61) cpu.regs.ESP = 0xC000 - 3 * width;
                if (code == 0x8F || code == 0xFF || code == 0xC8 || code == 0xC9)
                    cpu.regs.ESP = 0x8000;
                if (code == 0xC8) cpu.regs.EBP = 0xC000 + width;
                cpu.regs.F.unpack(2);
                cpu.regs.EIP = 0x456789AB;
                cpu.cycles = 100;
                cpu.native_mask_refresh();
                const REGS before = cpu.regs;
                typename core<V>::decoded_cell cells[2]{};
                cpu.extended_mode_key_enabled = !fallback;
                auto exec = cpu.resolve_cell_exec(build);
                cpu.extended_mode_key_enabled = true;
                cells[0] = build;
                cells[0].exec = exec;
                cells[1].exec = &direct_tail_stop;
                ok &= ((build.ci_required_mask & core<V>::NSM_HOST_MMU) != 0) == !fallback;
                memcpy(window, initial.data(), bytes);
                direct_test_entry(cpu, cells);
                const REGS after = cpu.regs;
                memcpy(expected.data(), window, bytes);
                cpu.regs = before;
                cpu.cycles = 100;
                cpu.native_mask_refresh();
                memcpy(window, initial.data(), bytes);
                cpu.d.start_IP = 0xBAD00000;
                cpu.start_regs.EIP = 0xBAD00001;
                cpu.executing_cell = &cells[1];
                direct_fault_cpu = &cpu;
                direct_fault_cell = cells;
                direct_fault_eip = before.EIP;
                direct_fault_flags = before.F.pack();
                memcpy(direct_fault_regs.data(), &before.EAX, 32);
                if (code == 0x61) {
                    for (u32 n = 0; n < 3; ++n) {
                        u32 value = 0;
                        memcpy(&value, initial.data() + before.ESP + n * width, width);
                        auto &reg = direct_fault_regs[7 - n];
                        reg = wide ? value : (reg & 0xFFFF0000u) | value;
                    }
                }
                direct_fault_count = 0;
                direct_fault_ok = 1;
                if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), PROT_NONE)) abort();
                direct_test_entry(cpu, cells);
                if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), PROT_READ | PROT_WRITE)) abort();
                ++cases;
                ok &= direct_fault_count == 1 && direct_fault_ok && cpu.cycles == 103 &&
                      cpu.regs.EIP == after.EIP && cpu.regs.F.pack() == after.F.pack() &&
                      !memcmp(&cpu.regs.EAX, &after.EAX, 32) &&
                      !memcmp(window, expected.data(), bytes);
                if (!ok) {
                    printf("FAIL direct control raw fault form=%03x wide=%u fallback=%u faults=%d state=%d\n",
                           form, wide, fallback, int(direct_fault_count), int(direct_fault_ok));
                    break;
                }
            }
            if (!ok) break;
        }
        cpu.executing_cell = nullptr;
        cpu.cached_chain_active = false;
        cpu.host_mmu_window = old_read;
        cpu.host_mmu_write_window = old_write;

        el1_test_memory::pop_handler(&direct_control_fault);
        el1_test_memory::munmap(window, bytes);
        printf("direct control raw faults: %llu exact-retry/partial-commit cases, state %s\n",
               (unsigned long long)cases, ok ? "correct" : "FAILED");
        return ok && cases == 76;
    }
#endif
