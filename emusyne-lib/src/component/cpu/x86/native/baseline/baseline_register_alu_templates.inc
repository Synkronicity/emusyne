            const auto define_scalar_alu = [&](native_ci::instruction_template &out,
                                                u32 operation, u32 width_index,
                                                bool source_high, bool destination_high,
                                                bool immediate) {
                const u32 bits = width_index == 0 ? 8 : width_index == 1 ? 16 : 32;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const auto operand = [&](u32 destination, u64 parameter,
                                         u32 initial, bool high) {
                    const size_t offset = words.size() * sizeof(u32);
                    if (bits == 32) {
                        words.push_back(a64_rr(0x2a000000u, destination, 31,
                                               initial)); // mov Wd,Woperand
                        patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                            .offset = offset, .parameter_id = parameter,
                            .initial_bits = static_cast<u8>(initial)});
                    } else {
                        words.push_back(a64_ubfx_w(destination, initial,
                                                  bits == 8 && high ? 8 : 0, bits));
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                            .offset = offset, .parameter_id = parameter,
                            .initial_bits = static_cast<u8>(initial)});
                    }
                };
                operand(9, P_DESTINATION, 3, destination_high);
                if (immediate) {
                    const size_t value = words.size() * sizeof(u32);
                    words.insert(words.end(), {
                        0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                        .offset = value, .parameter_id = P_IMMEDIATE, .reg = 10});
                    words.push_back(bits == 32
                        ? a64_rr(0x2a000000u, 10, 31, 10)
                        : a64_ubfx_w(10, 10, 0, bits));
                } else {
                    operand(10, P_SOURCE, 2, source_high);
                }

                append_scalar_flags(words, operation, bits, true);
                if (operation != 7 && operation != 8) {
                    const size_t mutation = words.size() * sizeof(u32);
                    if (bits == 32)
                        words.push_back(a64_rr(0x2a000000u, 3, 31, 11));
                    else
                        words.push_back((bits == 8 && destination_high
                                             ? 0x33181d60u
                                             : bits == 8 ? 0x33001d60u : 0x33003d60u) | 3u);
                    patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                        .offset = mutation, .parameter_id = P_DESTINATION,
                        .initial_bits = 3});
                }
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                    .offset = tail, .reg = ret});
                return out.define_aarch64(words, patches, no_recovery, error);
            };

            for (u32 operation = 0; operation < 9; ++operation)
                for (u32 width = 0; width < 3; ++width)
                    for (u32 source_high = 0; source_high < 2; ++source_high)
                        for (u32 destination_high = 0; destination_high < 2;
                             ++destination_high) {
                            if (!define_scalar_alu(
                                    scalar_alu_rr[operation][width]
                                                 [source_high][destination_high],
                                    operation, width, source_high, destination_high,
                                    false)) return;
                            if (!source_high && !define_scalar_alu(
                                    scalar_alu_imm[operation][width][destination_high],
                                    operation, width, false, destination_high,
                                    true)) return;
                        }

            // MOV Wd,Wm is the ORR-W-register alias with WZR as Rn. A 32-bit
            // destination write provides zero extension.
            const std::array<u32, 2> rr_words{
                0x2a0003e0u, 0xd61f0000u | (ret << 5)};
            const std::array rr_patches{
                native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                                 .offset = 0, .parameter_id = P_DESTINATION},
                native_ci::patch{.kind = native_ci::patch_kind::a64_rm,
                                 .offset = 0, .parameter_id = P_SOURCE},
                native_ci::patch{.kind = native_ci::patch_kind::terminal,
                                 .offset = 4, .reg = ret}};
            if (!mov32_rr.define_aarch64(rr_words, rr_patches, no_recovery, error)) return;

            const std::array<u32, 5> imm_words{
                0xd2800000u, 0xf2a00000u, 0xf2c00000u, 0xf2e00000u,
                0xd61f0000u | (ret << 5)};
            const std::array imm_patches{
                native_ci::patch{.kind = native_ci::patch_kind::constant64,
                                 .offset = 0, .parameter_id = P_IMMEDIATE,
                                 .reg = 0},
                native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                                 .offset = 0, .parameter_id = P_DESTINATION},
                native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                                 .offset = 4, .parameter_id = P_DESTINATION},
                native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                                 .offset = 8, .parameter_id = P_DESTINATION},
                native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                                 .offset = 12, .parameter_id = P_DESTINATION},
                native_ci::patch{.kind = native_ci::patch_kind::terminal,
                                 .offset = 16, .reg = ret}};
            if (!mov32_imm.define_aarch64(
                    imm_words, imm_patches, no_recovery, error)) return;
