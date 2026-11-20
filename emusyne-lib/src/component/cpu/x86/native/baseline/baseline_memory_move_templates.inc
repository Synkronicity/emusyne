            for (u32 cc = 0; cc < 16; ++cc) {
                for (u32 address16 = 0; address16 < 2; ++address16) {
                    for (u32 has_base = 0; has_base < 2; ++has_base) {
                        for (u32 has_index = 0; has_index < 2; ++has_index) {
                            for (u32 scale = 0; scale < 4; ++scale) {
                                std::vector<u32> words;
                                std::vector<native_ci::patch> patches;
                                append_scalar_address(words, patches, false, true,
                                    address16, has_base, has_index, scale, 31, 1);
                                const auto condition =
                                    baseline_condition_words(static_cast<u8>(cc));
                                words.insert(words.end(), condition.begin(), condition.end());
                                words.push_back(0x7100017fu); // cmp w11,#0
                                words.push_back(0x1a9f07ebu); // cset w11,ne
                                const size_t access = words.size() * sizeof(u32);
                                words.push_back(0x3900014bu); // strb w11,[x10]
                                const size_t tail = words.size() * sizeof(u32);
                                words.push_back(0xd61f0000u | (ret << 5));
                                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                    .offset = tail, .reg = ret});
                                const std::array recovery{
                                    native_ci::recovery_site{
                                        .offset = access,
                                        .first_visible_mutation = access,
                                        .access_size = 1,
                                        .access = native_ci::fault_access::store,
                                        .memory = {.base = {10},
                                                   .value_register = {11}}}};
                                if (!define_memory(
                                        setcc_mem[cc][address16][has_base][has_index][scale],
                                        words, patches, recovery)) return;
                            }
                        }
                    }
                }
            }

            // MOV m16,Sreg is always a word store, independent of operand size.
            for (u32 address16 = 0; address16 < 2; ++address16) {
                for (u32 has_base = 0; has_base < 2; ++has_base) {
                    for (u32 has_index = 0; has_index < 2; ++has_index) {
                        for (u32 scale = 0; scale < 4; ++scale) {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_scalar_address(words, patches, false, true,
                                address16, has_base, has_index, scale, 31, 2);
                            const size_t selector = words.size() * sizeof(u32);
                            words.push_back(0x7940026bu); // ldrh w11,[x19]
                            patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                .offset = selector, .parameter_id = P_SEGMENT_SELECTOR,
                                .scale_log2 = 1});
                            const size_t access = words.size() * sizeof(u32);
                            words.push_back(0x7900014bu); // strh w11,[x10]
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({.kind = native_ci::patch_kind::terminal,
                                .offset = tail, .reg = ret});
                            const std::array recovery{
                                native_ci::recovery_site{
                                    .offset = access,
                                    .first_visible_mutation = access,
                                    .access_size = 2,
                                    .access = native_ci::fault_access::store,
                                    .memory = {.base = {10},
                                               .value_register = {11}}}};
                            if (!define_memory(
                                    mov_segment_store[address16][has_base][has_index][scale],
                                    words, patches, recovery)) return;
                        }
                    }
                }
            }

            for (u32 width = 0; width < 3; ++width) {
                for (u32 lane = 0; lane < 2; ++lane) {
                    for (u32 direct = 0; direct < 2; ++direct) {
                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(words, patches, direct, false,
                                            address16, has_base, has_index, scale,
                                            31, scalar_bytes[width]);
                                        const size_t access = words.size() * sizeof(u32);
                                        words.push_back(scalar_load[width]);
                                        const size_t mutation = words.size() * sizeof(u32);
                                        words.push_back(width == 0
                                            ? (lane ? 0x33181d60u : 0x33001d60u)
                                            : width == 1 ? 0x33003d60u : 0x2a0b03e0u);
                                        patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                            .offset = mutation, .parameter_id = P_DESTINATION});
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = access,
                                                .first_visible_mutation = mutation,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_memory(
                                                mov_load[width][lane][direct][address16][has_base]
                                                    [has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }

                for (u32 lane = 0; lane < 2; ++lane) {
                    for (u32 address16 = 0; address16 < 2; ++address16) {
                        for (u32 has_base = 0; has_base < 2; ++has_base) {
                            for (u32 has_index = 0; has_index < 2; ++has_index) {
                                for (u32 scale = 0; scale < 4; ++scale) {
                                    std::vector<u32> words;
                                    std::vector<native_ci::patch> patches;
                                    append_scalar_address(words, patches, false, true,
                                        address16, has_base, has_index, scale,
                                        31, scalar_bytes[width]);
                                    if (width != 2) {
                                        const size_t extract = words.size() * sizeof(u32);
                                        words.push_back(width == 0
                                            ? (lane ? 0x53083c4bu : 0x12001c4bu)
                                            : 0x53003c4bu);
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::a64_rn,
                                            .offset = extract, .parameter_id = P_SOURCE,
                                            .initial_bits = 2});
                                    }
                                    const size_t access = words.size() * sizeof(u32);
                                    words.push_back(scalar_store[width]);
                                    if (width == 2)
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::a64_rd,
                                            .offset = access, .parameter_id = P_SOURCE,
                                            .initial_bits = 11});
                                    const size_t tail = words.size() * sizeof(u32);
                                    words.push_back(0xd61f0000u | (ret << 5));
                                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                        .offset = tail, .reg = ret});
                                    const std::array recovery{
                                        native_ci::recovery_site{
                                            .offset = access,
                                            .first_visible_mutation = access,
                                            .access_size = scalar_bytes[width],
                                            .access = native_ci::fault_access::store,
                                            .memory = {.base = {10},
                                                       .value_register = width == 2
                                                           ? native_ci::patchable_value{11, P_SOURCE}
                                                           : native_ci::patchable_value{11}}}};
                                    if (!define_memory(
                                            mov_store[width][lane][address16][has_base][has_index]
                                                [scale],
                                            words, patches, recovery)) return;

                                    std::vector<u32> xwords;
                                    std::vector<native_ci::patch> xpatches;
                                    append_scalar_address(xwords, xpatches, false, true,
                                        address16, has_base, has_index, scale,
                                        31, scalar_bytes[width]);
                                    const size_t xload = xwords.size() * sizeof(u32);
                                    xwords.push_back(scalar_load[width]);
                                    const size_t xextract = xwords.size() * sizeof(u32);
                                    xwords.push_back(width == 0
                                        ? (lane ? 0x53083c49u : 0x12001c49u)
                                        : width == 1 ? 0x53003c49u : 0x2a0203e9u);
                                    xpatches.push_back({
                                        .kind = width == 2
                                            ? native_ci::patch_kind::a64_rm
                                            : native_ci::patch_kind::a64_rn,
                                        .offset = xextract, .parameter_id = P_SOURCE,
                                        .initial_bits = 2});
                                    const size_t xstore = xwords.size() * sizeof(u32);
                                    xwords.push_back(scalar_store[width] - 2u); // Rt = w9
                                    const size_t xmutation = xwords.size() * sizeof(u32);
                                    xwords.push_back(width == 0
                                        ? (lane ? 0x33181d62u : 0x33001d62u)
                                        : width == 1 ? 0x33003d62u : 0x2a0b03e2u);
                                    xpatches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                        .offset = xmutation, .parameter_id = P_SOURCE,
                                        .initial_bits = 2});
                                    const size_t xtail = xwords.size() * sizeof(u32);
                                    xwords.push_back(0xd61f0000u | (ret << 5));
                                    xpatches.push_back({.kind = native_ci::patch_kind::terminal,
                                        .offset = xtail, .reg = ret});
                                    const std::array xrecovery{
                                        native_ci::recovery_site{
                                            .offset = xload,
                                            .first_visible_mutation = xstore,
                                            .access_size = scalar_bytes[width],
                                            .access = native_ci::fault_access::load,
                                            .memory = {.base = {10}}},
                                        native_ci::recovery_site{
                                            .offset = xstore,
                                            .first_visible_mutation = xstore,
                                            .access_size = scalar_bytes[width],
                                            .access = native_ci::fault_access::store,
                                            .memory = {.base = {10},
                                                       .value_register = {9}}}};
                                    if (!define_memory(
                                            xchg_mem[width][lane][address16][has_base][has_index]
                                                [scale],
                                            xwords, xpatches, xrecovery)) return;
                                }
                            }
                        }
                    }
                }

                for (u32 address16 = 0; address16 < 2; ++address16) {
                    for (u32 has_base = 0; has_base < 2; ++has_base) {
                        for (u32 has_index = 0; has_index < 2; ++has_index) {
                            for (u32 scale = 0; scale < 4; ++scale) {
                                std::vector<u32> words;
                                std::vector<native_ci::patch> patches;
                                append_scalar_address(words, patches, false, true,
                                    address16, has_base, has_index, scale, 31, scalar_bytes[width]);
                                const size_t constant = words.size() * sizeof(u32);
                                words.insert(words.end(), {
                                    0xd280000bu, 0xf2a0000bu, 0xf2c0000bu, 0xf2e0000bu});
                                patches.push_back({.kind = native_ci::patch_kind::constant64,
                                    .offset = constant, .parameter_id = P_IMMEDIATE,
                                    .reg = 11});
                                const size_t access = words.size() * sizeof(u32);
                                words.push_back(scalar_store[width]);
                                const size_t tail = words.size() * sizeof(u32);
                                words.push_back(0xd61f0000u | (ret << 5));
                                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                    .offset = tail, .reg = ret});
                                const std::array recovery{
                                    native_ci::recovery_site{
                                        .offset = access,
                                        .first_visible_mutation = access,
                                        .access_size = scalar_bytes[width],
                                        .access = native_ci::fault_access::store,
                                        .memory = {.base = {10},
                                                   .constant = {0, P_IMMEDIATE},
                                                   .constant_value = true}}};
                                if (!define_memory(
                                        mov_store_imm[width][address16][has_base][has_index][scale],
                                        words, patches, recovery)) return;
                            }
                        }
                    }
                }
            }

            for (u32 source16 = 0; source16 < 2; ++source16)
                for (u32 sign = 0; sign < 2; ++sign)
                    for (u32 destination32 = 0; destination32 < 2; ++destination32)
                        for (u32 direct = 0; direct < 2; ++direct)
                            for (u32 address16 = 0; address16 < 2; ++address16)
                                for (u32 has_base = 0; has_base < 2; ++has_base)
                                    for (u32 has_index = 0; has_index < 2; ++has_index)
                                        for (u32 scale = 0; scale < 4; ++scale) {
                                            std::vector<u32> words;
                                            std::vector<native_ci::patch> patches;
                                            append_scalar_address(words, patches, direct, false,
                                                address16, has_base, has_index, scale,
                                                31, source16 ? 2 : 1);
                                            const size_t access = words.size() * sizeof(u32);
                                            words.push_back(source16 ? scalar_load[1]
                                                                     : scalar_load[0]);
                                            if (sign)
                                                words.push_back(source16 ? 0x13003d6bu
                                                                         : 0x13001d6bu);
                                            const size_t mutation = words.size() * sizeof(u32);
                                            words.push_back(destination32 ? 0x2a0b03e0u
                                                                          : 0x33003d60u);
                                            patches.push_back({
                                                .kind = native_ci::patch_kind::a64_rd,
                                                .offset = mutation,
                                                .parameter_id = P_DESTINATION});
                                            const size_t tail = words.size() * sizeof(u32);
                                            words.push_back(0xd61f0000u | (ret << 5));
                                            patches.push_back({
                                                .kind = native_ci::patch_kind::terminal,
                                                .offset = tail, .reg = ret});
                                            const std::array recovery{
                                                native_ci::recovery_site{
                                                    .offset = access,
                                                    .first_visible_mutation = mutation,
                                                    .access_size = static_cast<u8>(source16 ? 2 : 1),
                                                    .access = native_ci::fault_access::load,
                                                    .memory = {.base = {10}}}};
                                            if (!define_memory(
                                                    mov_extend_mem[source16][sign][destination32]
                                                        [direct][address16][has_base][has_index]
                                                        [scale],
                                                    words, patches, recovery)) return;
                                        }
