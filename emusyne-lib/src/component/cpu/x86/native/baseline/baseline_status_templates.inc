            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_parameter(words, patches, 9, P_SOURCE, 0, 8, true);
                words.insert(words.end(), {
                    a64_ubfx_w(10, 9, 0, 1), a64_bfi_x(6, 10, 29, 1),
                    a64_ubfx_w(10, 9, 2, 1), 0x5200014au,
                    a64_bfi_x(12, 10, 0, 8),
                    a64_ubfx_w(10, 9, 4, 1), a64_bfi_x(12, 10, 8, 1),
                    a64_ubfx_w(10, 9, 6, 1), a64_bfi_x(6, 10, 30, 1),
                    a64_ubfx_w(10, 9, 7, 1), a64_bfi_x(6, 10, 31, 1)});
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!sahf.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                std::vector<u32> words{0x52800049u}; // mov w9,#2: LAHF fixed bit
                std::vector<native_ci::patch> patches;
                const auto append_flag = [&](u32 carrier, u32 source_bit,
                                             u32 destination_bit) {
                    words.push_back(a64_ubfx_w(10, carrier, source_bit, 1));
                    if (destination_bit)
                        words.push_back(a64_lsl_w(10, 10, destination_bit));
                    words.push_back(a64_rr(0x2a000000u, 9, 9, 10));
                };
                append_flag(6, 29, 0); // CF
                auto parity = baseline_condition_words(0x0a);
                words.insert(words.end(), parity.begin(), parity.end());
                words.push_back(a64_lsl_w(11, 11, 2));
                words.push_back(a64_rr(0x2a000000u, 9, 9, 11));
                append_flag(12, 8, 4); // AF
                append_flag(6, 30, 6); // ZF
                append_flag(6, 31, 7); // SF
                append_scalar_write(words, patches, 9,
                                    P_DESTINATION, 0, 8, true);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!lahf.define_aarch64(words, patches, no_recovery, error)) return;
            }
            for (u32 operation = 0; operation < 3; ++operation) {
                std::vector<u32> words;
                if (operation == 0) {
                    words.push_back(a64_ubfx_w(9, 6, 29, 1));
                    words.push_back(0x52000129u); // eor w9,w9,#1
                } else {
                    words.push_back(operation == 1 ? 0x52800009u
                                                   : 0x52800029u); // mov w9,#0/#1
                }
                words.push_back(a64_bfi_x(6, 9, 29, 1));
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                                     .offset = tail, .reg = ret}};
                if (!carry_control[operation].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }

            for (u32 value = 0; value < 2; ++value) {
                const std::array<u32, 3> words{
                    value ? 0x52800029u : 0x52800009u,
                    0x39000269u,
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 4, .parameter_id = P_DF, .scale_log2 = 0},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                if (!direction_control[value].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 3> words{
                    0x52800009u, 0x39000269u,
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 4, .parameter_id = P_IF, .scale_log2 = 0},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                if (!interrupt_clear.define_aarch64(
                        words, patches, no_recovery, error)) return;
            }

            for (u32 xbox = 0; xbox < 2; ++xbox) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const u32 eax = C::native_gpr_pin_hreg[0];
                const u32 ecx = C::native_gpr_pin_hreg[1];
                const u32 edx = C::native_gpr_pin_hreg[2];
                const u32 ebx = C::native_gpr_pin_hreg[3];
                words.push_back(a64_rr(0x2a000000u, 9, 31, eax));
                struct branch { size_t next; size_t done; };
                std::vector<branch> branches;
                constexpr u32 maximum = V == v80686_p3 ? 3u : 1u;
                const auto emit_constant = [&](u32 destination, u32 value) {
                    words.push_back(0x52800000u | ((value & 0xffffu) << 5) |
                                    destination);
                    words.push_back(0x72a00000u | (((value >> 16) & 0xffffu) << 5) |
                                    destination);
                };
                const auto emit_leaf = [&](u32 leaf) {
                    const auto value = cpuid_leaf<V>(leaf, xbox != 0);
                    emit_constant(eax, value.eax);
                    emit_constant(ebx, value.ebx);
                    emit_constant(ecx, value.ecx);
                    emit_constant(edx, value.edx);
                    if constexpr (C::traits::isa686) {
                        if (leaf == 1) {
                            const size_t load = words.size() * sizeof(u32);
                            words.push_back(0xb940026au); // ldr w10,[x19,#apic_base]
                            patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                .offset = load, .parameter_id = P_APIC_BASE,
                                .scale_log2 = 2});
                            words.push_back(a64_ubfx_w(10, 10, 11, 1));
                            words.push_back(a64_rr(0x2a000000u, edx, edx, 10, 9));
                        }
                    }
                };
                for (u32 leaf = 0; leaf < maximum; ++leaf) {
                    words.push_back(0x7100013fu | (leaf << 10)); // cmp w9,#leaf
                    const size_t next = words.size();
                    words.push_back(0); // b.ne
                    emit_leaf(leaf);
                    const size_t done = words.size();
                    words.push_back(0); // b
                    branches.push_back({next, done});
                    set_internal_bne(words, next, words.size());
                }
                emit_leaf(maximum);
                const size_t tail = words.size();
                for (const auto &branch : branches)
                    set_internal_b(words, branch.done, tail);
                const size_t tail_bytes = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail_bytes, .reg = ret});
                if (!cpuid[xbox].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }

            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_parameter(words, patches, 9, P_SOURCE, 0, 8, false);
                append_scalar_immediate(words, patches, 10, 8);
                words.push_back(a64_rr(0x1ac00800u, 30, 9, 10)); // udiv w30,w9,w10
                words.push_back(0x1b0aa7cbu); // msub w11,w30,w10,w9
                words.push_back(a64_lsl_w(30, 30, 8));
                words.push_back(a64_rr(0x2a000000u, 30, 11, 30));
                append_scalar_write(words, patches, 30, P_DESTINATION, 0, 16, false);
                append_scalar_flags(words, 8, 8); // logical SZP, CF/OF/AF=0
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!aam.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_parameter(words, patches, 9, P_SOURCE, 0, 8, false);
                append_scalar_parameter(words, patches, 10, P_SOURCE, 0, 8, true);
                append_scalar_immediate(words, patches, 30, 8);
                words.push_back(a64_rr(0x1b007c00u, 10, 10, 30)); // mul w10,w10,w30
                words.push_back(a64_ubfx_w(10, 10, 0, 8));
                append_scalar_flags(words, 0, 8, true);
                words.push_back(a64_ubfx_w(9, 6, 29, 1));
                words.push_back(a64_bfi_x(6, 9, 28, 1)); // AAD OF mirrors CF
                append_scalar_write(words, patches, 11, P_DESTINATION, 0, 16, false);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!aad.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                std::vector<u32> words{
                    a64_ubfx_w(11, 6, 29, 1),
                    a64_rr(0x4b000000u, 11, 31, 11)}; // neg w11,w11
                std::vector<native_ci::patch> patches;
                append_scalar_write(words, patches, 11, P_DESTINATION, 0, 8, false);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!salc.define_aarch64(words, patches, no_recovery, error)) return;
            }

            // AAM 0 delivers #DE with AX and the pre-instruction flags unchanged.
            for (u32 region = 0; region < 2; ++region) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_exception_arm(words, patches, region);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!aam_zero[region].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }

            // DAA/DAS/AAA/AAS, 286+: OF is the OR of the performed adjustment steps' signed
            // overflows, and AAA/AAS ripple through AX and take SZP from the pre-mask AL.
            const auto cmp_w = [](u32 rn, u32 imm) {
                return 0x7100001fu | (imm << 10) | (rn << 5);
            };

            const auto cset_w = [](u32 rd, u32 inverted_condition) {
                return 0x1a9f07e0u | (inverted_condition << 12) | rd;
            };
            constexpr u32 CSET_EQ = 1, CSET_LO = 2, CSET_HI = 9;
            const auto append_bcd_flags = [&](std::vector<u32> &words, u32 result,
                                              u32 cf, u32 of, u32 af, u32 scratch) {
                words.push_back(a64_ubfx_w(scratch, result, 7, 1));
                words.push_back(a64_rr(0x2a000000u, 6, 31, scratch, 31));
                words.push_back(a64_rr(0x2a000000u, 6, 6, cf, 29));
                words.push_back(a64_rr(0x2a000000u, 6, 6, of, 28));
                words.push_back(cmp_w(result, 0));
                words.push_back(cset_w(scratch, CSET_EQ));
                words.push_back(a64_rr(0x2a000000u, 6, 6, scratch, 30));
                words.push_back(a64_rr(0x2a000000u, 12, result, af, 8));
            };

            for (u32 form = 0; form < 4; ++form) {
                const bool subtract = form & 1;
                const bool ascii = form >= 2;
                const u32 addsub = subtract ? 0x4b000000u : 0x0b000000u;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_parameter(words, patches, 9, P_SOURCE, 0,
                                        ascii ? 16 : 8, false);
                words.push_back(a64_ubfx_w(10, 12, 8, 1)); // incoming AF
                words.push_back(a64_ubfx_w(11, 9, 0, 4));
                words.push_back(cmp_w(11, 9));
                words.push_back(cset_w(11, CSET_HI));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 11));
                if (!ascii) {
                    words.push_back(a64_ubfx_w(30, 6, 29, 1)); // incoming CF
                    words.push_back(cmp_w(9, 0x99));
                    words.push_back(cset_w(11, CSET_HI));
                    words.push_back(a64_rr(0x2a000000u, 30, 30, 11));
                    if (subtract) {
                        words.push_back(cmp_w(9, 6));
                        words.push_back(cset_w(6, CSET_LO));
                        words.push_back(a64_rr(0x0a000000u, 6, 6, 10));
                    }
                }
                words.push_back(a64_rr(addsub, 11, 9, 10, 1));
                words.push_back(a64_rr(addsub, 11, 11, 10, 2));
                words.push_back(a64_ubfx_w(11, 11, 0, ascii ? 16 : 8));
                words.push_back(subtract ? a64_rr(0x0a200000u, 12, 9, 11)
                                         : a64_rr(0x0a200000u, 12, 11, 9));
                if (!ascii) {
                    words.push_back(a64_rr(0x0b000000u, 9, 30, 30, 1));
                    words.push_back(a64_rr(addsub, 9, 11, 9, 5));
                    words.push_back(a64_ubfx_w(9, 9, 0, 8));
                    words.push_back(subtract ? a64_rr(0x0a200000u, 11, 11, 9)
                                             : a64_rr(0x0a200000u, 11, 9, 11));
                    words.push_back(a64_rr(0x2a000000u, 12, 12, 11));
                    words.push_back(a64_ubfx_w(12, 12, 7, 1));
                    if (subtract)
                        words.push_back(a64_rr(0x2a000000u, 30, 30, 6));
                    append_scalar_write(words, patches, 9, P_DESTINATION, 0, 8, false);
                    append_bcd_flags(words, 9, 30, 12, 10, 11);
                } else {
                    words.push_back(a64_ubfx_w(12, 12, 7, 1));
                    words.push_back(a64_ubfx_w(30, 11, 8, 8));
                    words.push_back(a64_rr(addsub, 30, 30, 10));
                    words.push_back(a64_ubfx_w(9, 11, 0, 4));
                    words.push_back(a64_rr(0x2a000000u, 9, 9, 30, 8));
                    append_scalar_write(words, patches, 9, P_DESTINATION, 0, 16, false);
                    words.push_back(a64_ubfx_w(30, 11, 0, 8));
                    append_bcd_flags(words, 30, 10, 12, 10, 9);
                }
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!bcd_adjust[form].define_aarch64(words, patches, no_recovery, error))
                    return;
            }

            for (u32 region = 0; region < 2; ++region) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_exception_arm(words, patches, region);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!exception_only[region].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_service_call(words, patches, true,
                    [&](std::vector<u32> &w, std::vector<native_ci::patch> &p) {
                        const auto constant = [&](u32 reg, u64 parameter) {
                            p.push_back({.kind = native_ci::patch_kind::constant64,
                                         .offset = w.size() * sizeof(u32),
                                         .parameter_id = parameter,
                                         .reg = static_cast<u8>(reg)});
                            w.insert(w.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                        };
                        constant(1, P_EXC_CELL);
                        constant(3, P_EXC_GUEST_EIP);
                        p.push_back({.kind = native_ci::patch_kind::a64_rn,
                                     .offset = w.size() * sizeof(u32),
                                     .parameter_id = P_EIP_BASE, .initial_bits = 20});
                        w.push_back(0x0b030283u); // add w3,wBase,w3
                        constant(4, P_DEFERRED_OWNER);
                        constant(5, P_DEFERRED_INDEX);
                    });
                const size_t field = words.size() * sizeof(u32);
                words.insert(words.end(), {0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u});
                patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = field,
                                   .parameter_id = P_CONTINUATION, .reg = 9});
                words.insert(words.end(), {
                    0x8b090269u, // add x9,x19,x9
                    0xf9400129u, // ldr x9,[x9]
                    0xd61f0120u}); // br x9
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!deferred_fetch.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 3> words{
                    0x52800029u, 0x39000269u, 0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 4, .parameter_id = P_IF, .scale_log2 = 0},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                if (!interrupt_set.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 4> words{
                    0x52800029u, 0x39000269u, 0x39000269u, 0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 4, .parameter_id = P_IF, .scale_log2 = 0},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 8, .parameter_id = P_INHIBIT, .scale_log2 = 0},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 12, .reg = ret}};
                if (!interrupt_set_shadow.define_aarch64(
                        words, patches, no_recovery, error)) return;
            }
            {
                std::vector<u32> words{0x52800029u, 0x39000269u};
                std::vector<native_ci::patch> patches{
                    {.kind = native_ci::patch_kind::a64_uimm12,
                     .offset = 4, .parameter_id = P_HALTED, .scale_log2 = 0}};
                stack_immediate(words, patches, P_BRANCH_TARGET, 9);
                if (segmented) relative_target(words, patches, 9, false);
                stack_pc(words, patches, 9);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!halt.define_aarch64(words, patches, no_recovery, error)) return;
            }
