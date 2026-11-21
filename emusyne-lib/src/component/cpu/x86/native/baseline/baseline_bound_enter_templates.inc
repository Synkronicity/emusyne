            for (u32 region = 0; region < 2; ++region)
            for (u32 o32 = 0; o32 < 2; ++o32)
            for (u32 direct = 0; direct < 2; ++direct)
            for (u32 address16 = 0; address16 < 2; ++address16)
            for (u32 has_base = 0; has_base < 2; ++has_base)
            for (u32 has_index = 0; has_index < 2; ++has_index)
            for (u32 scale = 0; scale < 4; ++scale) {
                // BOUND reads the lower and then the upper bound before comparing; nothing
                // mutates before #BR. The address size truncates only the operand's offset:
                // the upper bound follows it without a 64K wrap, and one past the segment
                // limit is a limit fault.
                const u32 width = o32 ? 4 : 2;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                append_exception_arm(cold.words, cold.patches, region);
                append_scalar_address(words, patches, direct, false, address16,
                                      has_base, has_index, scale, 31, width, 2 * width);
                words.push_back(0x9100014bu | (width << 10)); // add x11,x10,#w
                const size_t low = words.size() * sizeof(u32);
                words.push_back(o32 ? 0xb9400149u : 0x79c00149u); // ldr(sh) w9,[x10]
                append_segment_rest(words);
                const size_t high = words.size() * sizeof(u32);
                words.push_back(o32 ? 0xb940016bu : 0x79c0016bu); // ldr(sh) w11,[x11]
                append_scalar_parameter(words, patches, 30, P_SOURCE, 0, o32 ? 32 : 16, false);
                if (!o32) words.push_back(0x13003fdeu); // sxth w30,w30
                words.push_back(0x6b0903dfu); // cmp w30,w9
                cold.enter(words.size(), 0);
                words.push_back(0x5400000bu); // b.lt #BR
                words.push_back(0x6b0b03dfu); // cmp w30,w11
                cold.enter(words.size(), 0);
                words.push_back(0x5400000cu); // b.gt #BR
                const size_t tail = words.size();
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail * sizeof(u32), .reg = ret});
                const std::array recovery{
                    native_ci::recovery_site{.offset = low, .first_visible_mutation = tail * 4,
                        .access_size = static_cast<u8>(width),
                        .access = native_ci::fault_access::load, .memory = {.base = {10}}},
                    native_ci::recovery_site{.offset = high, .first_visible_mutation = tail * 4,
                        .access_size = static_cast<u8>(width),
                        .access = native_ci::fault_access::load, .memory = {.base = {11}}}};
                if (!define_outlined(bound[region][o32][direct][address16][has_base]
                                          [has_index][scale],
                                     words, patches, recovery, cold)) return;
            }
            {
                // ARPL r/m16 register form: only ZF changes among the flags.
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_parameter(words, patches, 9, P_DESTINATION, 0, 16, false);
                append_scalar_parameter(words, patches, 10, P_SOURCE, 0, 16, false);
                words.insert(words.end(), {
                    a64_ubfx_w(11, 9, 0, 2), a64_ubfx_w(30, 10, 0, 2),
                    0x6b1e017fu, // cmp w11,w30
                    0x1a9f27ebu, // cset w11,lo
                    0x121e7529u, // and w9,w9,#~3
                    0x2a1e0129u, // orr w9,w9,w30
                });
                const size_t skip = words.size();
                words.push_back(0); // cbz w11
                append_scalar_write(words, patches, 9, P_DESTINATION, 0, 16, false);
                set_internal_cb(words, skip, words.size(), 11, false);
                words.push_back(a64_bfi_x(6, 11, 30, 1)); // ZF
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!arpl_reg.define_aarch64(words, patches, no_recovery, error)) return;
            }
            for (u32 address16 = 0; address16 < 2; ++address16)
            for (u32 has_base = 0; has_base < 2; ++has_base)
            for (u32 has_index = 0; has_index < 2; ++has_index)
            for (u32 scale = 0; scale < 4; ++scale) {
                // Memory ARPL reads, stores only when the RPL is raised.
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_scalar_address(words, patches, false, true, address16,
                                      has_base, has_index, scale, 31, 2);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0x79400149u); // ldrh w9,[x10]
                append_scalar_parameter(words, patches, 30, P_SOURCE, 0, 16, false);
                words.insert(words.end(), {
                    a64_ubfx_w(11, 9, 0, 2), a64_ubfx_w(30, 30, 0, 2),
                    0x6b1e017fu, 0x1a9f27ebu, 0x121e7529u, 0x2a1e0129u});
                const size_t skip = words.size();
                words.push_back(0);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0x79000149u); // strh w9,[x10]
                set_internal_cb(words, skip, words.size(), 11, false);
                const size_t flags = words.size() * sizeof(u32);
                words.push_back(a64_bfi_x(6, 11, 30, 1));
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                const std::array recovery{
                    native_ci::recovery_site{.offset = load, .first_visible_mutation = store,
                        .access_size = 2, .access = native_ci::fault_access::load,
                        .memory = {.base = {10}}},
                    native_ci::recovery_site{.offset = store, .first_visible_mutation = store,
                        .access_size = 2, .access = native_ci::fault_access::store,
                        .memory = {.base = {10}, .value_register = {9}}}};
                if (!define_memory(
                        arpl_mem[address16][has_base][has_index][scale],
                        words, patches, recovery)) return;
            }

            for (u32 o32 = 0; o32 < 2; ++o32)
            for (u32 level = 0; level < 32; ++level) {
                // ENTER: ESP/EBP move only after every access. Nested source frames are read at
                // EBP - n*width: the walk steps at the 32-bit stack size, not the operand size.
                const u32 width = o32 ? 4 : 2;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                std::vector<native_ci::recovery_site> recovery;
                if (segmented) {
                    // With a 16-bit SS, every push and nested read is wrapped to SP.
                    append_scalar_immediate(words, patches, 10, 32);
                    const size_t skip = words.size();
                    words.push_back(0); // cbz w10
                    size_t at = words.size() * sizeof(u32);
                    words.push_back(0x4b0a0089u); // sub w9,Wesp,w10
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn, .offset = at,
                                       .parameter_id = P_STACK, .initial_bits = 4});
                    words.push_back(0x51000129u | ((width * (level + 1)) << 10));
                    stack_address(words, patches, true, 1);
                    set_internal_cb(words, skip, words.size(), 10, false);
                    at = words.size() * sizeof(u32);
                    words.push_back(0x2a0403edu); // mov w13,Wesp
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                       .parameter_id = P_STACK, .initial_bits = 4});
                    const auto push = [&] {
                        words.push_back(0x510001adu | (width << 10)); // sub w13,w13,#w
                        words.push_back(0x2a0d03e9u); // mov w9,w13
                        stack_address(words, patches, true, width);
                        const size_t store = words.size() * sizeof(u32);
                        words.push_back(o32 ? 0xb900014bu : 0x7900014bu);
                        recovery.push_back({.offset = store, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width),
                            .access = native_ci::fault_access::store,
                            .memory = {.base = {10}, .value_register = {11}}});
                    };
                    at = words.size() * sizeof(u32);
                    words.push_back(0x2a0503ebu); // mov w11,Webp
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                       .parameter_id = P_BASE, .initial_bits = 5});
                    push();
                    at = words.size() * sizeof(u32);
                    words.push_back(0x2a0403feu); // mov w30,Wesp
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                       .parameter_id = P_STACK, .initial_bits = 4});
                    at = words.size() * sizeof(u32);
                    words.push_back(0x33007dbeu); // bfm w30,w13,#0,#31|#15
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = at, .parameter_id = P_SS_WIDTH,
                                       .initial_bits = 31});
                    if (level) {
                        for (u32 n = 1; n < level; ++n) {
                            at = words.size() * sizeof(u32);
                            words.push_back(0x510000a9u | ((n * width) << 10)); // sub w9,Webp,#nw
                            patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                               .offset = at, .parameter_id = P_BASE,
                                               .initial_bits = 5});
                            stack_address(words, patches, false, width);
                            const size_t load = words.size() * sizeof(u32);
                            words.push_back(o32 ? 0xb940014bu : 0x7940014bu);
                            recovery.push_back({.offset = load, .first_visible_mutation = load,
                                .access_size = static_cast<u8>(width),
                                .access = native_ci::fault_access::load,
                                .memory = {.base = {10}}});
                            push();
                        }
                        words.push_back(0x2a1e03ebu); // mov w11,w30
                        push();
                    }
                    append_scalar_immediate(words, patches, 10, 32);
                    words.push_back(0x4b0a01a9u); // sub w9,w13,w10
                    append_scalar_write(words, patches, 30, P_DESTINATION, 5, o32 ? 32 : 16,
                                        false);
                    stack_commit(words, patches);
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    if (!define_memory(enter[o32][level], words, patches, recovery,
                                       native_ci::fault_order::progressive)) return;
                    continue;
                }
                size_t at = words.size() * sizeof(u32);
                words.push_back(0x2a0403e9u); // mov w9,Wesp
                patches.push_back({.kind = native_ci::patch_kind::a64_rm, .offset = at,
                                   .parameter_id = P_STACK, .initial_bits = 4});
                at = words.size() * sizeof(u32);
                words.push_back(0xf940027eu); // ldr x30,[x19,#write]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                   .parameter_id = P_WRITE_WINDOW, .scale_log2 = 3});
                const auto push = [&](bool from_base) {
                    words.push_back(0x51000129u | (width << 10)); // sub w9,w9,#w
                    words.push_back(0x8b2943cau); // add x10,x30,w9,uxtw
                    if (from_base) {
                        const size_t mov = words.size() * sizeof(u32);
                        words.push_back(0x2a0503ebu); // mov w11,Webp
                        patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                           .offset = mov, .parameter_id = P_BASE,
                                           .initial_bits = 5});
                    }
                    const size_t store = words.size() * sizeof(u32);
                    words.push_back(o32 ? 0xb900014bu : 0x7900014bu);
                    recovery.push_back({.offset = store, .first_visible_mutation = store,
                        .access_size = static_cast<u8>(width),
                        .access = native_ci::fault_access::store,
                        .memory = {.base = {10}, .value_register = {11}}});
                };
                push(true); // EBP
                if (level) {
                    for (u32 n = 1; n < level; ++n) {
                        const size_t source = words.size() * sizeof(u32);
                        words.push_back(0x2a0503ebu); // mov w11,Webp
                        patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                           .offset = source, .parameter_id = P_BASE,
                                           .initial_bits = 5});
                        words.push_back(0x5280000au | (((n * width) & 0xffffu) << 5));
                        words.push_back(0x4b0a016bu); // sub w11,w11,w10
                        const size_t window = words.size() * sizeof(u32);
                        words.push_back(0xf940026au); // ldr x10,[x19,#read]
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = window, .parameter_id = P_READ_WINDOW,
                                           .scale_log2 = 3});
                        words.push_back(0x8b2b414au); // add x10,x10,w11,uxtw
                        const size_t load = words.size() * sizeof(u32);
                        words.push_back(o32 ? 0xb940014bu : 0x7940014bu);
                        recovery.push_back({.offset = load, .first_visible_mutation = load,
                            .access_size = static_cast<u8>(width),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}});
                        push(false);
                    }
                    const size_t frame = words.size() * sizeof(u32);
                    words.push_back(0x51000080u | (width << 10) | (11)); // sub w11,Wesp,#w
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn, .offset = frame,
                                       .parameter_id = P_STACK, .initial_bits = 4});
                    push(false);
                }
                append_scalar_immediate(words, patches, 10, 32);
                words.push_back(0x4b0a0129u); // sub w9,w9,w10
                // EBP = entry ESP - width.
                const size_t frame = words.size() * sizeof(u32);
                words.push_back(0x51000080u | (width << 10) | 11);
                patches.push_back({.kind = native_ci::patch_kind::a64_rn, .offset = frame,
                                   .parameter_id = P_STACK, .initial_bits = 4});
                append_scalar_write(words, patches, 11, P_DESTINATION, 5, o32 ? 32 : 16, false);
                stack_commit(words, patches);
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                if (!enter[o32][level].define_aarch64(words, patches, recovery, error,
                                                      native_ci::fault_order::progressive))
                    return;
            }
