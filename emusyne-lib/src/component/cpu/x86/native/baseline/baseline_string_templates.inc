            for (u32 direct = 0; direct < 2; ++direct) {
                for (u32 address16 = 0; address16 < 2; ++address16) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    append_scalar_parameter(words, patches, 11, P_DESTINATION,
                                            0, 8, false);
                    append_scalar_address(words, patches, direct, false,
                                          address16, true, false, 0, 11, 1);
                    const size_t load = words.size() * sizeof(u32);
                    words.push_back(scalar_load[0]);
                    const size_t mutation = words.size() * sizeof(u32);
                    append_scalar_write(words, patches, 11, P_DESTINATION,
                                        0, 8, false);
                    const size_t tail = words.size() * sizeof(u32);
                    words.push_back(0xd61f0000u | (ret << 5));
                    patches.push_back({.kind = native_ci::patch_kind::terminal,
                                       .offset = tail, .reg = ret});
                    const std::array recovery{
                        native_ci::recovery_site{
                            .offset = load,
                            .first_visible_mutation = mutation,
                            .access_size = 1,
                            .access = native_ci::fault_access::load,
                            .memory = {.base = {10}}}};
                    if (!define_memory(
                            xlat[direct][address16],
                            words, patches, recovery)) return;
                }
            }

            // One element: the source access, then the destination access, then ESI/EDI
            // advance by the DF-signed element size; CMPS/SCAS form the CMP flags. REP forms
            // loop on ECX, CX with a16: a fault restarts that element with every earlier
            // one retired.
            for (u32 op = 0; op < 5; ++op)
            for (u32 width = 0; width < 3; ++width)
            for (u32 repeat = 0; repeat < 3; ++repeat)
            for (u32 address16 = 0; address16 < 2; ++address16)
            for (u32 direct = 0; direct < 2; ++direct) {
                enum { MOVS, CMPS, STOS, LODS, SCAS };
                const bool compare = op == CMPS || op == SCAS;
                if (repeat == 2 && !compare) continue; // F2 repeats like F3 elsewhere
                const bool uses_source = op == MOVS || op == CMPS || op == LODS;
                const bool uses_dest = op != LODS;
                const u32 bits = 8u << width, esz = bits / 8;
                constexpr u32 COUNT = 1, SOURCE = 2, DEST = 3;
                const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
                std::vector<u32> w;
                std::vector<native_ci::patch> p;
                std::vector<native_ci::recovery_site> recovery;
                outlined_code cold;
                const auto at = [&] { return w.size() * sizeof(u32); };
                const auto field = [&](native_ci::patch_kind kind, u64 parameter, u32 initial) {
                    p.push_back({.kind = kind, .offset = at() - sizeof(u32),
                                 .parameter_id = parameter, .initial_bits = initial});
                };
                const auto constant = [&](std::vector<u32> &words,
                                          std::vector<native_ci::patch> &patches,
                                          u32 reg, u64 parameter) {
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                    words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                };
                const auto branch = [](u32 word, size_t from, size_t to) {
                    const u32 delta = static_cast<u32>(static_cast<i64>(to) -
                                                       static_cast<i64>(from));
                    if ((word & 0x7e000000u) == 0x36000000u) // TBZ/TBNZ
                        return word | ((delta & 0x3fffu) << 5);
                    return word | ((delta & 0x7ffffu) << 5); // B.cond, CBZ/CBNZ
                };
                const auto address = [&](u64 index, u32 initial, bool write) {
                    if (segmented) {
                        // The index is the offset: checked against the source segment or
                        // ES and moved by its base, per element.
                        w.push_back(address16 ? a64_ubfx_w(9, initial, 0, 16)
                                              : a64_rr(0x2a000000u, 9, 31, initial));
                        field(address16 ? native_ci::patch_kind::a64_rn
                                        : native_ci::patch_kind::a64_rm, index, initial);
                        append_segment_check(w, p, 30, 9, esz, 0, index == P_STR_DEST
                                             ? SEGMENT_DESTINATION : SEGMENT_OPERAND, write);
                        if (direct && !write) {
                            w.push_back(0x2a0903eau); // mov w10,w9
                            return;
                        }
                        w.push_back(0xf940026au); // ldr x10,[x19,#window]
                        p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                     .offset = at() - sizeof(u32),
                                     .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                     .scale_log2 = 3});
                        w.push_back(0x8b29414au); // add x10,x10,w9,uxtw
                        return;
                    }
                    if (direct && !write) {
                        w.push_back(address16 ? a64_ubfx_w(10, initial, 0, 16)
                                              : a64_rr(0x2a000000u, 10, 31, initial));
                        field(address16 ? native_ci::patch_kind::a64_rn
                                        : native_ci::patch_kind::a64_rm, index, initial);
                        return;
                    }
                    w.push_back(0xf940026au); // ldr x10,[x19,#window]
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32),
                                 .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                 .scale_log2 = 3});
                    if (address16) {
                        w.push_back(a64_ubfx_w(9, initial, 0, 16)); // uxth w9,wIndex
                        field(native_ci::patch_kind::a64_rn, index, initial);
                        w.push_back(0x8b29414au); // add x10,x10,w9,uxtw
                    } else {
                        w.push_back(0x8b20414au | (initial << 16)); // add x10,x10,wIndex,uxtw
                        field(native_ci::patch_kind::a64_rm, index, initial);
                    }
                };
                const u8 cycles = repeat ? 13 : UINT8_MAX;
                const auto load = [&](u32 destination) {
                    recovery.push_back({.offset = at(), .access_size = static_cast<u8>(esz),
                                        .access = native_ci::fault_access::load,
                                        .memory = {.base = {10}}, .cycle_register = cycles});
                    w.push_back((width == 0 ? 0x39400140u : width == 1 ? 0x79400140u
                                                                      : 0xb9400140u) |
                                destination); // ldr(b|h) wD,[x10]
                };
                const auto store = [&](u32 value, u64 parameter) {
                    recovery.push_back({.offset = at(), .access_size = static_cast<u8>(esz),
                                        .access = native_ci::fault_access::store,
                                        .memory = {.base = {10},
                                                   .value_register = {value, parameter}},
                                        .cycle_register = cycles});
                    w.push_back((width == 0 ? 0x39000140u : width == 1 ? 0x79000140u
                                                                      : 0xb9000140u) |
                                value); // str(b|h) wV,[x10]
                    if (parameter != native_ci::no_parameter)
                        field(native_ci::patch_kind::a64_rd, parameter, value);
                };
                // within SI/DI for a16.
                const auto advance = [&](u64 index, u32 initial) {
                    if (!address16) {
                        w.push_back(0x0b100000u | (initial << 5) | initial);
                        field(native_ci::patch_kind::a64_rd, index, initial);
                        field(native_ci::patch_kind::a64_rn, index, initial);
                        return;
                    }
                    w.push_back(0x0b100009u | (initial << 5)); // add w9,wIndex,w16
                    field(native_ci::patch_kind::a64_rn, index, initial);
                    w.push_back(0x33003d20u | initial); // bfxil wIndex,w9,#0,#16
                    field(native_ci::patch_kind::a64_rd, index, initial);
                };
                const auto test_count = [&](std::vector<u32> &words,
                                            std::vector<native_ci::patch> &patches) {
                    const size_t offset = words.size() * sizeof(u32);
                    if (address16) {
                        words.push_back(0x72003c1fu | (COUNT << 5)); // tst wCount,#0xffff
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                    } else {
                        words.push_back(0x6a00001fu | (COUNT << 16) | (COUNT << 5)); // tst
                        patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                        patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                           .offset = offset, .parameter_id = P_STR_COUNT,
                                           .initial_bits = COUNT});
                    }
                };

                size_t zero_branch{}, loop{};
                if (repeat) {
                    test_count(w, p);
                    zero_branch = w.size();
                    w.push_back(0x54000000u); // b.eq done
                }
                w.push_back(0x39400269u); // ldrb w9,[x19,#DF]
                p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                             .offset = at() - sizeof(u32), .parameter_id = P_DF});
                w.push_back(0x52800010u | (esz << 5)); // mov w16,#esz
                w.push_back(0x4b090210u | ((static_cast<u32>(std::countr_zero(esz)) + 1) << 10));
                if (repeat) { // sub w16,w16,w9,lsl
                    constant(w, p, 9, P_REP_START);
                    w.push_back(0x8b09000du | (budget << 5)); // add x13,R,x9
                    loop = w.size();
                }

                switch (op) {
                    case MOVS:
                        address(P_STR_SOURCE, SOURCE, false);
                        load(11);
                        address(P_STR_DEST, DEST, true);
                        store(11, native_ci::no_parameter);
                        break;
                    case CMPS:
                        address(P_STR_SOURCE, SOURCE, false);
                        load(11);
                        address(P_STR_DEST, DEST, false);
                        load(10);
                        w.push_back(a64_rr(0x2a000000u, 9, 31, 11)); // mov w9,w11
                        break;
                    case STOS:
                        address(P_STR_DEST, DEST, true);
                        store(0, P_ACCUMULATOR);
                        break;
                    case LODS:
                        address(P_STR_SOURCE, SOURCE, false);
                        load(11);
                        break;
                    case SCAS:
                        address(P_STR_DEST, DEST, false);
                        load(10);
                        append_scalar_parameter(w, p, 9, P_ACCUMULATOR, 0, bits, false);
                        break;
                }
                const size_t mutation = at();
                for (auto &site : recovery)
                    site.first_visible_mutation =
                        site.access == native_ci::fault_access::store ? site.offset
                        : op == MOVS                                  ? recovery.back().offset : mutation;
                if (compare) {
                    append_scalar_flags(w, 7, bits, true);
                } else if (op == LODS) {
                    append_scalar_write(w, p, 11, P_ACCUMULATOR, 0, bits, false);
                }
                if (uses_source) advance(P_STR_SOURCE, SOURCE);
                if (uses_dest) advance(P_STR_DEST, DEST);

                if (repeat) {
                    if (!address16) {
                        w.push_back(0x51000400u | (COUNT << 5) | COUNT); // sub wC,wC,#1
                        field(native_ci::patch_kind::a64_rd, P_STR_COUNT, COUNT);
                        field(native_ci::patch_kind::a64_rn, P_STR_COUNT, COUNT);
                    } else {
                        w.push_back(0x51000409u | (COUNT << 5)); // sub w9,wC,#1
                        field(native_ci::patch_kind::a64_rn, P_STR_COUNT, COUNT);
                        w.push_back(0x33003d20u | COUNT); // bfxil wC,w9,#0,#16
                        field(native_ci::patch_kind::a64_rd, P_STR_COUNT, COUNT);
                    }
                    w.push_back(0x910001adu); // add x13,x13,#M
                    p.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                 .offset = at() - sizeof(u32), .parameter_id = P_REP_ITER});
                    size_t stop{};
                    if (compare) { // REPE ends on ZF=0, REPNE on ZF=1
                        stop = w.size();
                        w.push_back(repeat == 1 ? 0x36f00006u : 0x37f00006u); // tb(n)z w6,#30
                    }
                    const size_t yield = cold.words.size();
                    constant(cold.words, cold.patches, 9, P_REP_NEXT);
                    constant(cold.words, cold.patches, 10, P_REP_REWIND);
                    test_count(cold.words, cold.patches);
                    cold.words.push_back(0x1a891149u); // csel w9,w10,w9,ne
                    size_t yield_advance{};
                    if (compare) {
                        cold.words.push_back(0x14000000u | 5u); // b join
                        yield_advance = cold.words.size();
                        constant(cold.words, cold.patches, 9, P_REP_NEXT);
                    }
                    cold.patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                            .offset = cold.words.size() * sizeof(u32),
                                            .parameter_id = P_EIP_BASE, .initial_bits = 20});
                    cold.words.push_back(0x0b090294u); // add w20,wBase,w9
                    cold.words.push_back(0xaa0d03e0u | budget); // mov R,x13
                    append_boundary_cycles(cold.words, cold.patches);
                    cold.words.push_back(0x52800029u); // mov w9,#1
                    constant(cold.words, cold.patches, 10, P_VIRTUAL_END);
                    cold.words.insert(cold.words.end(), {0x8b0a026au, 0x39000149u});
                    cold.patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                            .offset = cold.words.size() * sizeof(u32),
                                            .parameter_id = P_FORCED_BOUNDARY,
                                            .scale_log2 = 3});
                    cold.words.push_back(0xf9400260u | ret); // ldr xRET,[x19,#forced]
                    cold.words.insert(cold.words.end(), {0xd2800017u, // mov x23,#0
                                                         0xd61f0000u | (ret << 5)});

                    const auto rep_checkpoint = [&] {
                        p.push_back({.kind = native_ci::patch_kind::a64_word, .offset = at(),
                                     .parameter_id = P_REP_CHECKPOINT,
                                     .initial_bits = 0xd503201fu});
                        w.push_back(0xd503201fu); // nop | stur xzr,[x19,#-16]
                    };
                    rep_checkpoint();
                    cold.enter(w.size(), yield);
                    w.push_back(0xb6f8000du); // tbz x13,#63,yield
                    test_count(w, p);
                    w.push_back(branch(0x54000001u, w.size(), loop)); // b.ne loop
                    if (compare) {
                        w[stop] = branch(w[stop], stop, w.size());
                        rep_checkpoint();
                        cold.enter(w.size(), yield_advance);
                        w.push_back(0xb6f8000du); // tbz x13,#63,yield
                    }
                    constant(w, p, 9, P_REP_BASE);
                    w.push_back(0xcb0901a0u | budget); // sub R,x13,x9
                    w[zero_branch] = branch(w[zero_branch], zero_branch, w.size());
                }
                const size_t tail = at();
                w.push_back(0xd61f0000u | (ret << 5));
                p.push_back({.kind = native_ci::patch_kind::terminal, .offset = tail, .reg = ret});
                segment_rep = repeat != 0;
                const bool defined = define_outlined(
                    string_op[op][width][repeat][address16][direct], w, p, recovery, cold,
                    repeat ? native_ci::fault_order::progressive
                           : native_ci::fault_order::atomic_instruction);
                segment_rep = false;
                if (!defined) return;
            }
