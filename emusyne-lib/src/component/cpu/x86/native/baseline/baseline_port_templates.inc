            for (u32 out = 0; out < 2; ++out)
            for (u32 dx = 0; dx < 2; ++dx)
            for (u32 width = 0; width < 3; ++width) {
                const u32 bits = 8u << width;
                const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
                std::vector<u32> w;
                std::vector<native_ci::patch> p;
                outlined_code cold;
                const auto constant = [](std::vector<u32> &words,
                                         std::vector<native_ci::patch> &patches,
                                         u32 reg, u64 parameter) {
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                    words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                };
                if (dx) append_scalar_parameter(w, p, 16, P_SOURCE, 2, 16, false); // uxth w16,wDX
                else constant(w, p, 16, P_IMMEDIATE);
                if (out) append_scalar_parameter(w, p, 13, P_ACCUMULATOR, 0, bits, false);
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
                    },
                    [&](std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                        if (out) return;
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = words.size() * sizeof(u32),
                                           .parameter_id = P_EXC_GPR_OFFSET + 16,
                                           .scale_log2 = static_cast<u8>(width)});
                        words.push_back(width == 0 ? 0x39000260u : width == 1 ? 0x79000260u
                                                                              : 0xb9000260u);
                    }); // str(b|h) w0,[x19,#EAX]
                constant(w, p, 9, P_VIRTUAL_END);
                w.push_back(0x38696a69u); // ldrb w9,[x19,x9]
                cold.enter(w.size(), 0);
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
                const size_t tail = w.size() * sizeof(u32);
                w.push_back(0xd61f0000u | (ret << 5));
                p.push_back({.kind = native_ci::patch_kind::terminal, .offset = tail, .reg = ret});
                if (!define_outlined(port_io[out][dx][width], w, p, no_recovery, cold)) return;
            }

            for (u32 outs = 0; outs < 2; ++outs)
            for (u32 width = 0; width < 3; ++width)
            for (u32 repeat = 0; repeat < 2; ++repeat)
            for (u32 address16 = 0; address16 < 2; ++address16)
            for (u32 direct = 0; direct < 2; ++direct)
            for (u32 checked = 0; checked < 2; ++checked) {
                if (!outs && direct) continue; // INS only writes memory
                const u32 esz = 1u << width;
                const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
                constexpr u32 COUNT = 1, INDEX = 6, PORT = 2;
                const u64 index_parameter = outs ? P_STR_SOURCE : P_STR_DEST;
                std::vector<u32> w;
                std::vector<native_ci::patch> p;
                std::vector<native_ci::recovery_site> recovery;
                outlined_code cold;
                const auto at = [&] { return w.size() * sizeof(u32); };
                const auto field = [&](native_ci::patch_kind kind, u64 parameter, u32 initial) {
                    p.push_back({.kind = kind, .offset = at() - sizeof(u32),
                                 .parameter_id = parameter, .initial_bits = initial});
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
                const auto branch = [](u32 word, size_t from, size_t to) {
                    const u32 delta = static_cast<u32>(static_cast<i64>(to) -
                                                       static_cast<i64>(from));
                    return word | ((delta & 0x7ffffu) << 5);
                };
                const auto port = [&] { // uxth w14,wDX
                    w.push_back(a64_ubfx_w(14, PORT, 0, 16));
                    field(native_ci::patch_kind::a64_rn, P_STR_PORT, PORT);
                };
                const auto address = [&](bool write) {
                    if (segmented) {
                        // DS or the override for OUTS, ES for INS.
                        w.push_back(address16 ? a64_ubfx_w(9, INDEX, 0, 16)
                                              : a64_rr(0x2a000000u, 9, 31, INDEX));
                        field(address16 ? native_ci::patch_kind::a64_rn
                                        : native_ci::patch_kind::a64_rm, index_parameter, INDEX);
                        append_segment_check(w, p, 30, 9, esz, 0,
                                             outs ? SEGMENT_OPERAND : SEGMENT_DESTINATION, write);
                        if (direct && !write) {
                            w.push_back(0x2a0903eau); // mov w10,w9
                            return;
                        }
                        w.push_back(0xf940026au); // ldr x10,[x19,#window]
                        p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                     .offset = at() - sizeof(u32),
                                     .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                     .scale_log2 = 3});
                        w.push_back(0x8b29414au); // add x10,x10,w9,uxtw
                        return;
                    }
                    if (direct && !write) {
                        w.push_back(address16 ? a64_ubfx_w(10, INDEX, 0, 16)
                                              : a64_rr(0x2a000000u, 10, 31, INDEX));
                        field(address16 ? native_ci::patch_kind::a64_rn
                                        : native_ci::patch_kind::a64_rm, index_parameter, INDEX);
                        return;
                    }
                    w.push_back(0xf940026au);
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32),
                                 .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                 .scale_log2 = 3});
                    if (address16) {
                        w.push_back(a64_ubfx_w(9, INDEX, 0, 16));
                        field(native_ci::patch_kind::a64_rn, index_parameter, INDEX);
                        w.push_back(0x8b29414au);
                    } else {
                        w.push_back(0x8b20414au | (INDEX << 16));
                        field(native_ci::patch_kind::a64_rm, index_parameter, INDEX);
                    }
                };
                const u8 cycles = repeat ? 13 : UINT8_MAX;
                const auto access = [&](native_ci::fault_access kind, u32 base_word, u32 reg) {
                    recovery.push_back({.offset = at(), .access_size = static_cast<u8>(esz),
                                        .access = kind,
                                        .memory = {.base = {10},
                                                   .value_register = kind ==
                                                       native_ci::fault_access::store
                                                       ? native_ci::patchable_value{reg}
                                                       : native_ci::patchable_value{
                                                             native_ci::no_register}},
                                        .cycle_register = cycles});
                    w.push_back(base_word | reg);
                };
                const u32 load_word = width == 0 ? 0x39400140u : width == 1 ? 0x79400140u
                                                                            : 0xb9400140u;
                const u32 store_word = width == 0 ? 0x39000140u : width == 1 ? 0x79000140u
                                                                             : 0xb9000140u;
                const auto element_call = [&](u64 service_parameter, bool ins_result) {
                    append_service_call(w, p, true,
                        [&](std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                            constant(words, patches, 1, P_EXC_CELL);
                            constant(words, patches, 3, P_REP_REWIND);
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = words.size() * sizeof(u32),
                                               .parameter_id = P_EIP_BASE, .initial_bits = 20});
                            words.push_back(0x0b030283u); // add w3,wBase,w3
                            words.push_back(0x2a0e03e4u); // mov w4,w14
                            words.push_back(0x2a1e03e5u); // mov w5,w30
                        },
                        [&](std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                            if (!ins_result) return;
                            patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                               .offset = words.size() * sizeof(u32),
                                               .parameter_id = P_PORT_VALUE, .scale_log2 = 2});
                            words.push_back(0xb9000260u); // str w0,[x19,#port_value]
                        }, service_parameter);
                };
                const auto test_count = [&](std::vector<u32> &words,
                                            std::vector<native_ci::patch> &patches) {
                    const size_t offset = words.size() * sizeof(u32);
                    if (address16) {
                        words.push_back(0x72003c1fu | (COUNT << 5));
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                    } else {
                        words.push_back(0x6a00001fu | (COUNT << 16) | (COUNT << 5));
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                        patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                    }
                };

                if (checked) {
                    port();
                    element_call(P_PERMISSION, false);
                }
                size_t zero_branch{}, loop{};
                if (repeat) {
                    test_count(w, p);
                    zero_branch = w.size();
                    w.push_back(0x54000000u); // b.eq done
                }
                w.push_back(0x39400269u); // ldrb w9,[x19,#DF]
                p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                             .offset = at() - sizeof(u32), .parameter_id = P_DF});
                w.push_back(0x52800010u | (esz << 5)); // mov w16,#esz
                w.push_back(0x4b090210u | ((static_cast<u32>(std::countr_zero(esz)) + 1) << 10));
                if (repeat) {
                    constant(w, p, 9, P_REP_START);
                    w.push_back(0x8b09000du | (budget << 5)); // add x13,R,x9
                    w.push_back(0xf900026du); // str x13,[x19,#rep_yield]
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_YIELD,
                                 .scale_log2 = 3});
                    loop = w.size();
                }
                if (outs) {
                    address(false);
                    access(native_ci::fault_access::load, load_word, 30);
                } else {
                    address(true);
                    access(native_ci::fault_access::load, load_word, 11);
                    access(native_ci::fault_access::store, store_word, 11);
                }
                port();
                if (repeat) w.push_back(0xcb0001adu | (budget << 16)); // sub x13,x13,R
                element_call(P_SERVICE, !outs);
                if (repeat) w.push_back(0x8b0001adu | (budget << 16)); // add x13,x13,R
                if (!outs) {
                    address(true);
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at(),
                                 .parameter_id = P_PORT_VALUE, .scale_log2 = 2});
                    w.push_back(0xb940026bu); // ldr w11,[x19,#port_value]
                    access(native_ci::fault_access::store, store_word, 11);
                }
                // a16: within SI/DI.
                if (!address16) {
                    w.push_back(0x0b100000u | (INDEX << 5) | INDEX);
                    field(native_ci::patch_kind::a64_rd, index_parameter, INDEX);
                    field(native_ci::patch_kind::a64_rn, index_parameter, INDEX);
                } else {
                    w.push_back(0x0b100009u | (INDEX << 5));
                    field(native_ci::patch_kind::a64_rn, index_parameter, INDEX);
                    w.push_back(0x33003d20u | INDEX);
                    field(native_ci::patch_kind::a64_rd, index_parameter, INDEX);
                }
                const size_t mutation = recovery.empty() ? 0 : at();
                for (auto &site : recovery)
                    site.first_visible_mutation = site.access == native_ci::fault_access::store
                        ? site.offset : std::max(site.offset + sizeof(u32), mutation);
                if (repeat) {
                    if (!address16) {
                        w.push_back(0x51000400u | (COUNT << 5) | COUNT);
                        field(native_ci::patch_kind::a64_rd, P_STR_COUNT, COUNT);
                        field(native_ci::patch_kind::a64_rn, P_STR_COUNT, COUNT);
                    } else {
                        w.push_back(0x51000409u | (COUNT << 5));
                        field(native_ci::patch_kind::a64_rn, P_STR_COUNT, COUNT);
                        w.push_back(0x33003d20u | COUNT);
                        field(native_ci::patch_kind::a64_rd, P_STR_COUNT, COUNT);
                    }
                    w.push_back(0x910001adu); // add x13,x13,#M
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_ITER});
                    const size_t yield = cold.words.size();
                    constant(cold.words, cold.patches, 9, P_REP_NEXT);
                    constant(cold.words, cold.patches, 10, P_REP_REWIND);
                    test_count(cold.words, cold.patches);
                    cold.words.push_back(0x1a891149u); // csel w9,w10,w9,ne
                    cold.patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                            .offset = cold.words.size() * sizeof(u32),
                                            .parameter_id = P_EIP_BASE, .initial_bits = 20});
                    cold.words.push_back(0x0b090294u); // add w20,wBase,w9
                    cold.words.push_back(0xaa0d03e0u | budget); // mov R,x13
                    append_forced_exit(cold.words, cold.patches);
                    cold.patches.pop_back();
                    w.push_back(0xf9400269u); // ldr x9,[x19,#rep_yield]
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_YIELD,
                                 .scale_log2 = 3});
                    w.push_back(0x91000129u); // add x9,x9,#M
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_ITER});
                    w.push_back(0xf9000269u); // str x9,[x19,#rep_yield]
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_YIELD,
                                 .scale_log2 = 3});
                    cold.enter(w.size(), yield);
                    w.push_back(0xb6f80009u); // tbz x9,#63,yield
                    test_count(w, p);
                    w.push_back(branch(0x54000001u, w.size(), loop)); // b.ne loop
                    constant(w, p, 9, P_REP_BASE);
                    w.push_back(0xcb0901a0u | budget); // sub R,x13,x9
                    w[zero_branch] = branch(w[zero_branch], zero_branch, w.size());
                }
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
                cold.words.push_back(0xf9400260u | ret);
                cold.words.insert(cold.words.end(), {0xd2800017u, 0xd61f0000u | (ret << 5)});
                const size_t tail = at();
                w.push_back(0xd61f0000u | (ret << 5));
                p.push_back({.kind = native_ci::patch_kind::terminal, .offset = tail, .reg = ret});
                segment_rep = repeat != 0;
                const bool defined = define_outlined(
                    port_string[outs][width][repeat][address16][direct][checked], w, p,
                    recovery, cold, native_ci::fault_order::progressive);
                segment_rep = false;
                if (!defined) return;
            }
