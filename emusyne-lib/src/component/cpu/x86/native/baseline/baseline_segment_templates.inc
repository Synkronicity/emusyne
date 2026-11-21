                const a64_fragment *const fragments[4][2] = {
                    {&seg_load_pm, &seg_load_pm}, {&seg_load_ss, &seg_load_ss},
                    {&seg_load_rm, &seg_load_rm}, {&seg_load_v86, &seg_load_v86}};
                const a64_fragment *const move_fragments[5][2] = {
                    {&seg_load_pm, &seg_load_pm},
                    {&seg_load_shadow, nullptr},
                    {&seg_load_shadow, nullptr},
                    {&seg_load_rm, &seg_load_rm},
                    {&seg_load_v86, &seg_load_v86}};
                const auto splice = [](std::vector<u32> &words,
                                       std::vector<native_ci::patch> &patches,
                                       outlined_code &cold, const a64_fragment &fragment) {
                    assert(fragment.recovery.empty());
                    const size_t split = fragment.split / sizeof(u32);
                    const size_t base = words.size();
                    const size_t cold_base = cold.words.size();
                    words.insert(words.end(), fragment.words.begin(),
                                 fragment.words.begin() + split);
                    cold.words.insert(cold.words.end(), fragment.words.begin() + split,
                                      fragment.words.end());
                    for (auto patch : fragment.patches) {
                        if (patch.offset < fragment.split) {
                            patch.offset += base * sizeof(u32);
                            patches.push_back(patch);
                        } else {
                            patch.offset += cold_base * sizeof(u32) - fragment.split;
                            cold.patches.push_back(patch);
                        }
                    }
                    const auto at = [&](size_t offset, bool outlined) {
                        return outlined ? cold_base + (offset - fragment.split) / sizeof(u32)
                                        : base + offset / sizeof(u32);
                    };
                    for (const auto &link : fragment.links) {
                        const bool from_cold = link.source >= fragment.split;
                        cold.links.push_back({at(link.source, from_cold), from_cold,
                                              at(link.target, link.target_cold),
                                              link.target_cold});
                    }
                    return base * sizeof(u32);
                };

                const auto splice_outlined = [](outlined_code &cold,
                                                const a64_fragment &fragment) {
                    assert(fragment.recovery.empty() && fragment.links.empty());
                    const size_t base = cold.words.size();
                    cold.words.insert(cold.words.end(), fragment.words.begin(),
                                      fragment.words.end());
                    for (auto patch : fragment.patches) {
                        patch.offset += base * sizeof(u32);
                        cold.patches.push_back(patch);
                    }
                    return base;
                };

                const auto seal = [&](native_ci::instruction_template &body,
                                      std::vector<u32> &words,
                                      std::vector<native_ci::patch> &patches,
                                      const outlined_code &cold,
                                      std::span<const native_ci::recovery_site> recovery) {
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    return define_outlined(body, words, patches, recovery, cold);
                };

                // An SS load opens the shadow for the next instruction.
                const auto finish = [&](u32 form, std::vector<u32> &words,
                                        std::vector<native_ci::patch> &patches,
                                        outlined_code &cold) {
                    if (form == 1) {
                        cold.enter(words.size(), splice_outlined(cold, shadow_exit));
                        words.push_back(0x3500000bu); // cbnz w11
                    } else if (form == 2) {
                        words.push_back(0x52800029u); // mov w9,#1
                        const size_t at = words.size() * sizeof(u32);
                        words.push_back(0x39000269u); // strb w9,[x19]
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = at, .parameter_id = P_INHIBIT});
                    }
                };

                for (u32 form = 0; form < 5; ++form)
                for (u32 region = 0; region < (form == 1 || form == 2 ? 1u : 2u); ++region) {
                    const a64_fragment &fragment = *move_fragments[form][region];
                    {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        outlined_code cold;
                        append_scalar_parameter(words, patches, 9, P_SOURCE, 0, 16, false);
                        splice(words, patches, cold, fragment);
                        finish(form, words, patches, cold);
                        if (!seal(segment_load_reg[form][region], words, patches, cold,
                                  no_recovery)) return;
                    }
                    for (u32 direct = 0; direct < 2; ++direct)
                    for (u32 address16 = 0; address16 < 2; ++address16)
                    for (u32 has_base = 0; has_base < 2; ++has_base)
                    for (u32 has_index = 0; has_index < 2; ++has_index)
                    for (u32 scale = 0; scale < 4; ++scale) {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        outlined_code cold;
                        append_scalar_address(words, patches, direct, false, address16,
                                              has_base, has_index, scale, 31, 2);
                        const size_t load = words.size() * sizeof(u32);
                        words.push_back(0x79400149u); // ldrh w9,[x10]
                        const size_t first = splice(words, patches, cold, fragment);
                        finish(form, words, patches, cold);
                        const std::array recovery{native_ci::recovery_site{
                            .offset = load, .first_visible_mutation = first,
                            .access_size = 2, .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                        if (!seal(segment_load_mem[form][region][direct][address16]
                                                  [has_base][has_index][scale],
                                  words, patches, cold, recovery)) return;
                    }
                    for (u32 o32 = 0; o32 < 2; ++o32) {
                        // Even o32 POP Sreg reads two bytes, then advances ESP by four.
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        outlined_code cold;
                        stack_pointer(words, patches, false, 2);
                        const size_t load = words.size() * sizeof(u32);
                        words.push_back(0x79400149u); // ldrh w9,[x10]
                        const size_t first = splice(words, patches, cold, fragment);
                        const size_t commit = words.size() * sizeof(u32);
                        if (segmented) { // SP alone moves with a 16-bit SS
                            words.push_back(0x11000089u | ((o32 ? 4u : 2u) << 10)); // add w9,Wesp,#w
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = commit, .parameter_id = P_STACK,
                                               .initial_bits = 4});
                            stack_commit(words, patches);
                        } else {
                            words.push_back(0x11000084u | ((o32 ? 4u : 2u) << 10)); // add Wesp,#w
                            patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                               .offset = commit, .parameter_id = P_STACK,
                                               .initial_bits = 4});
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = commit, .parameter_id = P_STACK,
                                               .initial_bits = 4});
                        }
                        finish(form, words, patches, cold);
                        const std::array recovery{native_ci::recovery_site{
                            .offset = load, .first_visible_mutation = first,
                            .access_size = 2, .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                        if (!seal(segment_pop[form][region][o32], words, patches, cold,
                                  recovery)) return;
                    }
                }

                for (u32 kind = 0; kind < 4; ++kind)
                for (u32 region = 0; region < 2; ++region)
                for (u32 o32 = 0; o32 < 2; ++o32)
                for (u32 direct = 0; direct < 2; ++direct)
                for (u32 address16 = 0; address16 < 2; ++address16)
                for (u32 has_base = 0; has_base < 2; ++has_base)
                for (u32 has_index = 0; has_index < 2; ++has_index)
                for (u32 scale = 0; scale < 4; ++scale) {
                    // The offset and then the selector after it, no 64K wrap with a 16-bit
                    // address, are read before any change.
                    const u32 width = o32 ? 4 : 2;
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    outlined_code cold;
                    append_scalar_address(words, patches, direct, false, address16,
                                          has_base, has_index, scale, 31, width, width + 2);
                    const size_t value = words.size() * sizeof(u32);
                    words.push_back(o32 ? 0xb940014bu : 0x7940014bu); // ldr(h) w11,[x10]
                    append_segment_rest(words);
                    const size_t selector = words.size() * sizeof(u32);
                    words.push_back(0x78400149u | (width << 12)); // ldurh w9,[x10,#w]
                    words.push_back(0xf81f0febu); // str x11,[sp,#-16]!
                    const size_t first = splice(words, patches, cold, *fragments[kind][region]);
                    words.push_back(0xf84107ebu); // ldr x11,[sp],#16
                    append_scalar_write(words, patches, 11, P_DESTINATION, 0,
                                        o32 ? 32 : 16, false);
                    const std::array recovery{
                        native_ci::recovery_site{.offset = value, .first_visible_mutation = first,
                            .access_size = static_cast<u8>(width),
                            .access = native_ci::fault_access::load, .memory = {.base = {10}}},
                        native_ci::recovery_site{.offset = selector,
                            .first_visible_mutation = first, .access_size = 2,
                            .access = native_ci::fault_access::load,
                            .memory = {.displacement = {width}, .base = {10}}}};
                    if (!seal(segment_pointer[kind][region][o32][direct][address16][has_base]
                                             [has_index][scale],
                              words, patches, cold, recovery)) return;
                }
