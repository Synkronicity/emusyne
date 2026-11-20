            const std::array<u32, 1> nop_words{0xd61f0000u | (ret << 5)};
            const std::array nop_patches{
                native_ci::patch{.kind = native_ci::patch_kind::terminal,
                                 .offset = 0, .reg = ret}};
            if (!nop.define_aarch64(nop_words, nop_patches, no_recovery, error)) return;

            const auto define_partial_move = [&](native_ci::instruction_template &out,
                                                 u32 extract, u32 insert) {
                const std::array<u32, 3> words{
                    extract, insert, 0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 4, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                return out.define_aarch64(words, patches, no_recovery, error);
            };
            for (u32 source_high = 0; source_high < 2; ++source_high)
                for (u32 destination_high = 0; destination_high < 2; ++destination_high)
                    if (!define_partial_move(
                            mov8_rr[source_high][destination_high],
                            source_high ? 0x53083c49u : 0x12001c49u,
                            destination_high ? 0x33181d23u : 0x33001d23u)) return;
            if (!define_partial_move(mov16_rr, 0x53003c49u, 0x33003d23u)) return;

            const auto define_partial_immediate = [&](native_ci::instruction_template &out,
                                                      u32 insert) {
                const std::array<u32, 6> words{
                    0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u,
                    insert, 0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::constant64,
                        .offset = 0, .parameter_id = P_IMMEDIATE, .reg = 9},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 16, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 20, .reg = ret}};
                return out.define_aarch64(words, patches, no_recovery, error);
            };
            if (!define_partial_immediate(mov8_imm[0], 0x33001d23u) ||
                !define_partial_immediate(mov8_imm[1], 0x33181d23u) ||
                !define_partial_immediate(mov16_imm, 0x33003d23u)) return;

            // MOV r16/r32,Sreg: the o32 register form zero-extends; o16 preserves the high half.
            for (u32 destination32 = 0; destination32 < 2; ++destination32) {
                const std::array<u32, 3> words{
                    0x79400269u, // ldrh w9,[x19,#selector]
                    destination32 ? 0x2a0903e0u : 0x33003d20u,
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = 0, .parameter_id = P_SEGMENT_SELECTOR,
                        .scale_log2 = 1},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 4, .parameter_id = P_DESTINATION},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                if (!mov_segment_reg[destination32].define_aarch64(
                        words, patches, no_recovery, error)) return;
            }

            for (u32 source16 = 0; source16 < 2; ++source16) {
                for (u32 sign = 0; sign < 2; ++sign) {
                    for (u32 source_high = 0; source_high < 2; ++source_high) {
                        for (u32 destination32 = 0; destination32 < 2; ++destination32) {
                            std::vector<u32> words{
                                source16          ? 0x53003c49u
                                         : source_high ? 0x53083c49u : 0x12001c49u};
                            std::vector<native_ci::patch> patches{
                                {.kind = native_ci::patch_kind::a64_rn,
                                 .offset = 0, .parameter_id = P_SOURCE,
                                 .initial_bits = 2}};
                            if (sign)
                                words.push_back(source16 ? 0x13003d29u // sxth w9,w9
                                                         : 0x13001d29u); // sxtb w9,w9
                            const size_t mutation = words.size() * sizeof(u32);
                            words.push_back(destination32 ? 0x2a0903e3u // mov w3,w9
                                                          : 0x33003d23u); // bfi w3,w9,#0,#16
                            patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                               .offset = mutation,
                                               .parameter_id = P_DESTINATION,
                                               .initial_bits = 3});
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({.kind = native_ci::patch_kind::terminal,
                                               .offset = tail, .reg = ret});
                            if (!mov_extend[source16][sign][source_high][destination32]
                                     .define_aarch64(words, patches, no_recovery, error)) return;
                        }
                    }
                }
            }

            const auto define_xchg = [&](native_ci::instruction_template &out,
                                         u32 source_extract, u32 destination_extract,
                                         u32 source_insert, u32 destination_insert) {
                const std::array<u32, 5> words{
                    source_extract, destination_extract, source_insert,
                    destination_insert, 0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 4, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 8, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 12, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 16, .reg = ret}};
                return out.define_aarch64(words, patches, no_recovery, error);
            };
            for (u32 source_high = 0; source_high < 2; ++source_high)
                for (u32 destination_high = 0; destination_high < 2; ++destination_high)
                    if (!define_xchg(
                            xchg8_rr[source_high][destination_high],
                            source_high ? 0x53083c49u : 0x12001c49u,
                            destination_high ? 0x53083c6au : 0x12001c6au,
                            source_high ? 0x33181d42u : 0x33001d42u,
                            destination_high ? 0x33181d23u : 0x33001d23u)) return;
            if (!define_xchg(xchg16_rr, 0x53003c49u, 0x53003c6au,
                             0x33003d42u, 0x33003d23u)) return;
            {
                const std::array<u32, 5> words{
                    0x2a0203e9u, 0x2a0303eau, 0x2a0a03e2u, 0x2a0903e3u,
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rm,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rm,
                        .offset = 4, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 8, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 12, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 16, .reg = ret}};
                if (!xchg32_rr.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 2> words{
                    0x33003fe3u, 0xd61f0000u | (ret << 5)}; // bfc w3,#0,#16
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 0, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 4, .reg = ret}};
                if (!bswap16.define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 2> words{
                    0x5ac00843u, 0xd61f0000u | (ret << 5)}; // rev w3,w2
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 0, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 2},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 4, .reg = ret}};
                if (!bswap32.define_aarch64(words, patches, no_recovery, error)) return;
            }

            // 98/99: partial-width forms preserve the upper half.
            {
                const std::array<u32, 3> words{
                    0x13001d49u, // sxtb w9,Wsource
                    0x33003d23u, // bfi Wdestination,w9,#0,#16
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 10},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 4, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 8, .reg = ret}};
                if (!conv98[0].define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 2> words{
                    0x13003d49u, // sxth Wdestination,Wsource
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 10},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 0, .parameter_id = P_DESTINATION, .initial_bits = 9},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 4, .reg = ret}};
                if (!conv98[1].define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 4> words{
                    0x13003d49u, // sxth w9,Wsource
                    0x130f7d29u, // asr w9,w9,#15
                    0x33003d23u, // bfi Wdestination,w9,#0,#16
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 10},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 8, .parameter_id = P_DESTINATION, .initial_bits = 3},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 12, .reg = ret}};
                if (!conv99[0].define_aarch64(words, patches, no_recovery, error)) return;
            }
            {
                const std::array<u32, 2> words{
                    0x131f7d49u, // asr Wdestination,Wsource,#31
                    0xd61f0000u | (ret << 5)};
                const std::array patches{
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rn,
                        .offset = 0, .parameter_id = P_SOURCE, .initial_bits = 10},
                    native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                        .offset = 0, .parameter_id = P_DESTINATION, .initial_bits = 9},
                    native_ci::patch{.kind = native_ci::patch_kind::terminal,
                        .offset = 4, .reg = ret}};
                if (!conv99[1].define_aarch64(words, patches, no_recovery, error)) return;
            }

            for (u32 cc = 0; cc < 16; ++cc) {
                for (u32 high = 0; high < 2; ++high) {
                    auto words = baseline_condition_words(static_cast<u8>(cc));
                    // SETcc must canonicalize composite predicates to the architectural byte 1.
                    words.push_back(0x7100017fu); // cmp w11,#0
                    words.push_back(0x1a9f07ebu); // cset w11,ne
                    const size_t mutation = words.size() * sizeof(u32);
                    words.push_back(high ? 0x33181d60u : 0x33001d60u);
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    const std::array patches{
                        native_ci::patch{.kind = native_ci::patch_kind::a64_rd,
                            .offset = mutation, .parameter_id = P_DESTINATION},
                        native_ci::patch{.kind = native_ci::patch_kind::terminal,
                            .offset = tail, .reg = ret}};
                    if (!setcc_reg[cc][high].define_aarch64(
                            words, patches, no_recovery, error)) return;
                }
            }
