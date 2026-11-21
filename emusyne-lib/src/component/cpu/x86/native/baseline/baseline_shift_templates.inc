            const auto append_shift_count = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 output, bool from_cl, u64 count_parameter = P_SOURCE) {
                const size_t at = words.size() * sizeof(u32);
                if (from_cl) {
                    words.push_back(a64_ubfx_w(output, 1, 0, 5));
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                        .offset = at, .parameter_id = count_parameter,
                        .initial_bits = 1});
                } else {
                    words.insert(words.end(), {
                        0xd2800000u | output, 0xf2a00000u | output,
                        0xf2c00000u | output, 0xf2e00000u | output});
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                        .offset = at, .parameter_id = P_IMMEDIATE,
                        .reg = static_cast<u8>(output)});
                }
                words.push_back(0x12001000u | (output << 5) | output); // and #31
            };

            const auto append_shift_result = [&](
                    std::vector<u32> &words, u32 operation, u32 bits) {
                if (operation == 0 || operation == 1) { // ROL/ROR
                    words.push_back(a64_rr(0x2a000000u, 11, 31, 9));
                    const size_t loop = words.size();
                    words.push_back(a64_ubfx_w(
                        9, 11, operation == 0 ? bits - 1 : 0, 1));
                    words.push_back(operation == 0
                        ? a64_lsl_w(11, 11, 1)
                        : 0x53017d6bu); // lsr w11,w11,#1
                    words.push_back(operation == 0
                        ? (0x33000000u | (9u << 5) | 11u) // bfxil w11,w9,#0,#1
                        : (0x33000000u | (((32 - (bits - 1)) & 31) << 16) |
                           (9u << 5) | 11u)); // bfi w11,w9,#bits-1,#1
                    if (bits != 32)
                        words.push_back(a64_ubfx_w(11, 11, 0, bits));
                    words.push_back(0x7100054au); // subs w10,w10,#1
                    const size_t branch = words.size();
                    words.push_back(0);
                    set_internal_bne(words, branch, loop);
                } else if (operation == 2 || operation == 3) { // RCL/RCR
                    words.push_back(a64_ubfx_x(11, 6, 29, 1));
                    words.push_back(a64_lsl_x(11, 11, bits));
                    words.push_back(a64_rr(0xaa000000u, 11, 11, 9));
                    const size_t loop = words.size();
                    words.push_back(a64_ubfx_x(
                        9, 11, operation == 2 ? bits : 0, 1));
                    words.push_back(operation == 2
                        ? a64_lsl_x(11, 11, 1)
                        : a64_lsr_x(11, 11, 1));
                    words.push_back(a64_bfi_x(
                        11, 9, operation == 2 ? 0 : bits, 1));
                    words.push_back(a64_ubfx_x(11, 11, 0, bits + 1));
                    words.push_back(0x7100054au); // subs w10,w10,#1
                    const size_t branch = words.size();
                    words.push_back(0);
                    set_internal_bne(words, branch, loop);
                } else if (operation == 4 || operation == 6) {
                    words.push_back(a64_rr(0x1ac02000u, 11, 9, 10)); // lslv
                    if (bits != 32)
                        words.push_back(a64_ubfx_w(11, 11, 0, bits));
                } else if (operation == 5) {
                    words.push_back(a64_rr(0x1ac02400u, 11, 9, 10)); // lsrv
                    if (bits != 32)
                        words.push_back(a64_ubfx_w(11, 11, 0, bits));
                } else {
                    if (bits == 8) words.push_back(0x13001d2bu); // sxtb w11,w9
                    else if (bits == 16) words.push_back(0x13003d2bu); // sxth
                    else words.push_back(a64_rr(0x2a000000u, 11, 31, 9));
                    words.push_back(a64_rr(0x1ac02800u, 11, 11, 10)); // asrv
                    if (bits != 32)
                        words.push_back(a64_ubfx_w(11, 11, 0, bits));
                }
            };

            const auto append_shift_flags = [&](
                    std::vector<u32> &words, u32 operation, u32 bits) {
                if (operation <= 3) {
                    if (operation == 0) {
                        words.push_back(a64_ubfx_x(30, 11, 0, 1));
                        words.push_back(a64_ubfx_x(9, 11, bits - 1, 1));
                        words.push_back(a64_rr(0x4a000000u, 9, 9, 30));
                    } else if (operation == 1) {
                        words.push_back(a64_ubfx_x(30, 11, bits - 1, 1));
                        words.push_back(a64_ubfx_x(9, 11, bits - 2, 1));
                        words.push_back(a64_rr(0x4a000000u, 9, 9, 30));
                    } else if (operation == 2) {
                        words.push_back(a64_ubfx_x(30, 11, bits, 1));
                        words.push_back(a64_ubfx_x(9, 11, bits - 1, 1));
                        words.push_back(a64_rr(0x4a000000u, 9, 9, 30));
                    } else {
                        words.push_back(a64_ubfx_x(30, 11, bits, 1));
                        words.push_back(a64_ubfx_x(9, 11, bits - 1, 1));
                        words.push_back(a64_ubfx_x(10, 11, bits - 2, 1));
                        words.push_back(a64_rr(0x4a000000u, 9, 9, 10));
                    }
                    words.push_back(a64_bfi_x(6, 30, 29, 1));
                    words.push_back(a64_bfi_x(6, 9, 28, 1));
                    return;
                }

                if (operation == 4 || operation == 6) { // SHL
                    words.push_back(0x52800000u | (bits << 5) | 30u);
                    words.push_back(a64_rr(0x4b000000u, 30, 30, 10));
                    words.push_back(a64_rr(0x1ac02400u, 30, 9, 30));
                    words.push_back(a64_ubfx_w(30, 30, 0, 1));
                    if (bits == 8 && C::traits::byte_shift_carry_recirc) {
                        words.push_back(a64_ubfx_w(9, 9, 0, 1));
                        words.push_back(0x7200095fu); // tst w10,#7
                        words.push_back(0x1a9f0129u); // csel w9,w9,wzr,eq
                        words.push_back(0x7100215fu); // cmp w10,#8
                        words.push_back(0x1a9e813eu); // csel w30,w9,w30,hi
                    }
                    words.push_back(a64_ubfx_w(9, 11, bits - 1, 1));
                    words.push_back(a64_rr(0x4a000000u, 9, 9, 30));
                } else {
                    // SHR's count-one OF and SAR's saturated CF: the original sign.
                    words.push_back(a64_ubfx_w(30, 9, bits - 1, 1));
                    words.push_back(a64_bfi_x(11, 30, 32, 1));
                    words.push_back(0x5100055eu); // sub w30,w10,#1
                    words.push_back(a64_rr(0x1ac02400u, 30, 9, 30));
                    words.push_back(a64_ubfx_w(30, 30, 0, 1));
                    if (operation == 5 && bits == 8 &&
                        C::traits::byte_shift_carry_recirc) {
                        words.push_back(a64_ubfx_w(9, 9, 7, 1));
                        words.push_back(0x7200095fu); // tst w10,#7
                        words.push_back(0x1a9f0129u); // csel w9,w9,wzr,eq
                        words.push_back(0x7100215fu); // cmp w10,#8
                        words.push_back(0x1a9e813eu); // csel w30,w9,w30,hi
                    }
                    words.push_back(a64_ubfx_x(9, 11, 32, 1));
                    if (operation == 5) {
                        words.push_back(0x7100055fu); // cmp w10,#1
                        words.push_back(0x1a9f0129u); // csel w9,w9,wzr,eq
                    } else {
                        if (bits != 32) {
                            words.push_back(0x7100001fu | (bits << 10) |
                                            (10u << 5)); // cmp w10,#bits
                            words.push_back(0x1a9e813eu); // csel w30,w9,w30,hi
                        }
                        words.push_back(a64_rr(0x2a000000u, 9, 31, 31));
                    }
                }

                words.push_back(a64_ubfx_w(12, 11, 0, 8));
                words.push_back(0x3218018cu); // orr w12,w12,#0x100
                words.push_back(a64_ubfx_w(10, 11, bits - 1, 1));
                words.push_back(a64_rr(0x2a000000u, 10, 31, 10, 31));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 30, 29));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 9, 28));
                words.push_back(0x7100017fu); // cmp w11,#0
                words.push_back(0x1a9f17ebu); // cset w11,eq
                words.push_back(a64_rr(0x2a000000u, 10, 10, 11, 30));
                words.push_back(a64_rr(0x2a000000u, 6, 31, 10));
            };

            for (u32 operation = 0; operation < 8; ++operation) {
                for (u32 width = 0; width < 3; ++width) {
                    const u32 bits = width == 0 ? 8 : width == 1 ? 16 : 32;
                    for (u32 from_cl = 0; from_cl < 2; ++from_cl) {
                        for (u32 high = 0; high < 2; ++high) {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_shift_count(words, patches, 10, from_cl);
                            const size_t zero = words.size();
                            words.push_back(0);
                            append_scalar_parameter(words, patches, 9,
                                P_DESTINATION, 3, bits, high);
                            append_shift_result(words, operation, bits);
                            append_scalar_destination(words, patches, bits, high);
                            append_shift_flags(words, operation, bits);
                            const size_t tail = words.size();
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({.kind = native_ci::patch_kind::terminal,
                                .offset = tail * sizeof(u32), .reg = ret});
                            set_internal_cb(words, zero, tail, 10, false);
                            if (!scalar_shift_reg[operation][width][high][from_cl]
                                     .define_aarch64(
                                         words, patches, no_recovery, error)) return;
                        }

                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_shift_count(words, patches, 11, from_cl);
                                        const size_t nonzero_branch = words.size();
                                        words.push_back(0);

                                        append_scalar_address(words, patches, false, false,
                                            address16, has_base, has_index, scale,
                                            31, scalar_bytes[width]);
                                        const size_t zero_load = words.size() * sizeof(u32);
                                        words.push_back(scalar_load[width]);
                                        const size_t zero_done = words.size();
                                        words.push_back(0);

                                        const size_t nonzero = words.size();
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
                                        words.push_back(a64_rr(
                                            0x2a000000u, 10, 31, 11));
                                        append_shift_result(words, operation, bits);
                                        const size_t store = words.size() * sizeof(u32);
                                        words.push_back((width == 0          ? 0x39000000u
                                            : width == 1 ? 0x79000000u
                                                         : 0xb9000000u) |
                                            (30u << 5) | 11u);
                                        append_shift_flags(words, operation, bits);
                                        const size_t tail = words.size();
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail * sizeof(u32), .reg = ret});
                                        set_internal_cb(
                                            words, nonzero_branch, nonzero, 11, true);
                                        set_internal_b(words, zero_done, tail);
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = zero_load,
                                                .first_visible_mutation = store,
                                                .access_size = scalar_bytes[width],
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {10}}},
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
                                                scalar_shift_mem[operation][width][address16]
                                                    [has_base][has_index][scale][from_cl],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // SHLD/SHRD: 386/P5 behavior repeats the source for undefined counts 17..31,
            // while P6 repeats the destination around it.
            const auto append_dshift_result = [&](
                    std::vector<u32> &words, bool left, u32 bits) {
                if (bits == 32) {
                    if (left) {
                        words.push_back(a64_bfi_x(11, 9, 32, 32)); // dst:src
                        words.push_back(a64_rr(0xaa000000u, 9, 31, 11));
                        words.push_back(a64_rr(0x9ac02000u, 11, 9, 10));
                        words.push_back(a64_lsr_x(11, 11, 32));
                    } else {
                        words.push_back(a64_bfi_x(9, 11, 32, 32)); // src:dst
                        words.push_back(a64_rr(0x9ac02400u, 11, 9, 10));
                    }
                    return;
                }

                if (left) {
                    // P6 dst:src:dst; pre-P6 dst:src:src.
                    words.push_back(a64_bfi_x(9, 9, 32, 16));
                    words.push_back(a64_bfi_x(9, 11, 16, 16));
                    if (!C::traits::dshift16_p6_wrap)
                        words.push_back(a64_bfi_x(9, 11, 0, 16));
                    words.push_back(a64_rr(0x9ac02000u, 11, 9, 10));
                    words.push_back(a64_ubfx_x(11, 11, 32, 16));
                } else {
                    // P6 dst:src:dst; pre-P6 src:src:dst.
                    words.push_back(a64_bfi_x(
                        9, C::traits::dshift16_p6_wrap ? 9 : 11, 32, 16));
                    words.push_back(a64_bfi_x(9, 11, 16, 16));
                    words.push_back(a64_rr(0x9ac02400u, 11, 9, 10));
                    words.push_back(a64_ubfx_x(11, 11, 0, 16));
                }
            };

            const auto append_dshift_flags = [&](
                    std::vector<u32> &words, bool left, u32 bits) {
                if (left) {
                    words.push_back(0x52800000u |
                                    ((bits == 32 ? 64u : 48u) << 5) | 30u);
                    words.push_back(a64_rr(0x4b000000u, 30, 30, 10));
                } else {
                    words.push_back(0x5100055eu); // sub w30,w10,#1
                }
                words.push_back(a64_rr(0x9ac02400u, 30, 9, 30));
                words.push_back(a64_ubfx_x(30, 30, 0, 1));

                // OF is defined only for count one.
                words.push_back(a64_ubfx_x(9, 9, left ? 32u : 0u, bits));
                words.push_back(a64_rr(0x4a000000u, 9, 9, 11));
                words.push_back(a64_ubfx_w(9, 9, bits - 1, 1));
                words.push_back(0x7100055fu); // cmp w10,#1
                words.push_back(a64_ubfx_w(10, 6, 28, 1));
                words.push_back(0x1a8a0129u); // csel w9,w9,w10,eq

                words.push_back(a64_ubfx_w(12, 11, 0, 8));
                words.push_back(0x3218018cu); // orr w12,w12,#0x100
                words.push_back(a64_ubfx_w(10, 11, bits - 1, 1));
                words.push_back(a64_rr(0x2a000000u, 10, 31, 10, 31));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 30, 29));
                words.push_back(a64_rr(0x2a000000u, 10, 10, 9, 28));
                words.push_back(0x7100017fu); // cmp w11,#0
                words.push_back(0x1a9f17ebu); // cset w11,eq
                words.push_back(a64_rr(0x2a000000u, 10, 10, 11, 30));
                words.push_back(a64_rr(0x2a000000u, 6, 31, 10));
            };

            for (u32 direction = 0; direction < 2; ++direction) {
                const bool left = direction == 0;
                for (u32 width = 0; width < 2; ++width) {
                    const u32 bits = width == 0 ? 16 : 32;
                    for (u32 from_cl = 0; from_cl < 2; ++from_cl) {
                        {
                            std::vector<u32> words;
                            std::vector<native_ci::patch> patches;
                            append_shift_count(
                                words, patches, 10, from_cl, P_COUNT);
                            const size_t zero = words.size();
                            words.push_back(0);
                            append_scalar_parameter(
                                words, patches, 11, P_SOURCE, 1, bits, false);
                            append_scalar_parameter(
                                words, patches, 9, P_DESTINATION, 3, bits, false);
                            append_dshift_result(words, left, bits);
                            append_scalar_destination(
                                words, patches, bits, false);
                            append_dshift_flags(words, left, bits);
                            const size_t tail = words.size();
                            words.push_back(0xd61f0000u | (ret << 5));
                            patches.push_back({
                                .kind = native_ci::patch_kind::terminal,
                                .offset = tail * sizeof(u32), .reg = ret});
                            set_internal_cb(words, zero, tail, 10, false);
                            if (!scalar_dshift_reg[direction][width][from_cl]
                                     .define_aarch64(
                                         words, patches, no_recovery, error)) return;
                        }

                        for (u32 address16 = 0; address16 < 2; ++address16) {
                            for (u32 has_base = 0; has_base < 2; ++has_base) {
                                for (u32 has_index = 0; has_index < 2; ++has_index) {
                                    for (u32 scale = 0; scale < 4; ++scale) {
                                        std::vector<u32> words;
                                        std::vector<native_ci::patch> patches;
                                        append_shift_count(
                                            words, patches, 10, from_cl, P_COUNT);
                                        const size_t zero = words.size();
                                        words.push_back(0);
                                        append_scalar_parameter(
                                            words, patches, 11, P_SOURCE, 1,
                                            bits, false);
                                        words.push_back(a64_bfi_x(11, 10, 32, 5));
                                        append_scalar_address(
                                            words, patches, false, true,
                                            address16, has_base, has_index, scale, 31, bits / 8);
                                        words.push_back(a64_rr(
                                            0xaa000000u, 30, 31, 10));
                                        const size_t load = words.size() * sizeof(u32);
                                        words.push_back((bits == 16
                                            ? 0x79400000u : 0xb9400000u) |
                                            (30u << 5) | 9u);
                                        words.push_back(a64_ubfx_x(10, 11, 32, 5));
                                        append_dshift_result(words, left, bits);
                                        const size_t store = words.size() * sizeof(u32);
                                        words.push_back((bits == 16
                                            ? 0x79000000u : 0xb9000000u) |
                                            (30u << 5) | 11u);
                                        append_dshift_flags(words, left, bits);
                                        const size_t tail = words.size();
                                        words.push_back(0xd61f0000u | (ret << 5));
                                        patches.push_back({
                                            .kind = native_ci::patch_kind::terminal,
                                            .offset = tail * sizeof(u32), .reg = ret});
                                        set_internal_cb(words, zero, tail, 10, false);
                                        const std::array recovery{
                                            native_ci::recovery_site{
                                                .offset = load,
                                                .first_visible_mutation = store,
                                                .access_size = static_cast<u8>(bits / 8),
                                                .access = native_ci::fault_access::load,
                                                .memory = {.base = {30}}},
                                            native_ci::recovery_site{
                                                .offset = store,
                                                .first_visible_mutation = store,
                                                .access_size = static_cast<u8>(bits / 8),
                                                .access = native_ci::fault_access::store,
                                                .memory = {.base = {30},
                                                           .value_register = {11}}}};
                                        if (!define_memory(
                                                scalar_dshift_mem[direction][width][address16]
                                                    [has_base][has_index][scale][from_cl],
                                                words, patches, recovery)) return;
                                    }
                                }
                            }
                        }
                    }
                }
            }
