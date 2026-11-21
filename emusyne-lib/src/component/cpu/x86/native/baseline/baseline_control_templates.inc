            {
                std::vector<u32> words{0x52800014u, 0x72a00014u};
                std::vector<native_ci::patch> patches{
                    {.kind = native_ci::patch_kind::constant32,
                     .offset = 0, .parameter_id = P_BRANCH_TARGET, .reg = 20}};
                outlined_code cold;
                if (segmented) {
                    words = {0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u};
                    patches = {{.kind = native_ci::patch_kind::constant64,
                                .offset = 0, .parameter_id = P_BRANCH_TARGET, .reg = 9}};
                    relative_target(words, patches, 9, true);
                    size_t arm = SIZE_MAX;
                    append_target_check(words, patches, cold, 9, arm);
                    words.push_back(0x2a0903f4u); // mov w20,w9
                }
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!define_outlined(jump_rel, words, patches, no_recovery, cold)) return;
            }

            // A taken target is checked against CS's limit, #GP. LOOP's count commits once no
            // fault can precede it: after the taken target's check, before the untaken fallthrough's.
            const auto select_target = [&](std::vector<u32> &words,
                                           std::vector<native_ci::patch> &patches,
                                           outlined_code &cold,
                                           const emit_hook &retire = {}, i32 condition = -1) {
                if (!segmented) {
                    patches.push_back({.kind = native_ci::patch_kind::constant32,
                        .offset = words.size() * sizeof(u32), .parameter_id = P_FALLTHROUGH,
                        .reg = 9});
                    words.insert(words.end(), {0x52800009u, 0x72a00009u});
                    patches.push_back({.kind = native_ci::patch_kind::constant32,
                        .offset = words.size() * sizeof(u32), .parameter_id = P_BRANCH_TARGET,
                        .reg = 10});
                    words.insert(words.end(), {0x5280000au, 0x72a0000au});
                    if (condition < 0) {
                        words.push_back(0x7100017fu); // cmp w11,#0
                        condition = 1; // ne
                    }
                    words.push_back(0x1a890154u | (static_cast<u32>(condition) << 12)); // csel w20,w10,w9,cond
                    return;
                }
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = words.size() * sizeof(u32), .parameter_id = P_FALLTHROUGH,
                    .reg = 9});
                words.insert(words.end(), {
                    0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u});
                relative_target(words, patches, 9, false);
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = words.size() * sizeof(u32), .parameter_id = P_BRANCH_TARGET,
                    .reg = 10});
                words.insert(words.end(), {
                    0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                relative_target(words, patches, 10, true);
                const size_t untaken = words.size();
                words.push_back(0); // cbz w11,untaken
                size_t arm = SIZE_MAX;
                append_target_check(words, patches, cold, 10, arm);
                if (retire) retire(words, patches);
                words.push_back(0x2a0a03e9u); // mov w9,w10
                const size_t done = words.size();
                words.push_back(0); // b done
                set_internal_cb(words, untaken, words.size(), 11, false);
                if (retire) retire(words, patches);
                append_fall_check(words, patches, cold);
                set_internal_b(words, done, words.size());
                words.push_back(0x2a0903f4u); // mov w20,w9
            };

            const auto define_jcc = [&](native_ci::instruction_template &out,
                                        std::vector<u32> words, i32 condition = -1) {
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                if (condition >= 0 && segmented) {
                    words = {0x1a9f07ebu | (static_cast<u32>(condition ^ 1) << 12)}; // cset w11,cond
                    condition = -1;
                }
                select_target(words, patches, cold, {}, condition);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                return define_outlined(out, words, patches, no_recovery, cold);
            };

            for (u8 cc = 0; cc < 16; ++cc) {
                if (!define_jcc(jcc[cc], baseline_condition_words(cc))) return;
                for (u32 inverted = 0; inverted < 2; ++inverted) {
                    const i32 condition = baseline_host_condition(cc,
                        {native_ci::nzcv_effect::kind::mirrors, 15, inverted != 0});
                    if (condition >= 0 && !define_jcc(jcc_host[cc][inverted], {}, condition))
                        return;
                }
            }

            for (u32 operation = 0; operation < 4; ++operation) {
                for (u32 address16 = 0; address16 < 2; ++address16) {
                    const u32 count = segmented ? 13u : 9u;
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    const auto commit = [&](std::vector<u32> &w, std::vector<native_ci::patch> &p) {
                        const size_t at = w.size() * sizeof(u32);
                        w.push_back(address16 ? 0x33003c00u | (count << 5) // bfi Wcount,wC,#0,#16
                                              : 0x2a0003e0u | (count << 16)); // mov Wcount,wC
                        p.push_back({.kind = native_ci::patch_kind::a64_rd,
                            .offset = at, .parameter_id = P_DESTINATION});
                    };
                    if (operation != 3) {
                        const size_t decrement = words.size() * sizeof(u32);
                        words.push_back(0x51000540u | count); // sub wC,Wcount,#1
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                            .offset = decrement, .parameter_id = P_SOURCE,
                            .initial_bits = 10});
                        if (address16) words.push_back(0x53003c00u | (count << 5) | count);
                        if (!segmented) commit(words, patches);
                    } else {
                        const size_t at = words.size() * sizeof(u32);
                        words.push_back(address16 ? 0x53003d20u | count // uxth wC,Wcount
                                                  : 0x2a0a03e0u | count); // mov wC,Wcount
                        patches.push_back({.kind = address16
                                ? native_ci::patch_kind::a64_rn
                                : native_ci::patch_kind::a64_rm,
                            .offset = at, .parameter_id = P_SOURCE,
                            .initial_bits = address16 ? 9u : 10u});
                    }
                    words.push_back(0x7100001fu | (count << 5)); // cmp wC,#0
                    words.push_back(operation == 3 ? 0x1a9f17ebu // cset w11,eq
                                                    : 0x1a9f07ebu); // cset w11,ne
                    if (operation < 2) {
                        words.push_back(0x531e78cau); // ubfx w10,w6,#ZF,1
                        if (operation == 0)
                            words.push_back(0x5200014au); // LOOPNE: !ZF
                        words.push_back(0x0a0a016bu); // count predicate && ZF predicate
                    }
                    {
                        auto condition_words = words;
                        auto condition_patches = patches;
                        if (segmented && operation != 3)
                            commit(condition_words, condition_patches);
                        const size_t condition_tail = condition_words.size() * sizeof(u32);
                        condition_words.push_back(0xd61f0000u | (ret << 5));
                        condition_patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = condition_tail, .reg = ret});
                        if (!loop_condition[operation][address16].define_aarch64(
                                condition_words, condition_patches, no_recovery, error)) return;
                    }
                    outlined_code cold;
                    if (segmented && operation != 3) select_target(words, patches, cold, commit);
                    else select_target(words, patches, cold);
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                        .offset = tail, .reg = ret});
                    if (!define_outlined(loop[operation][address16], words, patches,
                                         no_recovery, cold)) return;
                }
            }

            for (u32 destination16 = 0; destination16 < 2; ++destination16) {
                for (u32 address16 = 0; address16 < 2; ++address16) {
                    for (u32 has_base = 0; has_base < 2; ++has_base) {
                        for (u32 has_index = 0; has_index < 2; ++has_index) {
                            for (u32 scale = 0; scale < 4; ++scale) {
                        std::vector<u32> words{
                            0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u};
                        std::vector<native_ci::patch> patches{
                            {.kind = native_ci::patch_kind::constant64,
                             .offset = 0, .parameter_id = P_DISPLACEMENT, .reg = 9}};
                        if (has_base) {
                            const size_t offset = words.size() * sizeof(u32);
                            words.push_back(0x0b000129u); // add w9,w9,Wbase
                            patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                               .offset = offset,
                                               .parameter_id = P_BASE});
                        }
                        if (has_index) {
                            const size_t offset = words.size() * sizeof(u32);
                            words.push_back(0x0b000129u | (scale << 10));
                            patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                               .offset = offset,
                                               .parameter_id = P_INDEX});
                        }
                        if (address16) words.push_back(0x53003d29u); // uxth w9,w9
                        const size_t destination = words.size() * sizeof(u32);
                        words.push_back(destination16 ? 0x33003d20u // bfi Wdestination,w9,#0,#16
                                                      : 0x2a0903e0u); // mov Wdestination,w9
                        patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                           .offset = destination,
                                           .parameter_id = P_DESTINATION});
                        const size_t tail = words.size() * sizeof(u32);
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                                           .offset = tail, .reg = ret});
                        if (!lea[destination16][address16][has_base][has_index][scale]
                                 .define_aarch64(
                                words, patches, no_recovery, error)) return;
                            }
                        }
                    }
                }
            }
