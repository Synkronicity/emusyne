            const auto flag_byte = [&](std::vector<u32> &words,
                                       std::vector<native_ci::patch> &patches,
                                       u32 word, u64 parameter) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back(word);
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                   .parameter_id = parameter, .scale_log2 = 0});
            };

            for (u32 o32 = 0; o32 < 2; ++o32) {
                const u32 mask = o32 ? C::traits::eflags_mask32 : 0x7fd5u;
                std::vector<u32> words{a64_ubfx_w(11, 6, 29, 1), 0x321f016bu}; // CF | 2
                std::vector<native_ci::patch> patches;
                words.insert(words.end(), {
                    a64_ubfx_w(9, 12, 0, 8), 0x4a491129u, a64_ubfx_w(9, 9, 0, 4),
                    0x5292cd2au, 0x1ac9254au, a64_ubfx_w(10, 10, 0, 1),
                    a64_rr(0x2a000000u, 11, 11, 10, 2)}); // PF
                words.insert(words.end(), {a64_ubfx_w(9, 12, 8, 1),
                    a64_rr(0x2a000000u, 11, 11, 9, 4)}); // AF
                words.insert(words.end(), {a64_ubfx_w(9, 6, 30, 1),
                    a64_rr(0x2a000000u, 11, 11, 9, 6)}); // ZF
                words.insert(words.end(), {a64_ubfx_w(9, 6, 31, 1),
                    a64_rr(0x2a000000u, 11, 11, 9, 7)}); // SF
                const auto system = [&](u64 parameter, u32 shift, u32 width) {
                    flag_byte(words, patches, 0x39400269u, parameter); // ldrb w9,[x19,#f]
                    if (width != 1) words.push_back(a64_ubfx_w(9, 9, 0, width));
                    words.push_back(a64_rr(0x2a000000u, 11, 11, 9, shift));
                };
                system(P_F_TF, 8, 1);
                system(P_IF, 9, 1);
                system(P_DF, 10, 1);
                words.insert(words.end(), {a64_ubfx_w(9, 6, 28, 1),
                    a64_rr(0x2a000000u, 11, 11, 9, 11)}); // OF
                system(P_F_IOPL, 12, 2);
                system(P_F_NT, 14, 1);
                if (mask & (1u << 18)) system(P_F_AC, 18, 1);
                if (mask & (1u << 21)) system(P_F_ID, 21, 1);
                stack_pointer(words, patches, true, o32 ? 4 : 2);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(o32 ? 0xb900014bu : 0x7900014bu);
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = static_cast<u8>(o32 ? 4 : 2),
                    .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .value_register = {11}}}};
                if (!stack_seal(pushf[o32], words, patches, recovery)) return;
            }

            for (u32 o32 = 0; o32 < 2; ++o32)
                for (u32 iopl_locked = 0; iopl_locked < 2; ++iopl_locked)
                    for (u32 if_locked = 0; if_locked < 2; ++if_locked) {
                        // POPF: only the privilege-writable bits change. A 16-bit POPF
                        // writes the low EFLAGS word only.
                        u32 writable = o32 ? C::traits::eflags_mask32
                                           : (C::traits::eflags_mask32 & 0xffffu);
                        if (iopl_locked) writable &= ~0x3000u;
                        if (if_locked) writable &= ~0x200u;
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        stack_pointer(words, patches, false, o32 ? 4 : 2);
                        const size_t load = words.size() * sizeof(u32);
                        words.push_back(o32 ? 0xb940014bu : 0x7940014bu);
                        const size_t commit = words.size() * sizeof(u32);
                        words.push_back(0x11000089u | ((o32 ? 4u : 2u) << 10)); // add w9,Wesp,#w
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                           .offset = commit, .parameter_id = P_STACK,
                                           .initial_bits = 4});
                        stack_commit(words, patches);
                        words.insert(words.end(), {
                            a64_ubfx_w(9, 11, 7, 1), a64_rr(0x2a000000u, 6, 31, 9, 31),
                            a64_ubfx_w(9, 11, 6, 1), a64_rr(0x2a000000u, 6, 6, 9, 30),
                            a64_ubfx_w(9, 11, 0, 1), a64_rr(0x2a000000u, 6, 6, 9, 29),
                            a64_ubfx_w(9, 11, 11, 1), a64_rr(0x2a000000u, 6, 6, 9, 28),
                            a64_ubfx_w(9, 11, 2, 1), 0x52000129u,
                            a64_ubfx_w(10, 11, 4, 1), a64_rr(0x2a000000u, 12, 9, 10, 8)});
                        const auto write = [&](u64 parameter, u32 shift, u32 width) {
                            if (!(writable & (1u << shift))) return;
                            words.push_back(a64_ubfx_w(9, 11, shift, width));
                            flag_byte(words, patches, 0x39000269u, parameter); // strb w9
                        };
                        write(P_F_TF, 8, 1);
                        write(P_IF, 9, 1);
                        write(P_DF, 10, 1);
                        write(P_F_IOPL, 12, 2);
                        write(P_F_NT, 14, 1);
                        const bool ac = (writable & (1u << 18)) != 0;
                        if (ac) flag_byte(words, patches, 0x3940026au, P_F_AC); // ldrb w10,[AC]
                        write(P_F_AC, 18, 1);
                        words.push_back(ac ? 0x4a09014au // eor w10,w10,w9
                                           : 0x2a1f03eau); // mov w10,wzr
                        write(P_F_ID, 21, 1);
                        flag_byte(words, patches, 0x39400269u, P_GATE_PIN); // ldrb w9,[pin_intr]
                        flag_byte(words, patches, 0x3940026bu, P_GATE_IF); // ldrb w11,[IF]
                        words.push_back(0x0a0b0129u); // and w9,w9,w11
                        flag_byte(words, patches, 0x3940026bu, P_INHIBIT); // ldrb w11,[inhibit]
                        words.push_back(0x0a2b0129u); // bic w9,w9,w11
                        flag_byte(words, patches, 0x3940026bu, P_PIN_NMI); // ldrb w11,[pin_nmi]
                        words.insert(words.end(), {0x2a0b0129u, // orr w9,w9,w11
                                                   0x2a0a0129u}); // orr w9,w9,w10
                        const size_t skip = words.size();
                        words.push_back(0x34000009u); // cbz w9,done
                        append_service_call(words, patches);
                        words[skip] |= static_cast<u32>(words.size() - skip) << 5;
                        const std::vector recovery{native_ci::recovery_site{
                            .offset = load, .first_visible_mutation = commit + 4,
                            .access_size = static_cast<u8>(o32 ? 4 : 2),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                        if (!stack_seal(popf[o32][iopl_locked][if_locked],
                                        words, patches, recovery)) return;
                    }

            for (u32 o32 = 0; o32 < 2; ++o32) {
                // PUSHA: ESP and every GPR stay at entry until all eight stores succeed,
                // and completed stores survive a later fault.
                const u32 width = o32 ? 4 : 2;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                size_t at = words.size() * sizeof(u32);
                // Each slot is wrapped to SP with a 16-bit SS.
                words.push_back(0x51000080u | ((8 * width) << 10) |
                                (segmented ? 13u : 9u)); // sub w9|w13,Wesp,#8w
                patches.push_back({.kind = native_ci::patch_kind::a64_rn, .offset = at,
                                   .parameter_id = P_STACK, .initial_bits = 4});
                if (!segmented) {
                    at = words.size() * sizeof(u32);
                    words.push_back(0xf940027eu); // ldr x30,[x19,#write]
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                       .parameter_id = P_WRITE_WINDOW, .scale_log2 = 3});
                }
                std::vector<native_ci::recovery_site> recovery;
                for (u32 n = 0; n < 8; ++n) {
                    if (segmented) {
                        words.push_back(0x110001a9u | ((n * width) << 10)); // add w9,w13,#n*w
                        stack_address(words, patches, true, width);
                    } else {
                        words.push_back(0x1100012au | ((n * width) << 10)); // add w10,w9,#n*w
                        words.push_back(0x8b2a43cau); // add x10,x30,w10,uxtw
                    }
                    at = words.size() * sizeof(u32);
                    words.push_back(0x2a0003ebu); // mov w11,Wreg
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                       .parameter_id = P_EXC_GPR_OFFSET + (7 - n)});
                    const size_t store = words.size() * sizeof(u32);
                    words.push_back(o32 ? 0xb900014bu : 0x7900014bu);
                    recovery.push_back({.offset = store, .first_visible_mutation = store,
                        .access_size = static_cast<u8>(width),
                        .access = native_ci::fault_access::store,
                        .memory = {.base = {10}, .value_register = {11}}});
                }
                if (segmented) words.push_back(0x2a0d03e9u); // mov w9,w13
                stack_commit(words, patches);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!define_memory(pusha[o32], words, patches, recovery,
                                   native_ci::fault_order::progressive)) return;
            }

            for (u32 o32 = 0; o32 < 2; ++o32) {
                // POPA: the ESP slot is read and discarded; ESP moves last.
                const u32 width = o32 ? 4 : 2;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                size_t at = words.size() * sizeof(u32);
                words.push_back(segmented ? 0x2a0403edu // mov w13,Wesp
                                          : 0x2a0403e9u); // mov w9,Wesp
                patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                   .parameter_id = P_STACK, .initial_bits = 4});
                if (!segmented) {
                    at = words.size() * sizeof(u32);
                    words.push_back(0xf940027eu); // ldr x30,[x19,#read]
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                       .parameter_id = P_READ_WINDOW, .scale_log2 = 3});
                }
                std::vector<native_ci::recovery_site> recovery;
                for (u32 n = 0; n < 8; ++n) {
                    if (segmented) {
                        words.push_back(0x110001a9u | ((n * width) << 10)); // add w9,w13,#n*w
                        stack_address(words, patches, false, width);
                    } else {
                        words.push_back(0x1100012au | ((n * width) << 10));
                        words.push_back(0x8b2a43cau);
                    }
                    const size_t load = words.size() * sizeof(u32);
                    words.push_back(o32 ? 0xb940014bu : 0x7940014bu);
                    recovery.push_back({.offset = load,
                        .first_visible_mutation = load + 4,
                        .access_size = static_cast<u8>(width),
                        .access = native_ci::fault_access::load,
                        .memory = {.base = {10}}});
                    if (n == 3) continue;
                    at = words.size() * sizeof(u32);
                    words.push_back(o32 ? 0x2a0b03e0u : 0x33003d60u); // mov / bfxil Wreg,w11
                    patches.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = at,
                                       .parameter_id = P_EXC_GPR_OFFSET + (7 - n)});
                }
                words.push_back(0x11000009u | ((8 * width) << 10) |
                                ((segmented ? 13u : 9u) << 5)); // add w9,w9|w13,#8w
                stack_commit(words, patches);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!define_memory(popa[o32], words, patches, recovery,
                                   native_ci::fault_order::progressive)) return;
            }
