            {
                const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
                const auto cpu_field = [](std::vector<u32> &words,
                                          std::vector<native_ci::patch> &patches,
                                          u32 word, u64 parameter, u8 scale) {
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = parameter, .scale_log2 = scale});
                    words.push_back(word);
                };
                const auto constant = [](std::vector<u32> &words,
                                         std::vector<native_ci::patch> &patches,
                                         u32 reg, u64 parameter) {
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                    words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                };
                const auto seal = [&](native_ci::instruction_template &out,
                                      std::vector<u32> &words,
                                      std::vector<native_ci::patch> &patches,
                                      std::span<const native_ci::recovery_site> recovery,
                                      const outlined_code &cold = {},
                                      native_ci::fault_order order =
                                          native_ci::fault_order::atomic_instruction) {
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    return define_outlined(out, words, patches, recovery, cold, order);
                };
                // SLDT/STR/SMSW. SMSW's register form takes all of CR0 with o32 (the SDM
                // leaves the high word undefined); SLDT/STR clear it only on P6.
                for (u32 wide_field = 0; wide_field < 2; ++wide_field)
                for (u32 wide_write = 0; wide_write < 2; ++wide_write) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    cpu_field(w, p, wide_field ? 0xb940026bu : 0x7940026bu, P_SYS_FIELD,
                              wide_field ? 2 : 1); // ldr(h) w11,[x19,#field]
                    append_scalar_write(w, p, 11, P_DESTINATION, 3, wide_write ? 32 : 16, false);
                    if (!seal(system_store_reg[wide_field][wide_write], w, p, no_recovery))
                        return;
                }
                for (u32 wide_field = 0; wide_field < 2; ++wide_field)
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    append_scalar_address(w, p, false, true, address16, has_base, has_index,
                                          scale, 31, 2);
                    cpu_field(w, p, wide_field ? 0xb940026bu : 0x7940026bu, P_SYS_FIELD,
                              wide_field ? 2 : 1);
                    const size_t store = w.size() * sizeof(u32);
                    w.push_back(0x7900014bu); // strh w11,[x10]
                    const std::array recovery{native_ci::recovery_site{
                        .offset = store, .first_visible_mutation = store, .access_size = 2,
                        .access = native_ci::fault_access::store,
                        .memory = {.base = {10}, .value_register = {11}}}};
                    if (!seal(system_store_mem[wide_field][address16][has_base][has_index][scale],
                              w, p, recovery)) return;
                }

                // SGDT/SIDT store the limit word, then the base dword after it; LGDT/LIDT read both,
                // o16 keeps 24 base bits. The address size truncates only the EA: the base follows
                // without a 64K wrap.
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale) {
                    {
                        std::vector<u32> w;
                        std::vector<native_ci::patch> p;
                        std::vector<native_ci::recovery_site> recovery;
                        append_scalar_address(w, p, false, true, address16, has_base,
                                              has_index, scale, 31, 2, 6);
                        cpu_field(w, p, 0x7940026bu, P_TABLE_LIMIT, 1);
                        const auto store = [&](u32 word, u8 size, i64 displacement, u32 value) {
                            const size_t at = w.size() * sizeof(u32);
                            recovery.push_back({.offset = at, .first_visible_mutation = at,
                                .access_size = size, .access = native_ci::fault_access::store,
                                .memory = {.displacement = {static_cast<u64>(displacement)},
                                           .base = {10}, .value_register = {value}}});
                            w.push_back(word);
                        };
                        store(0x7900014bu, 2, 0, 11); // strh w11,[x10]
                        cpu_field(w, p, 0xb940026bu, P_TABLE_BASE, 2);
                        append_segment_rest(w);
                        store(0xb800214bu, 4, 2, 11); // stur w11,[x10,#2]
                        if (!seal(table_store[address16][has_base][has_index][scale], w, p,
                                  recovery, {}, native_ci::fault_order::progressive)) return;
                    }
                    for (u32 o32 = 0; o32 < 2; ++o32) {
                        std::vector<u32> w;
                        std::vector<native_ci::patch> p;
                        std::vector<native_ci::recovery_site> recovery;
                        append_scalar_address(w, p, false, false, address16, has_base,
                                              has_index, scale, 31, 2, 6);
                        const auto load = [&](u32 word, u8 size, i64 displacement) {
                            recovery.push_back({.offset = w.size() * sizeof(u32),
                                .access_size = size, .access = native_ci::fault_access::load,
                                .memory = {.displacement = {static_cast<u64>(displacement)},
                                           .base = {10}}});
                            w.push_back(word);
                        };
                        load(0x7940014bu, 2, 0); // ldrh w11,[x10]
                        append_segment_rest(w);
                        load(0xb840214eu, 4, 2); // ldur w14,[x10,#2]
                        if (!o32) w.push_back(0x12005dceu); // and w14,w14,#0xffffff
                        const size_t mutation = w.size() * sizeof(u32);
                        for (auto &site : recovery) site.first_visible_mutation = mutation;
                        cpu_field(w, p, 0x7900026bu, P_TABLE_LIMIT, 1); // strh w11,[x19,#limit]
                        cpu_field(w, p, 0xb900026eu, P_TABLE_BASE, 2); // str w14,[x19,#base]
                        if (!seal(table_load[o32][address16][has_base][has_index][scale], w, p,
                                  recovery)) return;
                    }
                }

                // RDTSC: CPL3/V86 tests CR4.TSD.
                for (u32 check = 0; check < 2; ++check)
                for (u32 scaling = 0; scaling < 3; ++scaling) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    if (check) {
                        append_exception_arm(cold.words, cold.patches, false);
                        cpu_field(w, p, 0xb9400269u, P_CR4, 2); // ldr w9,[x19,#cr4]
                        cold.enter(w.size(), 0);
                        w.push_back(0x37100009u); // tbnz w9,#2,#GP
                    }
                    cpu_field(w, p, 0xf940026bu, P_DEADLINE, 3); // ldr x11,[deadline]
                    w.push_back(0x8b00016bu | (budget << 16)); // add x11,x11,R
                    cpu_field(w, p, 0xf9400269u, P_CLOCK_BIAS, 3);
                    w.push_back(0x8b09016bu); // add x11,x11,x9
                    constant(w, p, 9, P_EXC_PREFIX);
                    w.push_back(0x8b09016bu);
                    if (scaling == 1) {
                        constant(w, p, 9, P_TSC_DIVISOR);
                        w.push_back(0x9ac9096bu); // udiv x11,x11,x9
                    } else if (scaling == 2) {
                        cpu_field(w, p, 0xf9400269u, P_TSC_EPOCH_CYCLES, 3);
                        w.push_back(0xcb09016bu); // sub x11,x11,x9
                        cpu_field(w, p, 0xb9400269u, P_TSC_DENOMINATOR, 2); // ldr w9
                        w.push_back(0x9ac9096au); // udiv x10,x11,x9
                        w.push_back(0x9b09ad4bu); // msub x11,x10,x9,x11
                        constant(w, p, 13, P_TSC_NUMERATOR);
                        w.push_back(0x9b0d7d6bu); // mul x11,x11,x13
                        w.push_back(0x9ac9096bu); // udiv x11,x11,x9
                        w.push_back(0x9b0d2d4bu); // madd x11,x10,x13,x11
                        cpu_field(w, p, 0xf9400269u, P_TSC_EPOCH_VALUE, 3);
                        w.push_back(0x8b09016bu);
                    }
                    cpu_field(w, p, 0xf9400269u, P_TSC_OFFSET, 3);
                    w.push_back(0x8b09016bu);
                    append_scalar_write(w, p, 11, P_ACCUMULATOR, 0, 32, false);
                    w.push_back(0xd360fd6bu); // lsr x11,x11,#32
                    append_scalar_write(w, p, 11, P_DIV_HIGH, 2, 32, false);
                    if (!seal(rdtsc[check][scaling], w, p, no_recovery, cold)) return;
                }
                for (u32 check = 0; check < 2; ++check) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    if (check) {
                        append_exception_arm(cold.words, cold.patches, false);
                        cpu_field(w, p, 0xb9400269u, P_CR4, 2); // ldr w9,[x19,#cr4]
                        cold.enter(w.size(), 0);
                        w.push_back(0x37100009u); // tbnz w9,#2,#GP
                    }
                    w.push_back(0xd53be04bu); // mrs x11,cntvct_el0
                    cpu_field(w, p, 0xf9400269u, P_DYNAMIC_COUNTER_START, 3);
                    w.push_back(0xcb09016bu); // sub x11,x11,x9
                    cpu_field(w, p, 0xf9400269u, P_DYNAMIC_TSC_PER_TICK, 3);
                    w.insert(w.end(), {0x9b097d6au, // mul x10,x11,x9
                                       0x9bc97d6bu, // umulh x11,x11,x9
                                       0x93ca816bu}); // extr x11,x11,x10,#32
                    cpu_field(w, p, 0xf9400269u, P_DYNAMIC_TSC_BASE, 3);
                    w.push_back(0x8b09016bu); // add x11,x11,x9
                    cpu_field(w, p, 0xf9400269u, P_TSC_OFFSET, 3);
                    w.push_back(0x8b09016bu);
                    append_scalar_write(w, p, 11, P_ACCUMULATOR, 0, 32, false);
                    w.push_back(0xd360fd6bu); // lsr x11,x11,#32
                    append_scalar_write(w, p, 11, P_DIV_HIGH, 2, 32, false);
                    if (!seal(rdtsc_dynamic[check], w, p, no_recovery, cold)) return;
                }

                // CLTS, CPL0: clear CR0.TS.
                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    cpu_field(w, p, 0xb9400269u, P_CR0, 2); // ldr w9,[x19,#cr0]
                    w.push_back(0x121c7929u); // and w9,w9,#~8
                    cpu_field(w, p, 0xb9000269u, P_CR0, 2); // str w9,[x19,#cr0]
                    append_service_call(w, p);
                    const size_t mask = w.size() * sizeof(u32);
                    w.push_back(0xf9400276u); // ldr x22,[x19,#nsm]
                    p.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                 .parameter_id = P_MASK_REG, .initial_bits = 22});
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                 .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                    if (!seal(clts, w, p, no_recovery)) return;
                }

                // MOV CR2/DRn,r32
                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    append_scalar_parameter(w, p, 11, P_SOURCE, 2, 32, false);
                    cpu_field(w, p, 0xb900026bu, P_SYS_FIELD, 2); // str w11,[x19,#field]
                    if (!seal(system_load_reg, w, p, no_recovery)) return;
                }
                const auto service_tail = [&](std::vector<u32> &w, std::vector<native_ci::patch> &p,
                                              outlined_code &cold) {
                    append_service_call(w, p, true,
                        [&](std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                            constant(words, patches, 1, P_EXC_CELL);
                            constant(words, patches, 3, P_REP_REWIND);
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = words.size() * sizeof(u32),
                                               .parameter_id = P_EIP_BASE, .initial_bits = 20});
                            words.push_back(0x0b030283u); // add w3,wBase,w3
                            words.push_back(0x2a1003e4u); // mov w4,w16
                        });
                    const size_t mask = w.size() * sizeof(u32);
                    w.push_back(0xf9400276u); // ldr x22,[x19,#nsm]
                    p.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                 .parameter_id = P_MASK_REG, .initial_bits = 22});
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                 .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                    constant(w, p, 9, P_VIRTUAL_END);
                    w.push_back(0x38696a69u); // ldrb w9,[x19,x9]
                    cold.enter(w.size(), cold.words.size());
                    w.push_back(0x35000009u); // cbnz w9,leave
                    append_charge(cold.words, cold.patches, P_GATE_CYCLES, true);
                    constant(cold.words, cold.patches, 9, P_REP_NEXT);
                    cold.patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                            .offset = cold.words.size() * sizeof(u32),
                                            .parameter_id = P_EIP_BASE, .initial_bits = 20});
                    cold.words.push_back(0x0b090294u); // add w20,wBase,w9
                    append_boundary_cycles(cold.words, cold.patches);
                    cold.patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                            .offset = cold.words.size() * sizeof(u32),
                                            .parameter_id = P_FORCED_BOUNDARY, .scale_log2 = 3});
                    cold.words.push_back(0xf9400260u | ret); // ldr xRET,[x19,#forced]
                    cold.words.insert(cold.words.end(), {0xd2800017u, 0xd61f0000u | (ret << 5)});
                };
                for (u32 source = 0; source < 3; ++source) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    if (source) {
                        w.push_back(0x2a0203f0u); // mov w16,wSource
                        p.push_back({.kind = native_ci::patch_kind::a64_rm,
                                     .offset = (w.size() - 1) * sizeof(u32),
                                     .parameter_id = P_SOURCE, .initial_bits = 2});
                    }
                    if (source == 1) {
                        // CR0: keep the implemented bits; PG without PE raises #GP.
                        append_exception_arm(cold.words, cold.patches, false);
                        constant(w, p, 9, P_IMMEDIATE);
                        w.push_back(0x0a090210u); // and w16,w16,w9
                        w.push_back(0x36f80050u); // tbz w16,#31,+2
                        cold.enter(w.size(), 0);
                        w.push_back(0x36000010u); // tbz w16,#0,#GP
                    }
                    service_tail(w, p, cold);
                    if (!seal(system_service[source], w, p, no_recovery, cold)) return;
                }
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale) {
                    {
                        std::vector<u32> w;
                        std::vector<native_ci::patch> p;
                        outlined_code cold;
                        append_scalar_address(w, p, true, false, address16, has_base,
                                              has_index, scale);
                        if (segmented) { // INVLPG's linear address: base + offset, no limit
                            p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                         .offset = w.size() * sizeof(u32),
                                         .parameter_id = P_SEG_BASE, .scale_log2 = 2});
                            w.push_back(0xb940026au); // ldr w10,[x19,#base]
                            w.push_back(0x0b0a0130u); // add w16,w9,w10
                        } else {
                            w.push_back(0x2a0903f0u); // mov w16,w9
                        }
                        service_tail(w, p, cold);
                        if (!seal(system_service_ea[address16][has_base][has_index][scale], w, p,
                                  no_recovery, cold)) return;
                    }
                    {
                        std::vector<u32> w;
                        std::vector<native_ci::patch> p;
                        outlined_code cold;
                        append_scalar_address(w, p, false, false, address16, has_base,
                                              has_index, scale, 31, 2);
                        const size_t load = w.size() * sizeof(u32);
                        w.push_back(0x79400150u); // ldrh w16,[x10]
                        const std::array recovery{native_ci::recovery_site{
                            .offset = load, .first_visible_mutation = load + sizeof(u32),
                            .access_size = 2, .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                        service_tail(w, p, cold);
                        if (!seal(system_service_word[address16][has_base][has_index][scale],
                                  w, p, recovery, cold)) return;
                    }
                    {
                        std::vector<u32> w;
                        std::vector<native_ci::patch> p;
                        append_scalar_address(w, p, false, false, address16, has_base,
                                              has_index, scale, 31, 2);
                        const size_t load = w.size() * sizeof(u32);
                        w.push_back(0x79400150u); // ldrh w16,[x10]
                        const std::array recovery{native_ci::recovery_site{
                            .offset = load, .first_visible_mutation = load + sizeof(u32),
                            .access_size = 2, .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                        // CR0 = CR0 & ~0xE | (word & 0xF): PE can be set but not cleared.
                        cpu_field(w, p, 0xb9400269u, P_CR0, 2);
                        w.insert(w.end(), {0x12000e0au, 0x121c712bu, 0x2a0a016bu});
                        cpu_field(w, p, 0xb900026bu, P_CR0, 2);
                        append_service_call(w, p);
                        const size_t mask = w.size() * sizeof(u32);
                        w.push_back(0xf9400276u);
                        p.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                     .parameter_id = P_MASK_REG, .initial_bits = 22});
                        p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                     .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                        if (!seal(lmsw_mem[address16][has_base][has_index][scale], w, p,
                                  recovery)) return;
                    }
                }
                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    append_scalar_parameter(w, p, 16, P_SOURCE, 2, 16, false);
                    cpu_field(w, p, 0xb9400269u, P_CR0, 2);
                    w.insert(w.end(), {0x12000e0au, 0x121c712bu, 0x2a0a016bu});
                    cpu_field(w, p, 0xb900026bu, P_CR0, 2);
                    append_service_call(w, p);
                    const size_t mask = w.size() * sizeof(u32);
                    w.push_back(0xf9400276u);
                    p.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                 .parameter_id = P_MASK_REG, .initial_bits = 22});
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                 .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                    if (!seal(lmsw_reg, w, p, no_recovery)) return;
                }

                const auto far_tail = [&](std::vector<u32> &w, std::vector<native_ci::patch> &p,
                                          outlined_code &cold, bool dynamic) {
                    append_service_call(w, p, true,
                        [&](std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                            constant(words, patches, 1, P_EXC_CELL);
                            constant(words, patches, 3, P_REP_REWIND);
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = words.size() * sizeof(u32),
                                               .parameter_id = P_EIP_BASE, .initial_bits = 20});
                            words.push_back(0x0b030283u); // add w3,wBase,w3
                            words.push_back(0x2a1003e4u); // mov w4,w16
                            words.push_back(0x2a0d03e5u); // mov w5,w13
                        });
                    const size_t mask = w.size() * sizeof(u32);
                    w.push_back(0xf9400276u); // ldr x22,[x19,#nsm]
                    p.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                 .parameter_id = P_MASK_REG, .initial_bits = 22});
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                 .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                    cpu_field(w, p, 0xb9400274u, P_EIP, 2); // ldr w20,[x19,#eip]
                    cold.enter(append_sync_test(w, p), cold.words.size());
                    append_charge(cold.words, cold.patches, P_GATE_CYCLES, true);
                    append_forced_exit(cold.words, cold.patches);
                    cold.patches.pop_back();
                    append_charge(w, p, P_GATE_CYCLES, true);
                    if (!dynamic) {
                        cold.enter(w.size(), cold.words.size());
                        w.push_back(0xb6f80000u | budget); // tbz R,#63,due
                        append_forced_exit(cold.words, cold.patches);
                        cold.patches.pop_back();
                    }
                    constant(w, p, 10, P_LOOP_CS_BASE);
                    w.insert(w.end(), {0x8b0a026au, // add x10,x19,x10
                                       0xb940014au, // ldr w10,[x10]
                                       0x0b14014au}); // add w10,w10,w20
                    clock_slot(w, p, 0xf940026bu, P_APERTURE); // ldr x11,[x19,#aperture]
                    w.insert(w.end(), {0xf86a7969u, // ldr x9,[x11,x10,lsl#3]
                                       0xd61f0120u}); // br x9
                };
                for (u32 into = 0; into < 2; ++into)
                for (u32 dynamic = 0; dynamic < 2; ++dynamic) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    size_t skip{};
                    if (into) {
                        skip = w.size();
                        w.push_back(0x36e00006u); // tbz w6,#28,done
                    }
                    w.insert(w.end(), {0x2a1f03f0u, 0x2a1f03edu}); // mov w16,wzr; mov w13,wzr
                    far_tail(w, p, cold, dynamic);
                    if (into) w[skip] |= static_cast<u32>((w.size() - skip) & 0x3fff) << 5;
                    if (!seal(far_control[into][dynamic], w, p, no_recovery, cold)) return;
                }
                for (u32 o32 = 0; o32 < 2; ++o32)
                for (u32 direct = 0; direct < 2; ++direct)
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale)
                for (u32 dynamic = 0; dynamic < 2; ++dynamic) {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    std::vector<native_ci::recovery_site> recovery;
                    outlined_code cold;
                    const u32 size = o32 ? 4 : 2;
                    // The selector follows the offset without a 64K wrap.
                    append_scalar_address(w, p, direct, false, address16, has_base, has_index,
                                          scale, 31, size, size + 2);
                    recovery.push_back({.offset = w.size() * sizeof(u32), .access_size =
                        static_cast<u8>(size), .access = native_ci::fault_access::load,
                        .memory = {.base = {10}}});
                    w.push_back(o32 ? 0xb9400150u : 0x79400150u); // ldr(h) w16,[x10]
                    append_segment_rest(w);
                    recovery.push_back({.offset = w.size() * sizeof(u32), .access_size = 2,
                        .access = native_ci::fault_access::load,
                        .memory = {.displacement = {size}, .base = {10}}});
                    w.push_back(0x7840014du | (size << 12)); // ldurh w13,[x10,#size]
                    for (auto &site : recovery) site.first_visible_mutation = w.size() * sizeof(u32);
                    far_tail(w, p, cold, dynamic);
                    if (!seal(far_indirect[o32][direct][address16][has_base][has_index][scale]
                                         [dynamic], w, p, recovery, cold)) return;
                }

                // FWAIT: #NM with CR0.MP and CR0.TS, then the FPU error report when an unmasked
                // exception is pending; otherwise nothing.
                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    append_exception_arm(cold.words, cold.patches, false); // #NM
                    cpu_field(w, p, 0xb9400269u, P_CR0, 2); // ldr w9,[cr0]
                    w.insert(w.end(), {0x5280014au, 0x0a0a0129u, 0x6b0a013fu}); // MP|TS both set?
                    cold.enter(w.size(), 0);
                    w.push_back(0x54000000u); // b.eq #NM
                    cpu_field(w, p, 0x79400269u, P_FSW, 1); // ldrh w9,[fsw]
                    const size_t error = cold.words.size();
                    std::vector<u32> service;
                    std::vector<native_ci::patch> service_patches;
                    outlined_code leave;
                    service_tail(service, service_patches, leave);
                    for (auto patch : service_patches) {
                        patch.offset += cold.words.size() * sizeof(u32);
                        cold.patches.push_back(patch);
                    }
                    const size_t service_base = cold.words.size();
                    cold.words.insert(cold.words.end(), service.begin(), service.end());
                    const size_t back = cold.words.size();
                    cold.words.push_back(0x14000000u); // b done
                    const size_t exit_base = cold.words.size();
                    for (auto patch : leave.patches) {
                        patch.offset += exit_base * sizeof(u32);
                        cold.patches.push_back(patch);
                    }
                    cold.words.insert(cold.words.end(), leave.words.begin(), leave.words.end());
                    for (const auto &link : leave.links) {
                        const size_t source = service_base + link.source;
                        const i64 delta = static_cast<i64>(exit_base + link.target) -
                                          static_cast<i64>(source);
                        cold.words[source] |= (static_cast<u32>(delta) & 0x7ffffu) << 5;
                    }
                    cold.enter(w.size(), error);
                    w.push_back(0x37380009u); // tbnz w9,#7 (ES)
                    cold.links.push_back({back, true, w.size(), false});
                    if (!seal(fwait, w, p, no_recovery, cold)) return;
                }

                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    constant(w, p, 16, P_IMMEDIATE);
                    service_tail(w, p, cold);
                    if (!seal(system_service_constant, w, p, no_recovery, cold)) return;
                }
                {
                    std::vector<u32> w;
                    std::vector<native_ci::patch> p;
                    outlined_code cold;
                    constant(w, p, 11, P_HYPER_AREA);
                    w.push_back(0x8b0b026bu); // add x11,x19,x11
                    w.push_back(0x39404569u); // ldrb w9,[x11,#17]
                    cold.enter(w.size(), 0);
                    w.push_back(0x34000009u); // cbz w9,fallback
                    constant(w, p, 10, P_CALLSITE);
                    p.push_back({.kind = native_ci::patch_kind::a64_rn,
                                 .offset = w.size() * sizeof(u32),
                                 .parameter_id = P_EIP_BASE, .initial_bits = 20});
                    w.push_back(0x0b0a028au); // add w10,wBase,w10
                    constant(w, p, 9, P_CS_BASE);
                    w.push_back(0xb8696a69u); // ldr w9,[x19,x9]
                    w.push_back(0x0b09014au); // add w10,w10,w9
                    w.push_back(0xb9400969u); // ldr w9,[x11,#8]
                    w.push_back(0x4b09014au); // sub w10,w10,w9
                    w.push_back(0xb9400d69u); // ldr w9,[x11,#12]
                    w.push_back(0x6b09015fu); // cmp w10,w9
                    cold.enter(w.size(), 0);
                    w.push_back(0x54000002u); // b.hs fallback
                    w.push_back(0xf9400169u); // ldr x9,[x11]
                    w.push_back(0x91000529u); // add x9,x9,#1
                    w.push_back(0xf9000169u); // str x9,[x11]
                    constant(w, p, 9, P_IMMEDIATE);
                    w.push_back(0x39004169u); // strb w9,[x11,#16]
                    w.push_back(0x52800009u); // mov w9,#0
                    constant(cold.words, cold.patches, 16, P_IMMEDIATE);
                    std::vector<u32> service;
                    std::vector<native_ci::patch> service_patches;
                    outlined_code leave;
                    service_tail(service, service_patches, leave);
                    const size_t service_base = cold.words.size();
                    for (auto patch : service_patches) {
                        patch.offset += service_base * sizeof(u32);
                        cold.patches.push_back(patch);
                    }
                    cold.words.insert(cold.words.end(), service.begin(), service.end());
                    cold.words.push_back(0x52800029u); // mov w9,#1
                    const size_t back = cold.words.size();
                    cold.words.push_back(0x14000000u); // b head end
                    const size_t exit_base = cold.words.size();
                    for (auto patch : leave.patches) {
                        patch.offset += exit_base * sizeof(u32);
                        cold.patches.push_back(patch);
                    }
                    cold.words.insert(cold.words.end(), leave.words.begin(), leave.words.end());
                    for (const auto &link : leave.links) {
                        const size_t source = service_base + link.source;
                        const i64 delta = static_cast<i64>(exit_base + link.target) -
                                          static_cast<i64>(source);
                        cold.words[source] |= (static_cast<u32>(delta) & 0x7ffffu) << 5;
                    }
                    cold.links.push_back({back, true, w.size(), false});
                    if (!seal(hypercall_head, w, p, no_recovery, cold)) return;
                }
            }
