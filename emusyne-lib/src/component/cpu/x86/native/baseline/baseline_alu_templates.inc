            // Two/three-operand IMUL: P5 publishes its deterministic high-half SZPA image; P6
            // preserves those architecturally undefined flags and changes CF/OF only.
            const auto append_imul_register = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 output, u64 parameter, u32 initial, u32 bits) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back((bits == 32 ? 0x93407c00u : 0x13003c00u) |
                                (initial << 5) | output);
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                    .offset = at, .parameter_id = parameter,
                    .initial_bits = static_cast<u8>(initial)});
            };

            const auto append_imul_immediate = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches) {
                const size_t at = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = at, .parameter_id = P_IMMEDIATE, .reg = 10});
            };

            const auto append_imul_product = [&](
                    std::vector<u32> &words, u32 bits) {
                words.push_back(a64_rr(0x9b207c00u, 11, 9, 10)); // smull x11,w9,w10
                if (bits == 32) {
                    words.push_back(0x93407d7eu); // sxtw x30,w11
                    words.push_back(0xeb1e017fu); // cmp x11,x30
                } else {
                    words.push_back(0x13003d7eu); // sxth w30,w11
                    words.push_back(0x6b1e017fu); // cmp w11,w30
                }
                words.push_back(0x1a9f07e9u); // cset w9,ne
            };

            const auto append_imul_flags = [&](
                    std::vector<u32> &words, u32 bits,
                    bool signed_multiply = true) {
                if (!signed_multiply) {
                    words.push_back(a64_lsr_x(30, 11, bits));
                    if (bits != 32)
                        words.push_back(a64_ubfx_w(30, 30, 0, bits));
                    words.push_back(0x710003dfu); // cmp w30,#0
                    words.push_back(0x1a9f07e9u); // cset w9,ne
                }
                if constexpr (C::traits::isa686) {
                    words.push_back(a64_bfi_x(6, 9, 29, 1));
                    words.push_back(a64_bfi_x(6, 9, 28, 1));
                    return;
                }

                words.push_back(a64_lsr_x(30, 11, bits));
                if (bits == 16)
                    words.push_back(a64_ubfx_w(30, 30, 0, 16));
                words.push_back(a64_ubfx_w(12, 30, 0, 8));
                words.push_back(0x3218018cu); // orr w12,w12,#0x100
                words.push_back(a64_ubfx_w(10, 30, bits - 1, 1));
                words.push_back(a64_rr(0x2a000000u, 10, 31, 10, 31));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 9, 29));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 9, 28));
                words.push_back(0x710003dfu); // cmp w30,#0
                words.push_back(0x1a9f17ebu); // cset w11,eq
                words.push_back(a64_rr(0x2a000000u, 10, 10, 11, 30));
                words.push_back(a64_rr(0x2a000000u, 6, 31, 10));
            };

            for (u32 width = 0; width < 2; ++width) {
                const u32 bits = width == 0 ? 16 : 32;
                for (u32 immediate = 0; immediate < 2; ++immediate) {
                    {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        append_imul_register(
                            words, patches, 9, P_SOURCE, 1, bits);
                        if (immediate)
                            append_imul_immediate(words, patches);
                        else
                            append_imul_register(
                                words, patches, 10, P_MULTIPLIER, 1, bits);
                        append_imul_product(words, bits);
                        append_scalar_destination(words, patches, bits, false);
                        append_imul_flags(words, bits);
                        const size_t tail = words.size();
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = tail * sizeof(u32), .reg = ret});
                        if (!scalar_imul_reg[width][immediate].define_aarch64(
                                words, patches, no_recovery, error)) return;
                    }

                    for (u32 direct = 0; direct < 2; ++direct) {
                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(
                                            words, patches, direct, false,
                                            address16, has_base, has_index, scale, 31, bits / 8);
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((bits == 16
                                            ? 0x79400000u : 0xb9400000u) |
                                            (10u << 5) | 9u);
                                        if (bits == 16)
                                            words.push_back(0x13003d29u); // sxth w9,w9
                                        if (immediate)
                                            append_imul_immediate(words, patches);
                                        else
                                            append_imul_register(
                                                words, patches, 10, P_MULTIPLIER,
                                                1, bits);
                                        append_imul_product(words, bits);
                                        const size_t destination =
                                            words.size() * sizeof(u32);
                                        append_scalar_destination(
                                            words, patches, bits, false);
                                        append_imul_flags(words, bits);
                                        const size_t tail = words.size();
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail * sizeof(u32), .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = destination,
                                                .access_size = static_cast<u8>(bits / 8),
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_memory(
                                                scalar_imul_mem[width][direct][address16][has_base]
                                                    [has_index][scale][immediate],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // BSF/BSR changes only ZF. A zero input leaves the destination untouched.
            const auto append_bitscan_body = [&](
                    std::vector<u32> &words,
                    std::vector<native_ci::patch> &patches,
                    u32 reverse, u32 bits) {
                words.push_back(0x7100013fu); // cmp w9,#0
                words.push_back(0x1a9f17eau); // cset w10,eq
                const size_t first_visible = words.size() * sizeof(u32);
                words.push_back(a64_bfi_x(6, 10, 30, 1));
                const size_t zero = words.size();
                words.push_back(0);
                if (reverse) {
                    words.push_back(0x5ac0112au); // clz w10,w9
                    words.push_back(0x528003ebu); // mov w11,#31
                    words.push_back(0x4b0a016bu); // sub w11,w11,w10
                } else {
                    words.push_back(0x5ac0012bu); // rbit w11,w9
                    words.push_back(0x5ac0116bu); // clz w11,w11
                }
                append_scalar_destination(words, patches, bits, false);
                set_internal_cb(words, zero, words.size(), 9, false);
                return first_visible;
            };

            for (u32 reverse = 0; reverse < 2; ++reverse) {
                for (u32 width = 0; width < 2; ++width) {
                    const u32 bits = width == 0 ? 16 : 32;
                    {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        append_scalar_parameter(
                            words, patches, 9, P_SOURCE, 1, bits, false);
                        append_bitscan_body(words, patches, reverse, bits);
                        const size_t tail = words.size() * sizeof(u32);
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = tail, .reg = ret});
                        if (!scalar_bitscan_reg[reverse][width].define_aarch64(
                                words, patches, no_recovery, error)) return;
                    }
                    for (u32 direct = 0; direct < 2; ++direct) {
                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(
                                            words, patches, direct, false,
                                            address16, has_base, has_index, scale, 31, bits / 8);
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((scalar_load[width + 1] & ~31u) | 9u);
                                        const size_t first_visible = append_bitscan_body(
                                            words, patches, reverse, bits);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = first_visible,
                                                .access_size = static_cast<u8>(bits / 8),
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_memory(
                                                scalar_bitscan_mem[reverse][width][direct]
                                                    [address16][has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            for (u32 width = 0; width < 3; ++width) {
                const u32 bits = width == 0 ? 8 : width == 1 ? 16 : 32;
                for (u32 source_high = 0; source_high < 2; ++source_high) {
                    for (u32 destination_high = 0;
                         destination_high < 2; ++destination_high) {
                        {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_scalar_parameter(words, patches, 9,
                                P_DESTINATION, 3, bits, destination_high);
                            append_scalar_parameter(words, patches, 10,
                                P_SOURCE, 1, bits, source_high);
                            append_scalar_result(words, 0, bits);
                            append_scalar_write(words, patches, 9,
                                P_SOURCE, 1, bits, source_high);
                            append_scalar_destination(
                                words, patches, bits, destination_high);
                            append_scalar_flags(words, 0, bits);
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({
                                .kind = native_ci::patch_kind::terminal,
                                .offset = tail, .reg = ret});
                            if (!scalar_xadd_reg[width][source_high][destination_high]
                                     .define_aarch64(
                                         words, patches, no_recovery, error)) return;
                        }
                        {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_scalar_parameter(words, patches, 9,
                                P_ACCUMULATOR, 0, bits, false);
                            append_scalar_parameter(words, patches, 10,
                                P_DESTINATION, 3, bits, destination_high);
                            append_scalar_parameter(words, patches, 30,
                                P_SOURCE, 1, bits, source_high);
                            words.push_back(a64_rr(
                                0x6b00001fu, 31, 9, 10)); // cmp w9,w10
                            words.push_back(0x1a8a03deu); // csel w30,w30,w10,eq
                            words.push_back(0x1a8a012cu); // csel w12,w9,w10,eq
                            append_scalar_result(words, 5, bits);
                            append_scalar_write(words, patches, 12,
                                P_ACCUMULATOR, 0, bits, false);
                            append_scalar_write(words, patches, 30,
                                P_DESTINATION, 3, bits, destination_high);
                            append_scalar_flags(words, 5, bits);
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({
                                .kind = native_ci::patch_kind::terminal,
                                .offset = tail, .reg = ret});
                            if (!scalar_cmpxchg_reg[width][source_high]
                                                    [destination_high]
                                     .define_aarch64(
                                         words, patches, no_recovery, error)) return;
                        }
                    }
                }

                for (u32 source_high = 0; source_high < 2; ++source_high) {
                    for (u32 address16 = 0; address16 < 2; ++address16) {
                        for (u32 has_base = 0; has_base < 2; ++has_base) {
                            for (u32 has_index = 0; has_index < 2; ++has_index) {
                                for (u32 scale = 0; scale < 4; ++scale) {
                                    {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(words, patches, false, true,
                                            address16, has_base, has_index, scale,
                                            31, scalar_bytes[width]);
                                        words.push_back(a64_rr(
                                            0xaa000000u, 30, 31, 10));
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((scalar_load[width] &
                                            ~(31u << 5) & ~31u) | (30u << 5) | 9u);
                                        append_scalar_parameter(words, patches, 10,
                                            P_SOURCE, 1, bits, source_high);
                                        append_scalar_result(words, 0, bits);
                                        const size_t store = words.size() * sizeof(u32);
                                        words.push_back((scalar_store[width] & ~(31u << 5)) |
                                                        (30u << 5));
                                        append_scalar_write(words, patches, 9,
                                            P_SOURCE, 1, bits, source_high);
                                        append_scalar_flags(words, 0, bits);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {30}}},
                                            native_ci::recovery_site{
                                                .offset = store,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::store,
                                                .memory = {.base = {30},
                                                           .value_register = {11}}}};
                                        if (!define_memory(
                                                scalar_xadd_mem[width][source_high][address16]
                                                    [has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                    {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(words, patches, false, true,
                                            address16, has_base, has_index, scale,
                                            31, scalar_bytes[width]);
                                        words.push_back(a64_rr(
                                            0xaa000000u, 30, 31, 10));
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((scalar_load[width] &
                                            ~(31u << 5) & ~31u) | (30u << 5) | 10u);
                                        append_scalar_parameter(words, patches, 9,
                                            P_ACCUMULATOR, 0, bits, false);
                                        append_scalar_parameter(words, patches, 11,
                                            P_SOURCE, 1, bits, source_high);
                                        words.push_back(a64_rr(
                                            0x6b00001fu, 31, 9, 10));
                                        words.push_back(0x1a8a016bu); // csel w11,w11,w10,eq
                                        const size_t store = words.size() * sizeof(u32);
                                        words.push_back((scalar_store[width] &
                                            ~(31u << 5) & ~31u) | (30u << 5) | 11u);
                                        append_scalar_result(words, 5, bits);
                                        words.push_back(0x7100017fu); // cmp w11,#0
                                        words.push_back(0x1a8a013eu); // csel w30,w9,w10,eq
                                        append_scalar_write(words, patches, 30,
                                            P_ACCUMULATOR, 0, bits, false);
                                        append_scalar_flags(words, 5, bits);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {30}}},
                                            native_ci::recovery_site{
                                                .offset = store,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::store,
                                                .memory = {.base = {30},
                                                           .value_register = {11}}}};
                                        if (!define_memory(
                                                scalar_cmpxchg_mem[width][source_high][address16]
                                                    [has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // BT/BTS/BTR/BTC changes CF only. Register-indexed memory forms
            // apply the signed element displacement before address-size wrap;
            // immediate indices stay within the element at the decoded EA.
            const auto append_bt_index = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    bool immediate, u32 bits) {
                if (immediate)
                    append_scalar_immediate(words, patches, 10, 32);
                else
                    append_scalar_parameter(
                        words, patches, 10, P_COUNT, 1, bits, false);
                words.push_back(a64_ubfx_w(
                    10, 10, 0, bits == 16 ? 4 : 5));
            };

            const auto append_bt_body = [&](
                    std::vector<u32> &words,
                    std::vector<native_ci::patch> &patches,
                    u32 operation, u32 bits, bool register_destination) {
                if (operation) {
                    words.push_back(0x5280002bu); // mov w11,#1
                    words.push_back(0x1aca216bu); // lslv w11,w11,w10
                    words.push_back(operation == 1 ? 0x2a0b012bu
                                  : operation == 2       ? 0x0a2b012bu
                                                   : 0x4a0b012bu);
                }
                words.push_back(0x1aca252au); // lsrv w10,w9,w10
                words.push_back(0x1200014au); // and w10,w10,#1
                if (operation && register_destination)
                    append_scalar_destination(words, patches, bits, false);
                const size_t flag = words.size() * sizeof(u32);
                words.push_back(a64_bfi_x(6, 10, 29, 1));
                return flag;
            };

            for (u32 operation = 0; operation < 4; ++operation) {
                for (u32 width = 0; width < 2; ++width) {
                    const u32 bits = width == 0 ? 16 : 32;
                    for (u32 immediate = 0; immediate < 2; ++immediate) {
                        {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_scalar_parameter(words, patches, 9,
                                P_DESTINATION, 3, bits, false);
                            append_bt_index(words, patches, immediate, bits);
                            append_bt_body(
                                words, patches, operation, bits, true);
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({
                                .kind = native_ci::patch_kind::terminal,
                                .offset = tail, .reg = ret});
                            if (!scalar_bt_reg[operation][width][immediate]
                                     .define_aarch64(
                                         words, patches, no_recovery, error)) return;
                        }
                        const u32 direct_count = operation == 0 ? 2u : 1u;
                        for (u32 direct = 0; direct < direct_count; ++direct) {
                            for (u32 address16 = 0; address16 < 2; ++address16) {
                                for (u32 has_base = 0; has_base < 2; ++has_base) {
                                    for (u32 has_index = 0; has_index < 2; ++has_index) {
                                        for (u32 scale = 0; scale < 4; ++scale) {
                                            std::vector<u32> words;
                                            std::vector<native_ci::patch> patches;
                                            if (!immediate) {
                                                append_imul_register(words, patches, 11,
                                                    P_COUNT, 1, bits);
                                                words.push_back(bits == 16
                                                    ? 0x13047d6bu : 0x13057d6bu);
                                                words.push_back(a64_lsl_w(
                                                    11, 11, bits == 16 ? 1 : 2));
                                            }
                                            append_scalar_address(words, patches,
                                                direct, operation != 0, address16,
                                                has_base, has_index, scale,
                                                immediate ? 31u : 11u, bits / 8);
                                            if (operation)
                                                words.push_back(a64_rr(
                                                    0xaa000000u, 30, 31, 10));
                                            const u32 pointer = operation ? 30u : 10u;
                                            const size_t load = words.size() * sizeof(u32);
                                            words.push_back((scalar_load[width + 1] &
                                                ~(31u << 5) & ~31u) |
                                                (pointer << 5) | 9u);
                                            append_bt_index(
                                                words, patches, immediate, bits);
                                            if (operation) {
                                                words.push_back(0x5280002bu);
                                                words.push_back(0x1aca216bu);
                                                words.push_back(operation == 1 ? 0x2a0b012bu
                                                              : operation == 2       ? 0x0a2b012bu
                                                                               : 0x4a0b012bu);
                                            }
                                            words.push_back(0x1aca252au);
                                            words.push_back(0x1200014au);
                                            size_t store = 0;
                                            if (operation) {
                                                store = words.size() * sizeof(u32);
                                                words.push_back((scalar_store[width + 1] &
                                                    ~(31u << 5) & ~31u) |
                                                    (30u << 5) | 11u);
                                            }
                                            const size_t flag = words.size() * sizeof(u32);
                                            words.push_back(a64_bfi_x(6, 10, 29, 1));
                                            const size_t tail = words.size() * sizeof(u32);
                                            words.push_back(0xd61f0000u | (ret << 5));
                                            patches.push_back({
                                                .kind = native_ci::patch_kind::terminal,
                                                .offset = tail, .reg = ret});
                                            if (operation) {
                                                const std::array recovery{
                                                    native_ci::recovery_site{
                                                        .offset = load,
                                                        .first_visible_mutation = store,
                                                        .access_size = scalar_bytes[width + 1],
                                                        .access = native_ci::fault_access::load,
                                                        .memory = {.base = {
                                                            static_cast<u8>(pointer)}}},
                                                    native_ci::recovery_site{
                                                        .offset = store,
                                                        .first_visible_mutation = store,
                                                        .access_size = scalar_bytes[width + 1],
                                                        .access = native_ci::fault_access::store,
                                                        .memory = {.base = {30},
                                                                   .value_register = {11}}}};
                                                if (!define_memory(
                                                        scalar_bt_mem[operation][width][immediate]
                                                            [direct][address16][has_base][has_index]
                                                            [scale],
                                                        words, patches, recovery)) return;
                                            } else {
                                                const std::array recovery{
                                                    native_ci::recovery_site{
                                                        .offset = load,
                                                        .first_visible_mutation = flag,
                                                        .access_size = scalar_bytes[width + 1],
                                                        .access = native_ci::fault_access::load,
                                                        .memory = {.base = {
                                                            static_cast<u8>(pointer)}}}};
                                                if (!define_memory(
                                                        scalar_bt_mem[operation][width][immediate]
                                                            [direct][address16][has_base]
                                                            [has_index][scale],
                                                        words, patches, recovery)) return;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // P6 CMOV reads its source unconditionally, then conditionally publishes the destination.
            for (u32 cc = 0; cc < 16; ++cc) {
                for (u32 width = 0; width < 2; ++width) {
                    const u32 bits = width == 0 ? 16 : 32;
                    {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        append_scalar_parameter(
                            words, patches, 30, P_SOURCE, 1, bits, false);
                        const auto condition = baseline_condition_words(
                            static_cast<u8>(cc));
                        words.insert(words.end(), condition.begin(), condition.end());
                        const size_t skip = words.size();
                        words.push_back(0);
                        append_scalar_write(words, patches, 30,
                            P_DESTINATION, 3, bits, false);
                        set_internal_cb(words, skip, words.size(), 11, false);
                        const size_t tail = words.size() * sizeof(u32);
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = tail, .reg = ret});
                        if (!scalar_cmov_reg[cc][width].define_aarch64(
                                words, patches, no_recovery, error)) return;
                    }
                    for (u32 direct = 0; direct < 2; ++direct) {
                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(words, patches, direct, false,
                                            address16, has_base, has_index, scale, 31, bits / 8);
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((scalar_load[width + 1] & ~31u) |
                                                        30u);
                                        const auto condition = baseline_condition_words(
                                            static_cast<u8>(cc));
                                        words.insert(
                                            words.end(), condition.begin(), condition.end());
                                        const size_t skip = words.size();
                                        words.push_back(0);
                                        const size_t destination =
                                            words.size() * sizeof(u32);
                                        append_scalar_write(words, patches, 30,
                                            P_DESTINATION, 3, bits, false);
                                        set_internal_cb(
                                            words, skip, words.size(), 11, false);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = destination,
                                                .access_size = scalar_bytes[width + 1],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_memory(
                                                scalar_cmov_mem[cc][width][direct][address16]
                                                    [has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // One-operand MUL/IMUL produces AX or DX:AX / EDX:EAX. P6 keeps undefined SZPA; older
            // CPUs retain the high-half SZPA image and AF=1.
            const auto append_mul_outputs = [&](
                    std::vector<u32> &words,
                    std::vector<native_ci::patch> &patches, u32 bits) {
                words.push_back(a64_lsr_x(30, 11, bits));
                if (bits != 32)
                    words.push_back(a64_ubfx_w(30, 30, 0, bits));
                if (bits == 8) {
                    append_scalar_write(words, patches, 11,
                        P_ACCUMULATOR, 0, 16, false);
                } else {
                    append_scalar_write(words, patches, 11,
                        P_ACCUMULATOR, 0, bits, false);
                    append_scalar_write(words, patches, 30,
                        P_DESTINATION, 2, bits, false);
                }
            };

            for (u32 signed_multiply = 0; signed_multiply < 2; ++signed_multiply) {
                for (u32 width = 0; width < 3; ++width) {
                    const u32 bits = width == 0 ? 8 : width == 1 ? 16 : 32;
                    for (u32 source_high = 0; source_high < 2; ++source_high) {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        if (signed_multiply) {
                            if (bits == 8) {
                                append_scalar_parameter(words, patches, 9,
                                    P_ACCUMULATOR, 0, bits, false);
                                words.push_back(0x13001d29u); // sxtb w9,w9
                                append_scalar_parameter(words, patches, 10,
                                    P_SOURCE, 1, bits, source_high);
                                words.push_back(0x13001d4au); // sxtb w10,w10
                            } else {
                                append_imul_register(words, patches, 9,
                                    P_ACCUMULATOR, 0, bits);
                                append_imul_register(words, patches, 10,
                                    P_SOURCE, 1, bits);
                            }
                        } else {
                            append_scalar_parameter(words, patches, 9,
                                P_ACCUMULATOR, 0, bits, false);
                            append_scalar_parameter(words, patches, 10,
                                P_SOURCE, 1, bits, source_high);
                        }
                        words.push_back(a64_rr(
                            signed_multiply ? 0x9b207c00u : 0x9ba07c00u,
                            11, 9, 10));
                        if (signed_multiply) {
                            if (bits == 32) {
                                words.push_back(0x93407d7eu);
                                words.push_back(0xeb1e017fu);
                            } else if (bits == 16) {
                                words.push_back(0x13003d7eu);
                                words.push_back(0x6b1e017fu);
                            } else {
                                words.push_back(0x13001d7eu);
                                words.push_back(0x6b1e017fu);
                            }
                            words.push_back(0x1a9f07e9u);
                        }
                        append_mul_outputs(words, patches, bits);
                        append_imul_flags(
                            words, bits, signed_multiply != 0);
                        const size_t tail = words.size() * sizeof(u32);
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = tail, .reg = ret});
                        if (!scalar_mul_reg[signed_multiply][width][source_high]
                                 .define_aarch64(
                                     words, patches, no_recovery, error)) return;
                    }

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
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((scalar_load[width] & ~31u) | 10u);
                                        if (signed_multiply && bits != 32)
                                            words.push_back(bits == 8
                                                ? 0x13001d4au : 0x13003d4au);
                                        if (signed_multiply) {
                                            if (bits == 8) {
                                                append_scalar_parameter(words, patches, 9,
                                                    P_ACCUMULATOR, 0, bits, false);
                                                words.push_back(0x13001d29u);
                                            } else {
                                                append_imul_register(words, patches, 9,
                                                    P_ACCUMULATOR, 0, bits);
                                            }
                                        } else {
                                            append_scalar_parameter(words, patches, 9,
                                                P_ACCUMULATOR, 0, bits, false);
                                        }
                                        words.push_back(a64_rr(
                                            signed_multiply ? 0x9b207c00u : 0x9ba07c00u,
                                            11, 9, 10));
                                        if (signed_multiply) {
                                            if (bits == 32) {
                                                words.push_back(0x93407d7eu);
                                                words.push_back(0xeb1e017fu);
                                            } else if (bits == 16) {
                                                words.push_back(0x13003d7eu);
                                                words.push_back(0x6b1e017fu);
                                            } else {
                                                words.push_back(0x13001d7eu);
                                                words.push_back(0x6b1e017fu);
                                            }
                                            words.push_back(0x1a9f07e9u);
                                        }
                                        const size_t destination =
                                            words.size() * sizeof(u32);
                                        append_mul_outputs(words, patches, bits);
                                        append_imul_flags(
                                            words, bits, signed_multiply != 0);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = destination,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_memory(
                                                scalar_mul_mem[signed_multiply][width][direct]
                                                    [address16][has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // DIV/IDIV checks the x86 quotient range before publishing EAX/EDX. AArch64 SDIV does
            // not trap on INT64_MIN/-1.
            const auto append_div32 = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    outlined_code &cold, bool sign, bool region) {
                if (sign) words.push_back(0x93407d29u); // sxtw x9,w9
                append_scalar_parameter(words, patches, 30,
                    P_ACCUMULATOR, 0, 32, false);
                append_scalar_parameter(words, patches, 10,
                    P_DIV_HIGH, 2, 32, false);
                words.push_back(a64_lsl_x(10, 10, 32));
                words.push_back(a64_rr(0xaa000000u, 10, 10, 30));
                const size_t arm = cold.words.size();
                append_exception_arm(cold.words, cold.patches, region);
                cold.enter(words.size(), arm);
                words.push_back(0x34000009u); // cbz w9,#DE
                words.push_back(sign ? 0x9ac90d4bu : 0x9ac9094bu);
                if (sign) {
                    words.push_back(0x93407d7eu); // sxtw x30,w11
                    words.push_back(0xeb1e017fu); // cmp x11,x30
                    cold.enter(words.size(), arm);
                    words.push_back(0x54000001u); // b.ne #DE
                } else {
                    words.push_back(0xd360fd7eu); // lsr x30,x11,#32
                    cold.enter(words.size(), arm);
                    words.push_back(0x3500001eu); // cbnz w30,#DE
                }
                words.push_back(0x9b09a97eu); // msub x30,x11,x9,x10
                const size_t mutation = words.size() * sizeof(u32);
                append_scalar_write(words, patches, 11,
                    P_ACCUMULATOR, 0, 32, false);
                append_scalar_write(words, patches, 30,
                    P_DIV_HIGH, 2, 32, false);
                words.push_back(0x3218018cu);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                    .offset = tail, .reg = ret});
                return mutation;
            };

            const auto append_div_narrow = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    outlined_code &cold, u32 bits, bool region) {
                if (bits == 8) {
                    append_scalar_parameter(words, patches, 10,
                        P_ACCUMULATOR, 0, 16, false);
                } else {
                    append_scalar_parameter(words, patches, 10,
                        P_DIV_HIGH, 2, 16, false);
                    words.push_back(a64_lsl_w(10, 10, 16));
                    append_scalar_parameter(words, patches, 30,
                        P_ACCUMULATOR, 0, 16, false);
                    words.push_back(a64_rr(0x2a000000u, 10, 10, 30));
                }
                const size_t body = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd280001eu, 0xf2a0001eu, 0xf2c0001eu, 0xf2e0001eu});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = body, .parameter_id = P_DIV_NATIVE_BODY, .reg = 30});
                words.push_back(0xd63f03c0u); // blr x30
                const size_t arm = cold.words.size();
                append_exception_arm(cold.words, cold.patches, region);
                cold.enter(words.size(), arm);
                words.push_back(0x3500000bu); // cbnz w11,#DE
                const size_t mutation = words.size() * sizeof(u32);
                if (bits == 8) {
                    append_scalar_write(words, patches, 10,
                        P_ACCUMULATOR, 0, 8, false);
                    append_scalar_write(words, patches, 9,
                        P_ACCUMULATOR, 0, 8, true);
                } else {
                    append_scalar_write(words, patches, 10,
                        P_ACCUMULATOR, 0, 16, false);
                    append_scalar_write(words, patches, 9,
                        P_DIV_HIGH, 2, 16, false);
                }
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                    .offset = tail, .reg = ret});
                return mutation;
            };

            for (u32 sign = 0; sign < 2; ++sign) {
                for (u32 region = 0; region < 2; ++region) {
                    for (u32 source_high = 0; source_high < 2; ++source_high) {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        outlined_code cold;
                        append_scalar_parameter(words, patches, 9,
                            P_SOURCE, 1, 32, false);
                        append_div32(words, patches, cold, sign, region);
                        if (!define_outlined(scalar_div_reg[sign][2][source_high][region],
                                             words, patches, no_recovery, cold)) return;
                        for (u32 narrow_width = 0; narrow_width < 2; ++narrow_width) {
                            const u32 bits = narrow_width == 0 ? 8 : 16;
                            std::vector<u32> narrow;
                            std::vector<native_ci::patch> narrow_patches;
                            outlined_code narrow_cold;
                            append_scalar_parameter(narrow, narrow_patches, 9,
                                P_SOURCE, 1, bits, source_high);
                            append_div_narrow(
                                narrow, narrow_patches, narrow_cold, bits, region);
                            if (!define_outlined(scalar_div_reg[sign][narrow_width]
                                                               [source_high][region],
                                                 narrow, narrow_patches, no_recovery,
                                                 narrow_cold)) return;
                        }
                    }
                    for (u32 direct = 0; direct < 2; ++direct)
                        for (u32 address16 = 0; address16 < 2; ++address16)
                            for (u32 has_base = 0; has_base < 2; ++has_base)
                                for (u32 has_index = 0; has_index < 2; ++has_index)
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        outlined_code cold;
                                        append_scalar_address(words, patches, direct,
                                            false, address16, has_base, has_index, scale, 31, 4);
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back(0xb9400149u); // ldr w9,[x10]
                                        const size_t mutation = append_div32(
                                            words, patches, cold, sign, region);
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = mutation,
                                                .access_size = 4,
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}}};
                                        if (!define_outlined(
                                                scalar_div_mem[sign][2][region][direct]
                                                    [address16][has_base][has_index][scale],
                                                words, patches, recovery, cold)) return;
                                        for (u32 narrow_width = 0;
                                             narrow_width < 2; ++narrow_width) {
                                            const u32 bits = narrow_width == 0 ? 8 : 16;
                                            std::vector<u32> narrow;
                                            std::vector<native_ci::patch> narrow_patches;
                                            outlined_code narrow_cold;
                                            append_scalar_address(narrow, narrow_patches,
                                                direct, false, address16,
                                                has_base, has_index, scale, 31, bits / 8);
                                            const size_t narrow_load =
                                                narrow.size() * sizeof(u32);
                                            narrow.push_back(narrow_width == 0
                                                ? 0x39400149u : 0x79400149u);
                                            const size_t narrow_mutation =
                                                append_div_narrow(narrow, narrow_patches,
                                                    narrow_cold, bits, region);
                                            const std::array narrow_recovery{
                                                native_ci::recovery_site{
                                                    .offset = narrow_load,
                                                    .first_visible_mutation = narrow_mutation,
                                                    .access_size = static_cast<u8>(bits / 8),
                                                    .access = native_ci::fault_access::load,
                                                    .memory = {.base = {10}}}};
                                            if (!define_outlined(
                                                    scalar_div_mem[sign][narrow_width]
                                                        [region][direct][address16]
                                                        [has_base][has_index][scale],
                                                    narrow, narrow_patches,
                                                    narrow_recovery, narrow_cold)) return;
                                        }
                                    }
                }
            }

            // CMPXCHG8B compares EDX:EAX with one retained m64 operand. A
            // matching store precedes ZF publication; a mismatch publishes
            // EDX:EAX and clears ZF without writing memory.
            for (u32 address16 = 0; address16 < 2; ++address16) {
                for (u32 has_base = 0; has_base < 2; ++has_base) {
                    for (u32 has_index = 0; has_index < 2; ++has_index) {
                        for (u32 scale = 0; scale < 4; ++scale) {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_scalar_address(words, patches, false, true,
                                address16, has_base, has_index, scale, 31, 8);
                            words.push_back(a64_rr(0xaa000000u, 30, 31, 10));
                            const size_t load = words.size() * sizeof(u32);
                            words.push_back(0xf94003c9u); // ldr x9,[x30]
                            append_scalar_parameter(words, patches, 10,
                                P_ACCUMULATOR, 0, 32, false);
                            append_scalar_parameter(words, patches, 11,
                                P_DESTINATION, 2, 32, false);
                            words.push_back(a64_bfi_x(10, 11, 32, 32));
                            words.push_back(0xeb0a013fu); // cmp x9,x10
#if !defined(PC_CI_ONE_WINDOW)
                            const size_t mismatch = words.size();
                            words.push_back(0);
#endif
                            append_scalar_parameter(words, patches, 10,
                                P_SOURCE, 3, 32, false);
                            append_scalar_parameter(words, patches, 11,
                                P_COUNT, 1, 32, false);
                            words.push_back(a64_bfi_x(10, 11, 32, 32));
#if defined(PC_CI_ONE_WINDOW)
                            // A mismatch writes the old value back, as the hardware does.
                            words.push_back(0x9a89014au); // csel x10,x10,x9,eq
#endif
                            const size_t store = words.size() * sizeof(u32);
                            words.push_back(0xf90003cau); // str x10,[x30]
#if defined(PC_CI_ONE_WINDOW)
                            const size_t mismatch = words.size();
                            words.push_back(0);
#endif
                            words.push_back(0x5280002au); // mov w10,#1
                            words.push_back(a64_bfi_x(6, 10, 30, 1));
                            const size_t done = words.size();
                            words.push_back(0);
                            const size_t mismatch_target = words.size();
                            append_scalar_write(words, patches, 9,
                                P_ACCUMULATOR, 0, 32, false);
                            words.push_back(a64_lsr_x(10, 9, 32));
                            append_scalar_write(words, patches, 10,
                                P_DESTINATION, 2, 32, false);
                            words.push_back(a64_rr(0x2a000000u, 10, 31, 31));
                            words.push_back(a64_bfi_x(6, 10, 30, 1));
                            const size_t done_target = words.size();
                            set_internal_bne(words, mismatch, mismatch_target);
                            set_internal_b(words, done, done_target);
                            const size_t tail = words.size() * sizeof(u32);
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({
                                .kind = native_ci::patch_kind::terminal,
                                .offset = tail, .reg = ret});
                            const std::array recovery{
                                native_ci::recovery_site{
                                    .offset = load,
                                    .first_visible_mutation = store,
                                    .access_size = 8,
                                    .access = native_ci::fault_access::load,
                                    .memory = {.base = {30}}},
                                native_ci::recovery_site{
                                    .offset = store,
                                    .first_visible_mutation = store,
                                    .access_size = 8,
                                    .access = native_ci::fault_access::store,
                                    .memory = {.base = {30},
                                               .value_register = {10}}}};
                            if (!define_memory(
                                    scalar_cmpxchg8b_mem[address16][has_base][has_index][scale],
                                    words, patches, recovery)) return;
                        }
                    }
                }
            }

            // INC/DEC retain the entry CF while publishing every other ALU flag; NEG is SUB with a
            // zero left operand.
            for (u32 operation = 0; operation < 4; ++operation) {
                const bool incdec = operation < 2;
                const bool bitwise_not = operation == 2;
                const u32 alu_operation = operation == 0 ? 0u : 5u;
                for (u32 width = 0; width < 3; ++width) {
                    const u32 bits = width == 0 ? 8 : width == 1 ? 16 : 32;
                    for (u32 high = 0; high < 2; ++high) {
                        std::vector<u32> words;
                        std::vector<native_ci::patch> patches;
                        append_scalar_parameter(words, patches, 9,
                            P_DESTINATION, 3, bits, high);
                        if (bitwise_not) {
                            words.push_back(a64_rr(0x2a200000u, 11, 31, 9));
                            if (bits != 32)
                                words.push_back(a64_ubfx_w(11, 11, 0, bits));
                        } else {
                            if (incdec) {
                                words.push_back(0x5280002au); // mov w10,#1
                            } else {
                                words.push_back(a64_rr(
                                    0x2a000000u, 10, 31, 9));
                                words.push_back(a64_rr(
                                    0x2a000000u, 9, 31, 31));
                            }
                            append_scalar_flags(words, alu_operation, bits, true, incdec);
                        }
                        append_scalar_destination(words, patches, bits, high);
                        const size_t tail = words.size() * sizeof(u32);
                        words.push_back(0xd61f0000u | (ret << 5));
                        patches.push_back({.kind = native_ci::patch_kind::terminal,
                            .offset = tail, .reg = ret});
                        if (!scalar_unary_reg[operation][width][high]
                                 .define_aarch64(
                                     words, patches, no_recovery, error)) return;
                    }

                    for (u32 address16 = 0; address16 < 2; ++address16) {
                        for (u32 has_base = 0; has_base < 2; ++has_base) {
                            for (u32 has_index = 0; has_index < 2; ++has_index) {
                                for (u32 scale = 0; scale < 4; ++scale) {
                                    std::vector<u32> words;
                                    std::vector<native_ci::patch> patches;
                                    append_scalar_address(words, patches, false, true,
                                        address16, has_base, has_index, scale,
                                        31, scalar_bytes[width]);
                                    words.push_back(a64_rr(
                                        0xaa000000u, 30, 31, 10));
                                    const size_t load = words.size() * sizeof(u32);
                                    words.push_back((width == 0          ? 0x39400000u
                                        : width == 1 ? 0x79400000u
                                                     : 0xb9400000u) |
                                        (30u << 5) | 9u);
                                    if (bitwise_not) {
                                        words.push_back(a64_rr(
                                            0x2a200000u, 11, 31, 9));
                                        if (bits != 32)
                                            words.push_back(
                                                a64_ubfx_w(11, 11, 0, bits));
                                    } else {
                                        if (incdec) {
                                            words.push_back(0x5280002au);
                                        } else {
                                            words.push_back(a64_rr(
                                                0x2a000000u, 10, 31, 9));
                                            words.push_back(a64_rr(
                                                0x2a000000u, 9, 31, 31));
                                        }
                                        append_scalar_result(
                                            words, alu_operation, bits);
                                    }
                                    const size_t store = words.size() * sizeof(u32);
                                    words.push_back((width == 0          ? 0x39000000u
                                        : width == 1 ? 0x79000000u
                                                     : 0xb9000000u) |
                                        (30u << 5) | 11u);
                                    if (!bitwise_not)
                                        append_scalar_flags(
                                            words, alu_operation, bits, false, incdec);
                                    const size_t tail = words.size() * sizeof(u32);
                                    words.push_back(0xd61f0000u | (ret << 5));
                                    patches.push_back({
                                        .kind = native_ci::patch_kind::terminal,
                                        .offset = tail, .reg = ret});
                                    const std::array recovery{
                                        native_ci::recovery_site{
                                            .offset = load,
                                            .first_visible_mutation = store,
                                            .access_size = scalar_bytes[width],
                                            .access = native_ci::fault_access::load,
                                            .memory = {.base = {30}}},
                                        native_ci::recovery_site{
                                            .offset = store,
                                            .first_visible_mutation = store,
                                            .access_size = scalar_bytes[width],
                                            .access = native_ci::fault_access::store,
                                            .memory = {.base = {30},
                                                       .value_register = {11}}}};
                                    if (!define_memory(
                                            scalar_unary_mem[operation][width][address16][has_base]
                                                [has_index][scale],
                                            words, patches, recovery)) return;
                                }
                            }
                        }
                    }
                }
            }

            for (u32 operation = 0; operation < 9; ++operation) {
                const bool compare = operation >= 7;
                for (u32 width = 0; width < 3; ++width) {
                    const u32 bits = width == 0 ? 8 : width == 1 ? 16 : 32;
                    for (u32 direct = 0; direct < 2; ++direct) {
                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        for (u32 high = 0; high < 2; ++high) {
                                            std::vector<u32> words;
                                            std::vector<native_ci::patch> patches;
                                            append_scalar_address(words, patches, direct, false,
                                                address16, has_base, has_index, scale,
                                                31, scalar_bytes[width]);
                                            const size_t load = words.size() * sizeof(u32);
                                            words.push_back(scalar_load[width]);
                                            append_scalar_parameter(words, patches, 9,
                                                P_DESTINATION, 3, bits, high);
                                            words.push_back(a64_rr(
                                                0x2a000000u, 10, 31, 11));
                                            const size_t visible =
                                                append_scalar_flags(words, operation, bits, true);
                                            if (!compare)
                                                append_scalar_destination(
                                                    words, patches, bits, high);
                                            const size_t tail = words.size() * sizeof(u32);
                                            words.push_back(0xd61f0000u | (ret << 5));
                                            patches.push_back({
                                                .kind = native_ci::patch_kind::terminal,
                                                .offset = tail, .reg = ret});
                                            const std::array recovery{
                                                native_ci::recovery_site{
                                                    .offset = load,
                                                    .first_visible_mutation = visible,
                                                    .access_size = scalar_bytes[width],
                                                    .access = native_ci::fault_access::load,
                                                    .memory = {.base = {10}}}};
                                            if (!define_memory(
                                                    scalar_alu_reg_mem[operation][width][high]
                                                        [direct][address16][has_base][has_index]
                                                        [scale],
                                                    words, patches, recovery)) return;

                                            words.clear();
                                            patches.clear();
                                            append_scalar_address(words, patches,
                                                compare && direct, !compare,
                                                address16, has_base, has_index, scale,
                                                31, scalar_bytes[width]);
                                            if (!compare)
                                                words.push_back(a64_rr(
                                                    0xaa000000u, 30, 31, 10));
                                            const u32 pointer = compare ? 10 : 30;
                                            const size_t rmw_load =
                                                words.size() * sizeof(u32);
                                            words.push_back((width == 0          ? 0x39400000u
                                                : width == 1 ? 0x79400000u
                                                             : 0xb9400000u) |
                                                (pointer << 5) | 9u);
                                            append_scalar_parameter(words, patches, 10,
                                                P_SOURCE, 2, bits, high);
                                            size_t store = 0;
                                            if (!compare) {
                                                append_scalar_result(words, operation, bits);
                                                store = words.size() * sizeof(u32);
                                                words.push_back((width == 0          ? 0x39000000u
                                                    : width == 1 ? 0x79000000u
                                                                 : 0xb9000000u) |
                                                    (30u << 5) | 11u);
                                            }
                                            const size_t flag_visible =
                                                append_scalar_flags(words, operation, bits, compare);
                                            const size_t rmw_tail =
                                                words.size() * sizeof(u32);
                                            words.push_back(0xd61f0000u | (ret << 5));
                                            patches.push_back({
                                                .kind = native_ci::patch_kind::terminal,
                                                .offset = rmw_tail, .reg = ret});
                                            std::vector<native_ci::recovery_site> rmw_recovery{
                                                {.offset = rmw_load,
                                                 .first_visible_mutation = compare
                                                     ? flag_visible : store,
                                                 .access_size = scalar_bytes[width],
                                                 .access = native_ci::fault_access::load,
                                                 .memory = {.base = {
                                                     static_cast<u64>(pointer)}}}};
                                            if (!compare)
                                                rmw_recovery.push_back({
                                                    .offset = store,
                                                    .first_visible_mutation = store,
                                                    .access_size = scalar_bytes[width],
                                                    .access = native_ci::fault_access::store,
                                                    .memory = {.base = {30},
                                                               .value_register = {11}}});
                                            if (!define_memory(
                                                    scalar_alu_mem_reg[operation][width][high]
                                                        [direct][address16][has_base][has_index]
                                                        [scale],
                                                    words, patches, rmw_recovery)) return;
                                        }

                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_scalar_address(words, patches,
                                            compare && direct, !compare,
                                            address16, has_base, has_index, scale,
                                            31, scalar_bytes[width]);
                                        if (!compare)
                                            words.push_back(a64_rr(
                                                0xaa000000u, 30, 31, 10));
                                        const u32 pointer = compare ? 10 : 30;
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((width == 0          ? 0x39400000u
                                            : width == 1 ? 0x79400000u
                                                         : 0xb9400000u) |
                                            (pointer << 5) | 9u);
                                        append_scalar_immediate(words, patches, 10, bits);
                                        size_t store = 0;
                                        if (!compare) {
                                            append_scalar_result(words, operation, bits);
                                            store = words.size() * sizeof(u32);
                                            words.push_back((width == 0          ? 0x39000000u
                                                : width == 1 ? 0x79000000u
                                                             : 0xb9000000u) |
                                                (30u << 5) | 11u);
                                        }
                                        const size_t flag_visible =
                                            append_scalar_flags(words, operation, bits, compare);
                                        const size_t tail = words.size() * sizeof(u32);
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail, .reg = ret});
                                        std::vector<native_ci::recovery_site> recovery{
                                            {.offset = load,
                                             .first_visible_mutation = compare
                                                 ? flag_visible : store,
                                             .access_size = scalar_bytes[width],
                                             .access = native_ci::fault_access::load,
                                             .memory = {.base = {
                                                 static_cast<u64>(pointer)}}}};
                                        if (!compare)
                                            recovery.push_back({
                                                .offset = store,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::store,
                                                .memory = {.base = {30},
                                                           .value_register = {11}}});
                                        if (!define_memory(
                                                scalar_alu_mem_imm[operation][width][direct]
                                                    [address16][has_base][has_index][scale],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }
