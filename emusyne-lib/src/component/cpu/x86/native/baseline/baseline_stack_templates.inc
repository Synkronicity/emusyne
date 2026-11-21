            const auto stack_seal = [&](native_ci::instruction_template &body,
                std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                const std::vector<native_ci::recovery_site> &recovery,
                const outlined_code &cold = {}) {
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                return define_outlined(body, words, patches, recovery, cold);
            };

            // The stack offset becomes SP for a 16-bit SS, then SS's limit check, #SS, and base
            // give the linear address.
            const auto stack_address = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, bool write, u32 bytes) {
                u32 offset = 9;
                if (segmented) {
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = P_SS_WIDTH, .initial_bits = 31});
                    words.push_back(0x53007d29u); // ubfm w9,w9,#0,#31|#15
                    append_segment_check(words, patches, 16, 16, bytes, 0, SEGMENT_STACK, write);
                    offset = 16;
                }
                const size_t window = words.size() * sizeof(u32);
                words.push_back(0xf940026au);
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = window,
                                   .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                   .scale_log2 = 3});
                words.push_back(0x8b20414au | (offset << 16)); // add x10,x10,wOffset,uxtw
            };

            const auto stack_pointer = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, bool push, u32 bytes,
                u64 stack = P_STACK) {
                const size_t first = words.size() * sizeof(u32);
                words.push_back(push ? 0x51000089u | (bytes << 10)
                                     : 0x2a0403e9u);
                patches.push_back({.kind = push ? native_ci::patch_kind::a64_rn
                                                 : native_ci::patch_kind::a64_rm,
                                   .offset = first, .parameter_id = stack,
                                   .initial_bits = 4});
                stack_address(words, patches, push, bytes);
            };

            // The stack register: all of it with SS32, SP alone with a 16-bit SS.
            const auto stack_commit = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, u64 stack = P_STACK) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back(segmented ? 0x33007d24u // bfm Wstack,w9,#0,#31|#15
                                          : 0x2a0903e4u); // mov Wstack,w9
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = at, .parameter_id = stack,
                                   .initial_bits = 4});
                if (segmented)
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = at, .parameter_id = P_SS_WIDTH,
                                       .initial_bits = 31});
            };

            const auto stack_source = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, u32 bits, u32 target) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back(bits == 16
                    ? a64_ubfx_w(target, 0, 0, 16)
                    : a64_rr(0x2a000000u, target, 31, 0));
                patches.push_back({.kind = bits == 16
                        ? native_ci::patch_kind::a64_rn
                        : native_ci::patch_kind::a64_rm,
                    .offset = at, .parameter_id = P_SOURCE});
            };

            const auto stack_immediate = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, u64 parameter, u32 target) {
                const size_t at = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd2800000u | target, 0xf2a00000u | target,
                    0xf2c00000u | target, 0xf2e00000u | target});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                                   .offset = at, .parameter_id = parameter,
                                   .reg = static_cast<u8>(target)});
            };

            const auto stack_pc = [&](std::vector<u32> &words,
                std::vector<native_ci::patch> &patches, u32 source) {
                words.push_back(a64_rr(0x2a000000u, 20, 31, source));
            };

            const auto return_address_value = [&]() -> native_ci::memory_access {
                if (segmented) return {.base = {10}, .value_register = {11}};
                return {.base = {10}, .constant = {0, P_FALLTHROUGH}, .constant_value = true};
            };

            // 32-bit PUSH/POP, LEAVE and near CALL/RET.
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_pointer(words, patches, true, 4);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0xb9000140u); // str Wsource,[x10]
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = store, .parameter_id = P_SOURCE});
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 4, .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .value_register = {0, P_SOURCE}}}};
                if (!stack_seal(push32_reg, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_immediate(words, patches, P_IMMEDIATE, 11);
                stack_pointer(words, patches, true, 4);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0xb900014bu); // str w11,[x10]
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 4, .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .constant = {0, P_IMMEDIATE},
                               .constant_value = true}}};
                if (!stack_seal(push32_imm, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_pointer(words, patches, false, 4);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0xb940014bu); // ldr w11,[x10]
                const size_t next = words.size() * sizeof(u32);
                words.push_back(0x11001089u); // add w9,Wstack,#4
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = next, .parameter_id = P_STACK,
                                   .initial_bits = 4});
                const size_t commit = words.size() * sizeof(u32);
                stack_commit(words, patches);
                const size_t destination = words.size() * sizeof(u32);
                words.push_back(0x2a0b03e0u); // mov Wdestination,w11; POP ESP wins
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = destination, .parameter_id = P_DESTINATION});
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit,
                    .access_size = 4, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(pop32_reg, words, patches, recovery)) return;
            }
            {
                // LEAVE: the pop reads [EBP], SS:BP with a 16-bit SS; ESP = EBP + 4.
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const size_t frame = words.size() * sizeof(u32);
                words.push_back(0x2a0503e9u); // mov w9,Wbp
                patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                   .offset = frame, .parameter_id = P_BASE,
                                   .initial_bits = 5});
                stack_address(words, patches, false, 4);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0xb940014bu); // ldr w11,[x10]
                const size_t next = words.size() * sizeof(u32);
                words.push_back(0x110010a9u); // add w9,Wbp,#4
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = next, .parameter_id = P_BASE,
                                   .initial_bits = 5});
                const size_t commit = words.size() * sizeof(u32);
                stack_commit(words, patches);
                const size_t bp = words.size() * sizeof(u32);
                words.push_back(0x2a0b03e5u); // mov Wbp,w11
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = bp, .parameter_id = P_BASE,
                                   .initial_bits = 5});
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit,
                    .access_size = 4, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(leave32, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                if (segmented) { // the target first: #GP beyond CS's limit precedes the push
                    size_t arm = SIZE_MAX;
                    stack_immediate(words, patches, P_BRANCH_TARGET, 30);
                    relative_target(words, patches, 30, true);
                    append_target_check(words, patches, cold, 30, arm);
                }
                stack_immediate(words, patches, P_FALLTHROUGH, 11);
                if (segmented) relative_target(words, patches, 11, false);
                stack_pointer(words, patches, true, 4);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0xb900014bu); // str return-address,[x10]
                stack_commit(words, patches);
                if (segmented) {
                    stack_pc(words, patches, 30);
                } else {
                    stack_immediate(words, patches, P_BRANCH_TARGET, 9);
                    stack_pc(words, patches, 9);
                }
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 4, .access = native_ci::fault_access::store,
                    .memory = return_address_value()}};
                if (!stack_seal(call32_rel, words, patches, recovery, cold)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                size_t arm = SIZE_MAX;
                stack_pointer(words, patches, false, 4);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0xb940014bu); // ldr w11,[x10]
                if (segmented) append_target_check(words, patches, cold, 11, arm);
                stack_immediate(words, patches, P_IMMEDIATE, 10); // 4 + imm16
                const size_t next = words.size() * sizeof(u32);
                words.push_back(0x0b0a0089u); // add w9,Wstack,w10
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = next, .parameter_id = P_STACK,
                                   .initial_bits = 4});
                const size_t commit = words.size() * sizeof(u32);
                stack_commit(words, patches);
                stack_pc(words, patches, 11);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit,
                    .access_size = 4, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(ret32, words, patches, recovery, cold)) return;
            }

            // 16-bit operand forms.
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_source(words, patches, 16, 11);
                stack_pointer(words, patches, true, 2);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0x7900014bu);
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 2, .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .value_register = {11}}}};
                if (!stack_seal(push16_reg, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_immediate(words, patches, P_IMMEDIATE, 11);
                stack_pointer(words, patches, true, 2);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0x7900014bu);
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 2, .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .value_register = {11}}}};
                if (!stack_seal(push16_imm, words, patches, recovery)) return;
            }
            for (u32 width = 0; width < 2; ++width) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const size_t selector = words.size() * sizeof(u32);
                words.push_back(0x7940026bu); // ldrh w11,[x19,#selector]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = selector,
                                   .parameter_id = P_SEGMENT_SELECTOR,
                                   .scale_log2 = 1});
                stack_pointer(words, patches, true, width ? 4 : 2);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(width ? 0xb900014bu : 0x7900014bu);
                stack_commit(words, patches);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = static_cast<u8>(width ? 4 : 2),
                    .access = native_ci::fault_access::store,
                    .memory = {.base = {10}, .value_register = {11}}}};
                if (!stack_seal(push_segment[width], words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_pointer(words, patches, false, 2);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0x7940014bu);
                const size_t commit = words.size() * sizeof(u32);
                words.push_back(0x11000889u); // add w9,Wstack,#2
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = commit, .parameter_id = P_STACK,
                                   .initial_bits = 4});
                stack_commit(words, patches);
                const size_t destination = words.size() * sizeof(u32);
                words.push_back(0x33003d60u); // bfi Wdestination,w11,#0,#16
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = destination,
                                   .parameter_id = P_DESTINATION});
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit + 4,
                    .access_size = 2, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(pop16_reg, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                stack_source(words, patches, 32, 9); // EBP, not ESP
                stack_address(words, patches, false, 2);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0x7940014bu);
                const size_t commit = words.size() * sizeof(u32);
                words.push_back(0x11000929u); // add w9,w9,#2
                stack_commit(words, patches, P_DESTINATION);
                const size_t bp = words.size() * sizeof(u32);
                words.push_back(0x33003d65u); // bfi Wbp,w11,#0,#16
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                   .offset = bp, .parameter_id = P_BASE,
                                   .initial_bits = 5});
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit + 4,
                    .access_size = 2, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(leave16, words, patches, recovery)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                if (segmented) { // the target first: #GP beyond CS's limit precedes the push
                    size_t arm = SIZE_MAX;
                    stack_immediate(words, patches, P_BRANCH_TARGET, 30);
                    relative_target(words, patches, 30, true);
                    append_target_check(words, patches, cold, 30, arm);
                }
                stack_immediate(words, patches, P_FALLTHROUGH, 11);
                if (segmented) relative_target(words, patches, 11, false);
                stack_pointer(words, patches, true, 2);
                const size_t store = words.size() * sizeof(u32);
                words.push_back(0x7900014bu);
                stack_commit(words, patches);
                if (segmented) {
                    stack_pc(words, patches, 30);
                } else {
                    stack_immediate(words, patches, P_BRANCH_TARGET, 9);
                    stack_pc(words, patches, 9);
                }
                const std::vector recovery{native_ci::recovery_site{
                    .offset = store, .first_visible_mutation = store,
                    .access_size = 2, .access = native_ci::fault_access::store,
                    .memory = return_address_value()}};
                if (!stack_seal(call16_rel, words, patches, recovery, cold)) return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                size_t arm = SIZE_MAX;
                stack_pointer(words, patches, false, 2);
                const size_t load = words.size() * sizeof(u32);
                words.push_back(0x7940014bu);
                if (segmented) append_target_check(words, patches, cold, 11, arm);
                stack_immediate(words, patches, P_IMMEDIATE, 30); // 2 + imm16
                const size_t commit = words.size() * sizeof(u32);
                words.push_back(a64_rr(0x0b000000u, 9, 9, 30));
                stack_commit(words, patches);
                stack_pc(words, patches, 11);
                const std::vector recovery{native_ci::recovery_site{
                    .offset = load, .first_visible_mutation = commit + 4,
                    .access_size = 2, .access = native_ci::fault_access::load,
                    .memory = {.base = {10}}}};
                if (!stack_seal(ret16, words, patches, recovery, cold)) return;
            }

            // FF /6,/7 and 8F /0 memory forms keep both memory accesses in a
            // single copied cell. A second-page fault sees unmodified ESP.
            for (u32 width = 0; width < 2; ++width)
                for (u32 direct = 0; direct < 2; ++direct)
                    for (u32 address16 = 0; address16 < 2; ++address16)
                        for (u32 has_base = 0; has_base < 2; ++has_base)
                            for (u32 has_index = 0; has_index < 2; ++has_index)
                                for (u32 scale = 0; scale < 4; ++scale) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    append_scalar_address(words, patches, direct, false,
                        address16, has_base, has_index, scale, 31, width ? 4 : 2);
                    const size_t source = words.size() * sizeof(u32);
                    words.push_back(width ? 0xb940014bu : 0x7940014bu);
                    stack_pointer(words, patches, true, width ? 4 : 2);
                    const size_t store = words.size() * sizeof(u32);
                    words.push_back(width ? 0xb900014bu : 0x7900014bu);
                    stack_commit(words, patches);
                    const std::vector recovery{
                        native_ci::recovery_site{
                            .offset = source, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}},
                        native_ci::recovery_site{
                            .offset = store, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::store,
                            .memory = {.base = {10}, .value_register = {11}}}};
                    if (!stack_seal(push_rm_mem[width][direct][address16]
                                       [has_base][has_index][scale],
                                    words, patches, recovery)) return;
                }

            for (u32 width = 0; width < 2; ++width)
                for (u32 address16 = 0; address16 < 2; ++address16)
                    for (u32 has_base = 0; has_base < 2; ++has_base)
                        for (u32 has_index = 0; has_index < 2; ++has_index)
                            for (u32 scale = 0; scale < 4; ++scale) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    stack_pointer(words, patches, false, width ? 4 : 2);
                    const size_t source = words.size() * sizeof(u32);
                    words.push_back(width ? 0xb940014bu : 0x7940014bu);
                    append_scalar_address(words, patches, false, true,
                        address16, has_base, has_index, scale, 31, width ? 4 : 2);
                    const size_t store = words.size() * sizeof(u32);
                    words.push_back(width ? 0xb900014bu : 0x7900014bu);
                    const size_t increment = words.size() * sizeof(u32);
                    words.push_back(width ? 0x11001089u : 0x11000889u);
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                       .offset = increment, .parameter_id = P_STACK,
                                       .initial_bits = 4});
                    stack_commit(words, patches);
                    const std::vector recovery{
                        native_ci::recovery_site{
                            .offset = source, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}},
                        native_ci::recovery_site{
                            .offset = store, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::store,
                            .memory = {.base = {10}, .value_register = {11}}}};
                    if (!stack_seal(pop_rm_mem[width][address16]
                                      [has_base][has_index][scale],
                                    words, patches, recovery)) return;
                }

            // Near indirect target capture precedes CALL's stack write, so
            // FF /2 ESP targets the entry ESP as on x86.
            for (u32 call = 0; call < 2; ++call)
                for (u32 width = 0; width < 2; ++width) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    outlined_code cold;
                    size_t arm = SIZE_MAX;
                    stack_source(words, patches, width ? 32 : 16, 30);
                    if (segmented) append_target_check(words, patches, cold, 30, arm);
                    std::vector<native_ci::recovery_site> recovery;
                    if (call) {
                        stack_immediate(words, patches, P_FALLTHROUGH, 11);
                        if (segmented) relative_target(words, patches, 11, false);
                        stack_pointer(words, patches, true, width ? 4 : 2);
                        const size_t store = words.size() * sizeof(u32);
                        words.push_back(width ? 0xb900014bu : 0x7900014bu);
                        stack_commit(words, patches);
                        recovery.push_back({
                            .offset = store, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::store,
                            .memory = return_address_value()});
                    }
                    stack_pc(words, patches, 30);
                    if (!stack_seal(near_indirect_reg[call][width],
                                    words, patches, recovery, cold)) return;
                }

            for (u32 call = 0; call < 2; ++call)
                for (u32 width = 0; width < 2; ++width)
                    for (u32 direct = 0; direct < 2; ++direct)
                        for (u32 address16 = 0; address16 < 2; ++address16)
                            for (u32 has_base = 0; has_base < 2; ++has_base)
                                for (u32 has_index = 0; has_index < 2; ++has_index)
                                    for (u32 scale = 0; scale < 4; ++scale) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    outlined_code cold;
                    size_t arm = SIZE_MAX;
                    append_scalar_address(words, patches, direct, false,
                        address16, has_base, has_index, scale, 31, width ? 4 : 2);
                    const size_t source = words.size() * sizeof(u32);
                    words.push_back(width ? 0xb940015eu : 0x7940015eu);
                    if (segmented) append_target_check(words, patches, cold, 30, arm);
                    std::vector<native_ci::recovery_site> recovery;
                    if (call) {
                        stack_immediate(words, patches, P_FALLTHROUGH, 11);
                        if (segmented) relative_target(words, patches, 11, false);
                        stack_pointer(words, patches, true, width ? 4 : 2);
                        const size_t store = words.size() * sizeof(u32);
                        words.push_back(width ? 0xb900014bu : 0x7900014bu);
                        stack_commit(words, patches);
                        recovery.push_back({
                            .offset = source, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}});
                        recovery.push_back({
                            .offset = store, .first_visible_mutation = store,
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::store,
                            .memory = return_address_value()});
                    } else {
                        recovery.push_back({
                            .offset = source, .first_visible_mutation =
                                words.size() * sizeof(u32),
                            .access_size = static_cast<u8>(width ? 4 : 2),
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}});
                    }
                    stack_pc(words, patches, 30);
                    if (!stack_seal(near_indirect_mem[call][width][direct]
                                      [address16][has_base][has_index][scale],
                                    words, patches, recovery, cold)) return;
                }
