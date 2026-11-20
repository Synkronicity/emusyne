
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if defined(__aarch64__)
template<variants V>
bool core<V>::native_test_reconstruction_marker_clones() {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return false;
    else {
    using J = x86_native_jit<V>;
    static_assert(sizeof(typename J::fault_marker) == 24);
    auto st = std::make_unique<typename J::state>();
    st->fault_site_meta = true;
    typename J::native_block nb;
    std::array<u8, 64> code{};
    nb.machine_code = code.data();
    nb.machine_code_len = code.size();
    nb.fault_sites.resize(3);
    nb.fault_sites[2].kind = J::FSK_HELPER_RETURN;
    typename J::machine_marker_sink sink{&nb};
    MIR_context_t mc = MIR_init2(nullptr, native_code::allocator());
    const auto emit = [&](u32 id, u64 value, size_t offset) {
        MIR_op_t ops[] = {MIR_new_uint_op(mc, MIR_USE_CODE_MARKER),
                         MIR_new_uint_op(mc, id), MIR_new_uint_op(mc, value)};
        MIR_insn_t marker = MIR_new_insn_arr(mc, MIR_USE, 3, ops);
        J::note_machine_marker(&sink, id, offset, MIR_NON_VAR, marker);
        _MIR_free_insn(mc, marker);
        if (offset) J::note_machine_marker(&sink, id, offset, 11, nullptr);
    };
    emit(0, 256, 4);
    emit(1, 777, 8);
    emit(0, 246, 12);
    J::note_machine_marker(&sink, 0, 16, 13, nullptr);
    emit(0, 999, 0);
    const auto value_at = [&](const std::array<u8, 64> &bytes, size_t offset) -> u64 {
        const auto hit = J::find_fault_marker(
            st.get(), reinterpret_cast<uintptr_t>(bytes.data()) + offset);
        if (!hit.marker || hit.marker->recipe >= hit.block->reconstruction_recipes.size())
            return UINT64_MAX;
        const auto &recipe = hit.block->reconstruction_recipes[hit.marker->recipe];
        return recipe.count == 1 && recipe.location[0].kind == J::RL_CONSTANT
            ? recipe.location[0].value : UINT64_MAX;
    };
    const auto intact = [&] {
        return value_at(code, 4) == 256 && value_at(code, 8) == 777 &&
               value_at(code, 12) == 246 && value_at(code, 16) == 246 &&
               value_at(code, 20) == UINT64_MAX;
    };
    bool ok = J::publish_fault_sites(st.get(), &nb) && intact();
    ok &= J::publish_fault_sites(st.get(), &nb) && intact();
    std::array<u8, 64> reordered_code{};
    typename J::native_block reordered;
    reordered.machine_code = reordered_code.data();
    reordered.machine_code_len = reordered_code.size();
    reordered.fault_sites.resize(3);
    reordered.reconstruction_recipes = nb.reconstruction_recipes;
    reordered.fault_markers.assign(nb.fault_markers.rbegin(), nb.fault_markers.rend());
    reordered.fault_markers.push_back(nb.fault_markers[1]);
    ok &= J::publish_fault_sites(st.get(), &reordered) &&
          reordered.fault_markers.size() == nb.fault_markers.size() &&
          value_at(reordered_code, 4) == 256 && value_at(reordered_code, 16) == 246 && intact();
    std::array<u8, 64> conflict_code{};
    typename J::native_block conflict;
    conflict.machine_code = conflict_code.data();
    conflict.machine_code_len = conflict_code.size();
    conflict.fault_sites.resize(3);
    conflict.reconstruction_recipes = nb.reconstruction_recipes;
    conflict.fault_markers = {nb.fault_markers[1], nb.fault_markers.front()};
    conflict.fault_markers.push_back(nb.fault_markers.front());
    conflict.fault_markers.back().recipe = nb.fault_sites[0].recipe;
    ok &= !J::publish_fault_sites(st.get(), &conflict) &&
          value_at(conflict_code, 4) == UINT64_MAX && intact();
    std::array<u8, 192> interleaved{};
    typename J::native_block outer[2], inner;
    const auto at4 = std::find_if(nb.fault_markers.begin(), nb.fault_markers.end(),
        [](const auto &marker) { return marker.code_offset == 4; });
    ok &= at4 != nb.fault_markers.end();
    for (auto *block : {&outer[0], &inner, &outer[1]}) {
        const size_t slot = block == &outer[0] ? 0 : block == &inner ? 1 : 2;
        block->machine_code = interleaved.data() + slot * 64;
        block->machine_code_len = 64;
        block->code_context = block == &inner ? 1 : 0;
        block->fault_sites.resize(3);
        block->reconstruction_recipes = nb.reconstruction_recipes;
        if (at4 != nb.fault_markers.end()) block->fault_markers = {*at4};
    }
    ok &= J::publish_fault_sites(st.get(), &outer[0]) &&
          J::publish_fault_sites(st.get(), &outer[1]) &&
          J::publish_fault_sites(st.get(), &inner);
    const auto owner_at = [&](size_t offset) {
        return J::find_fault_marker(
            st.get(), reinterpret_cast<uintptr_t>(interleaved.data()) + offset) .block;
    };
    ok &= owner_at(4) == &outer[0] && owner_at(64 + 4) == &inner &&
          owner_at(128 + 4) == &outer[1] && !owner_at(64 + 8) && intact();
    MIR_finish(mc);
    return ok;
    }
}

template<variants V>
bool core<V>::native_test_baseline_owner_publication() {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return false;
    else {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    using J = x86_native_jit<V>;
    MIR_context_t mc = J::create_mir_context();
    auto st = std::make_unique<typename J::state>();
    st->fault_site_meta = true;
    st->fault_flag_pin = true;
    st->fault_flag_nzcv = X86_JIT_FLAG_NZCV;
    decoded_block owner;
    owner.valid = true;
    owner.cells.resize(2);
    owner.cells[0].modeled_cycles = 1;
    owner.cells[0].length = 1;
    owner.instruction_count = 1;
    owner.physical_start = 0x12345000u;
    owner.start_linear = 0x87654000u;
    owner.mode = 0x19u;
    owner.code_hash = 0xfedcba9876543210ull;
    owner.byte_span = 1;
    typename J::native_family family;
    family.key = logical_key_of(owner);
    family.compiled_linear = owner.start_linear;
    owner.native_family = &family;
    typename J::native_block artifact;
    artifact.key = family.key;
    artifact.family = &family;
    artifact.icount = 1;
    artifact.cells = owner.cells;
    artifact.modeled_sum = 1;
    artifact.dbg_eip = owner.start_linear;

    constexpr u32 return_reg = [] {
        u32 result = 0;
        constexpr std::string_view name{X86_JIT_HR_RET};
        for (char c : name.substr(1)) result = result * 10 + static_cast<u32>(c - '0');
        return result;
    }();
    const std::array<u32, 1> words{0xd61f0000u | (return_reg << 5)};
    const std::array patches{
        native_ci::patch{.kind = native_ci::patch_kind::terminal,
                         .offset = 0, .reg = static_cast<u8>(return_reg)}};
    native_ci::instruction_template body;
    native_ci::sequence image;
    std::string error;
    bool ok = body.define_aarch64(words, patches,
                                  std::span<const native_ci::recovery_site>{}, error) &&
              image.append(body, {}, error) &&
              J::publish_baseline_image(mc, st.get(), 0, artifact, owner, image, error);
    if (ok) {
        const auto &published = *artifact.baseline_publication;
        auto *entry = published.entry(0);
        typename J::host_dispatch_prefix actual{};
        memcpy(&actual, entry - sizeof(actual), sizeof(actual));
        ok = artifact.copied_baseline && artifact.machine_code == entry &&
             artifact.async_entry == entry && artifact.machine_code_len == image.bytes().size() &&
             actual.owner == &owner && actual.ci == &core::cached_block_native_prefix_entry &&
             artifact.host_dispatch_owner_cell.owner == &owner;
        if (ok) {
            register void *target asm("x8") = entry;
            register void *continuation asm(X86_JIT_HR_RET);
            asm volatile("adr %0,1f\n\tbr x8\n1:"
                         : "=r"(continuation), "+r"(target) : : "cc", "memory");
        }
    }
    typename J::native_block mismatch;
    mismatch.key = artifact.key;
    mismatch.key.code_hash++;
    mismatch.family = &family;
    mismatch.icount = 1;
    mismatch.cells = owner.cells;
    mismatch.modeled_sum = 1;
    mismatch.dbg_eip = owner.start_linear;
    ok &= !J::publish_baseline_image(mc, st.get(), 0, mismatch, owner, image, error);

    decoded_block memory_owner;
    memory_owner.valid = true;
    memory_owner.cells.resize(3);
    memory_owner.cells[0].modeled_cycles = 3;
    memory_owner.cells[0].length = 1;
    memory_owner.cells[0].asize32 = true;
    memory_owner.cells[1].modeled_cycles = 5;
    memory_owner.cells[1].pc_offset = 1;
    memory_owner.cells[1].length = 1;
    memory_owner.cells[1].asize32 = true;
    memory_owner.instruction_count = 2;
    memory_owner.physical_start = 0x12346000u;
    memory_owner.start_linear = 0x87655000u;
    memory_owner.mode = 0x19u;
    memory_owner.code_hash = 0x0123456789abcdefull;
    memory_owner.byte_span = 2;
    typename J::native_family memory_family;
    memory_family.key = logical_key_of(memory_owner);
    memory_family.compiled_linear = memory_owner.start_linear;
    memory_owner.native_family = &memory_family;
    typename J::native_block memory_artifact;
    memory_artifact.key = memory_family.key;
    memory_artifact.family = &memory_family;
    memory_artifact.icount = 2;
    memory_artifact.cells = memory_owner.cells;
    memory_artifact.modeled_sum = 8;
    memory_artifact.dbg_eip = memory_owner.start_linear;

    constexpr u64 source_parameter = 1;
    constexpr u64 offset_parameter = 2;
    constexpr u64 destination_parameter = 3;
    constexpr u8 source_reg = J::baseline_host_register(X86_JIT_HR_SOURCE);
    constexpr u8 destination_reg = native_gpr_pin_hreg[0];
    const std::array<u32, 5> memory_words{
        0xb9400009u, 0x11000529u, 0xb9000009u, 0x11000400u,
        0xd61f0000u | (return_reg << 5)};
    const std::array memory_patches{
        native_ci::patch{.kind = native_ci::patch_kind::a64_rn, .offset = 0,
                         .parameter_id = source_parameter},
        native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12, .offset = 0,
                         .parameter_id = offset_parameter, .scale_log2 = 2},
        native_ci::patch{.kind = native_ci::patch_kind::a64_rn, .offset = 8,
                         .parameter_id = source_parameter},
        native_ci::patch{.kind = native_ci::patch_kind::a64_uimm12, .offset = 8,
                         .parameter_id = offset_parameter, .scale_log2 = 2},
        native_ci::patch{.kind = native_ci::patch_kind::a64_rd, .offset = 12,
                         .parameter_id = destination_parameter},
        native_ci::patch{.kind = native_ci::patch_kind::a64_rn, .offset = 12,
                         .parameter_id = destination_parameter},
        native_ci::patch{.kind = native_ci::patch_kind::terminal, .offset = 16,
                         .reg = static_cast<u8>(return_reg)}};
    const std::array memory_recoveries{
        native_ci::recovery_site{
            .offset = 0, .first_visible_mutation = 8, .access_size = 4,
            .access = native_ci::fault_access::load,
            .memory = {.displacement = {0, offset_parameter},
                       .base = {0, source_parameter}}},
        native_ci::recovery_site{
            .offset = 8, .first_visible_mutation = 8, .access_size = 4,
            .access = native_ci::fault_access::store,
            .memory = {.displacement = {0, offset_parameter},
                       .base = {0, source_parameter},
                       .value_register = {9}}}};
    native_ci::instruction_template memory_body;
    native_ci::sequence memory_image;
    bool memory_ok = memory_body.define_aarch64(
        memory_words, memory_patches, memory_recoveries, error);
    for (u32 n = 0; memory_ok && n < 2; ++n) {
        const std::array bindings{
            native_ci::parameter{source_parameter, source_reg},
            native_ci::parameter{offset_parameter, 4u + n * 4u},
            native_ci::parameter{destination_parameter, destination_reg}};
        memory_ok = memory_image.append(memory_body, bindings, error);
    }
    memory_ok = memory_ok && memory_image.link(0, 1, true, error) &&
        J::publish_baseline_image(mc, st.get(), 0, memory_artifact,
                                  memory_owner, memory_image, error);
    if (memory_ok) {
        memory_ok = memory_artifact.fault_sites.size() == 4 &&
                    memory_artifact.fault_markers.size() == 4 &&
                    memory_artifact.reconstruction_recipes.empty() &&
                    memory_artifact.shared_recipes == &st->copied_recipes &&
                    memory_artifact.recipe_table().size() == 1 &&
                    memory_artifact.memory_access_recipes.size() == 4;
        u64 gprs[31]{};
        gprs[source_reg] = 0x10000000u;
        gprs[9] = 0xa1b2c3d4u;
        for (size_t n = 0; memory_ok && n < memory_artifact.fault_markers.size(); ++n) {
            const auto &marker = memory_artifact.fault_markers[n];
            const uintptr_t pc = reinterpret_cast<uintptr_t>(memory_artifact.machine_code) +
                                 marker.code_offset;
            const auto hit = J::find_fault_marker(st.get(), pc);
            const auto *found = hit.marker;
            host_fault::access decoded{};
            memory_ok = found && hit.block == &memory_artifact &&
                        found->site == marker.site && found->recipe == marker.recipe &&
                        found->access == marker.access &&
                        J::decode_memory_access(
                            memory_artifact.memory_access_recipes[marker.access],
                            gprs, nullptr, decoded);
            if (memory_ok) {
                const u64 expected_address = 0x10000000u + (n < 2 ? 4u : 8u);
                const bool expected_store = (n & 1u) != 0;
                memory_ok = decoded.address == expected_address && decoded.size == 4 &&
                            decoded.store == expected_store &&
                            (!expected_store ||
                             (decoded.bytes[0] == 0xd4 && decoded.bytes[1] == 0xc3 &&
                              decoded.bytes[2] == 0xb2 && decoded.bytes[3] == 0xa1));
            }
        }
        if (memory_ok) {
            auto *saved_native_state = native_state;
            const bool saved_site_meta = native_fault_site_meta;
            const bool saved_flag_pin = native_fault_flag_pin;
            const bool saved_flag_nzcv = native_fault_flag_nzcv;
            native_state = st.get();
            native_fault_site_meta = true;
            native_fault_flag_pin = true;
            native_fault_flag_nzcv = st->fault_flag_nzcv;
            u64 test_master = 0;
            u64 *const saved_master = cached_chain_master_cycles;
            const u64 saved_deadline = cached_chain_deadline;
            const u64 saved_bias = native_clock_bias;
            cached_chain_master_cycles = &test_master;
            cached_chain_deadline = 0x2000;
            native_clock_bias = 0x40;
            gprs[native_budget_hreg] = static_cast<u64>(-i64{0x1000});
            for (u32 n = 0; n < 8; ++n)
                gprs[native_gpr_pin_hreg[n]] = 0x11110000u + n;
            if (native_fault_flag_nzcv) {
                gprs[native_fault_flag_pack_hreg[0]] = 0xa0000000u;
                gprs[native_fault_flag_pack_hreg[1]] = 0x5501u;
            } else {
                for (u32 n = 0; n < 6; ++n)
                    gprs[native_fault_flag_hreg[n]] = n & 1u;
            }
#if X86_JIT_PC_RESIDENT
            gprs[J::baseline_host_register(X86_JIT_HR_PC)] = memory_owner.start_linear;
#endif
            const uintptr_t pc = reinterpret_cast<uintptr_t>(memory_artifact.machine_code) +
                                 memory_artifact.fault_markers.front().code_offset;
            memory_ok = native_fault_site_publish(pc, gprs, nullptr) &&
                        start_regs.EIP == memory_owner.start_linear &&
                        test_master == 0x1000 && cycles == 0x1040 &&
                        native_fault_ci_owner == &memory_owner && native_fault_ci_cell == 0;
            cached_chain_master_cycles = saved_master;
            cached_chain_deadline = saved_deadline;
            native_clock_bias = saved_bias;
            u32 *const guest[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX,
                                   &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
            for (u32 n = 0; memory_ok && n < 8; ++n)
                memory_ok = *guest[n] == static_cast<u32>(0x11110000u + n);
            native_state = saved_native_state;
            native_fault_site_meta = saved_site_meta;
            native_fault_flag_pin = saved_flag_pin;
            native_fault_flag_nzcv = saved_flag_nzcv;
        }
    }
    ok &= memory_ok;
    if (!ok)
        std::fprintf(stderr,
                     "[baseline-owner-test] error=%s memory=%u sites=%zu markers=%zu "
                     "reconstruction=%zu access=%zu\n",
                     error.c_str(), memory_ok ? 1u : 0u,
                     memory_artifact.fault_sites.size(),
                     memory_artifact.fault_markers.size(),
                     memory_artifact.recipe_table().size(),
                     memory_artifact.memory_access_recipes.size());
    MIR_gen_finish(mc);
    MIR_finish(mc);
    return ok;
#else
    return true;
#endif
    }
}

template<variants V>
bool core<V>::native_test_baseline_register_templates() {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return false;
    else {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    using J = x86_native_jit<V>;
    MIR_context_t mc = J::create_mir_context();
    auto st = std::make_unique<typename J::state>();
    st->fault_site_meta = true;
    st->fault_flag_pin = true;
    st->fault_flag_nzcv = X86_JIT_FLAG_NZCV;

    decoded_block owner;
    owner.valid = true;
    owner.cells.resize(13);
    // MOV EAX,89abcdefh; MOV ECX,EAX; MOV EBX,ECX; four LEA address
    // shapes (base+index, base, index, displacement); NOP.
    owner.cells[0].opcode = 0xb8;
    owner.cells[0].osize32 = true;
    owner.cells[0].immediate_count = 1;
    owner.cells[0].immediate0 = 0x89abcdefu;
    owner.cells[0].modeled_cycles = 1;
    owner.cells[0].length = 5;
    owner.cells[1].opcode = 0x89;
    owner.cells[1].osize32 = true;
    owner.cells[1].has_modrm = true;
    owner.cells[1].modrm = 0xc1;
    owner.cells[1].modeled_cycles = 1;
    owner.cells[1].pc_offset = 5;
    owner.cells[1].length = 2;
    owner.cells[2].opcode = 0x8b;
    owner.cells[2].osize32 = true;
    owner.cells[2].has_modrm = true;
    owner.cells[2].modrm = 0xd9;
    owner.cells[2].modeled_cycles = 1;
    owner.cells[2].pc_offset = 7;
    owner.cells[2].length = 2;
    owner.cells[3].opcode = 0x8d;
    owner.cells[3].osize32 = true;
    owner.cells[3].asize32 = true;
    owner.cells[3].has_modrm = true;
    owner.cells[3].has_ea = true;
    owner.cells[3].modrm = 0x54; // EDX destination
    owner.cells[3].ea.address32 = true;
    owner.cells[3].ea.base = 0; // EAX
    owner.cells[3].ea.index = 1; // ECX*2
    owner.cells[3].ea.scale = 1;
    owner.cells[3].ea.displacement = -32;
    owner.cells[3].modeled_cycles = 1;
    owner.cells[3].pc_offset = 9;
    owner.cells[3].length = 4;
    owner.cells[4].opcode = 0x8d;
    owner.cells[4].osize32 = true;
    owner.cells[4].asize32 = true;
    owner.cells[4].has_modrm = true;
    owner.cells[4].has_ea = true;
    owner.cells[4].modrm = 0x73; // ESI destination
    owner.cells[4].ea.address32 = true;
    owner.cells[4].ea.base = 3; // EBX
    owner.cells[4].ea.displacement = 16;
    owner.cells[4].modeled_cycles = 1;
    owner.cells[4].pc_offset = 13;
    owner.cells[4].length = 3;
    owner.cells[5].opcode = 0x8d;
    owner.cells[5].osize32 = true;
    owner.cells[5].asize32 = true;
    owner.cells[5].has_modrm = true;
    owner.cells[5].has_ea = true;
    owner.cells[5].modrm = 0x3c; // EDI destination
    owner.cells[5].ea.address32 = true;
    owner.cells[5].ea.index = 1; // ECX*4
    owner.cells[5].ea.scale = 2;
    owner.cells[5].ea.displacement = 8;
    owner.cells[5].modeled_cycles = 1;
    owner.cells[5].pc_offset = 16;
    owner.cells[5].length = 7;
    owner.cells[6].opcode = 0x8d;
    owner.cells[6].osize32 = true;
    owner.cells[6].asize32 = true;
    owner.cells[6].has_modrm = true;
    owner.cells[6].has_ea = true;
    owner.cells[6].modrm = 0x2d; // EBP destination
    owner.cells[6].ea.address32 = true;
    owner.cells[6].ea.displacement = 0x12345678;
    owner.cells[6].modeled_cycles = 1;
    owner.cells[6].pc_offset = 23;
    owner.cells[6].length = 6;
    owner.cells[7].opcode = 0x90;
    owner.cells[7].osize32 = true;
    owner.cells[7].modeled_cycles = 1;
    owner.cells[7].pc_offset = 29;
    owner.cells[7].length = 1;
    owner.cells[8].opcode = 0xb9; // MOV ECX,1
    owner.cells[8].osize32 = true;
    owner.cells[8].immediate_count = 1;
    owner.cells[8].immediate0 = 1;
    owner.cells[8].modeled_cycles = 1;
    owner.cells[8].pc_offset = 30;
    owner.cells[8].length = 5;
    owner.cells[9].opcode = 0x01; // ADD EAX,ECX
    owner.cells[9].osize32 = true;
    owner.cells[9].has_modrm = true;
    owner.cells[9].modrm = 0xc8;
    owner.cells[9].modeled_cycles = 1;
    owner.cells[9].pc_offset = 35;
    owner.cells[9].length = 2;
    owner.cells[10].opcode = 0xba; // MOV EDX,1
    owner.cells[10].osize32 = true;
    owner.cells[10].immediate_count = 1;
    owner.cells[10].immediate0 = 1;
    owner.cells[10].modeled_cycles = 1;
    owner.cells[10].pc_offset = 37;
    owner.cells[10].length = 5;
    owner.cells[11].opcode = 0x83; // ADD EDX,-1
    owner.cells[11].osize32 = true;
    owner.cells[11].has_modrm = true;
    owner.cells[11].modrm = 0xc2;
    owner.cells[11].immediate_count = 1;
    owner.cells[11].immediate0 = 0xff;
    owner.cells[11].modeled_cycles = 1;
    owner.cells[11].pc_offset = 42;
    owner.cells[11].length = 3;
    owner.instruction_count = 12;
    owner.physical_start = 0x34567000u;
    owner.start_linear = 0x45678000u;
    owner.mode = 0x19u;
    owner.code_hash = 0x33445566778899aaull;
    owner.byte_span = 45;
    typename J::native_family family;
    family.key = logical_key_of(owner);
    family.compiled_linear = owner.start_linear;
    owner.native_family = &family;
    typename J::native_block artifact;
    artifact.key = family.key;
    artifact.family = &family;
    artifact.icount = owner.instruction_count;
    artifact.cells = owner.cells;
    artifact.modeled_sum = 12;
    artifact.dbg_eip = owner.start_linear;

    native_ci::sequence image;
    std::string error;
    bool ok = J::build_baseline_register_image(artifact, image, error) &&
              image.bodies().size() == artifact.icount &&
              image.recovery_sites().empty() &&
              J::publish_baseline_image(mc, st.get(), 0, artifact, owner, image, error);
    if (ok) {
        register u64 g0 asm(X86_JIT_HR_G0) = 0x1111111111111111ull;
        register u64 g1 asm(X86_JIT_HR_G1) = 0x2222222222222222ull;
        register u64 g2 asm(X86_JIT_HR_G2) = 0x3333333333333333ull;
        register u64 g3 asm(X86_JIT_HR_G3) = 0x4444444444444444ull;
        register u64 g4 asm(X86_JIT_HR_G4) = 0x5555555555555555ull;
        register u64 g5 asm(X86_JIT_HR_G5) = 0x6666666666666666ull;
        register u64 g6 asm(X86_JIT_HR_G6) = 0x7777777777777777ull;
        register u64 g7 asm(X86_JIT_HR_G7) = 0x8888888888888888ull;
        register u64 nzcv asm("x6") = 0;
        register u64 aux asm("x12") = 0;
        register void *target asm("x8") = artifact.machine_code;
        register void *continuation asm(X86_JIT_HR_RET);
        asm volatile("adr %0,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target),
                       "+r"(nzcv), "+r"(aux),
                       "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                       "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        ok = g0 == 0x89abcdf0u && g1 == 1 && g3 == 0x89abcdefu &&
             g2 == 0 && nzcv == 0x60000000u && aux == 0x100u &&
             g4 == 0x5555555555555555ull &&
             g5 == 0x12345678u && g6 == 0x89abcdffu && g7 == 0x26af37c4u;
    }

    decoded_block add_owner;
    add_owner.valid = true;
    add_owner.cells.resize(2);
    add_owner.cells[0].opcode = 0x01; // ADD EAX,ECX
    add_owner.cells[0].osize32 = true;
    add_owner.cells[0].has_modrm = true;
    add_owner.cells[0].modrm = 0xc8;
    add_owner.cells[0].modeled_cycles = 1;
    add_owner.cells[0].length = 2;
    add_owner.instruction_count = 1;
    add_owner.mode = 0x19u;
    add_owner.byte_span = 2;
    add_owner.start_linear = 0x6800;
    add_owner.physical_start = 0x7800;
    add_owner.code_hash = 0x1020304050607080ull;
    typename J::native_family add_family;
    add_family.key = logical_key_of(add_owner);
    add_family.compiled_linear = add_owner.start_linear;
    add_owner.native_family = &add_family;
    typename J::native_block add_artifact;
    add_artifact.key = add_family.key;
    add_artifact.family = &add_family;
    add_artifact.icount = 1;
    add_artifact.cells = add_owner.cells;
    add_artifact.modeled_sum = 1;
    add_artifact.dbg_eip = add_owner.start_linear;
    native_ci::sequence add_image;
    bool add_ok = J::build_baseline_register_image(add_artifact, add_image, error) &&
        J::publish_baseline_image(mc, st.get(), 0, add_artifact,
                                  add_owner, add_image, error);
    const std::array<std::pair<u32, u32>, 8> add_cases{{
        {0, 0}, {0xffffffffu, 1}, {0x7fffffffu, 1},
        {0x80000000u, 0x80000000u}, {0x0fu, 1},
        {0xdeadbeefu, 0x12345678u}, {0x40000000u, 0x40000000u},
        {0x80000000u, 0xffffffffu}}};
    for (const auto [a, b] : add_cases) {
        if (!add_ok) break;
        register u64 destination asm(X86_JIT_HR_G0) = a;
        register u64 source asm(X86_JIT_HR_G1) = b;
        register u64 nzcv asm("x6") = 0xa0000000u;
        register u64 aux asm("x12") = 0xffffu;
        register void *target asm("x8") = add_artifact.machine_code;
        register void *continuation asm(X86_JIT_HR_RET);
        asm volatile("adr %0,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target),
                       "+r"(destination), "+r"(source),
                       "+r"(nzcv), "+r"(aux)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        const u64 wide = static_cast<u64>(a) + b;
        const u32 expected = static_cast<u32>(wide);
        const bool overflow = (~(a ^ b) & (a ^ expected) & 0x80000000u) != 0;
        const u64 expected_nzcv =
            (static_cast<u64>(expected >> 31) << 31) |
            (static_cast<u64>(expected == 0) << 30) |
            (((wide >> 32) & 1) << 29) |
            (static_cast<u64>(overflow) << 28);
        const u64 expected_aux = (expected & 0xffu) |
            (static_cast<u64>((a ^ b ^ expected) & 0x10u) << 4);
        add_ok = destination == expected && source == b &&
                 nzcv == expected_nzcv && aux == expected_aux;
    }
    ok &= add_ok;

    // SUB/CMP share the subtraction flag result, but only SUB publishes the
    // arithmetic destination.
    decoded_block sub_owner;
    sub_owner.valid = true;
    sub_owner.cells = add_owner.cells;
    sub_owner.instruction_count = add_owner.instruction_count;
    sub_owner.mode = add_owner.mode;
    sub_owner.byte_span = add_owner.byte_span;
    sub_owner.start_linear = add_owner.start_linear;
    sub_owner.physical_start = add_owner.physical_start;
    sub_owner.code_hash = add_owner.code_hash;
    sub_owner.cells[0].opcode = 0x29; // SUB EAX,ECX
    sub_owner.code_hash++;
    typename J::native_family sub_family;
    sub_family.key = logical_key_of(sub_owner);
    sub_family.compiled_linear = sub_owner.start_linear;
    sub_owner.native_family = &sub_family;
    typename J::native_block sub_artifact;
    sub_artifact.key = sub_family.key;
    sub_artifact.family = &sub_family;
    sub_artifact.icount = 1;
    sub_artifact.cells = sub_owner.cells;
    sub_artifact.modeled_sum = 1;
    sub_artifact.dbg_eip = sub_owner.start_linear;
    native_ci::sequence sub_image;
    bool subcmp_ok = J::build_baseline_register_image(sub_artifact, sub_image, error) &&
        J::publish_baseline_image(mc, st.get(), 0, sub_artifact,
                                  sub_owner, sub_image, error);

    decoded_block cmp_owner;
    cmp_owner.valid = true;
    cmp_owner.cells = add_owner.cells;
    cmp_owner.instruction_count = add_owner.instruction_count;
    cmp_owner.mode = add_owner.mode;
    cmp_owner.byte_span = add_owner.byte_span;
    cmp_owner.start_linear = add_owner.start_linear;
    cmp_owner.physical_start = add_owner.physical_start;
    cmp_owner.code_hash = add_owner.code_hash;
    cmp_owner.cells[0].opcode = 0x39; // CMP EAX,ECX
    cmp_owner.code_hash += 2;
    typename J::native_family cmp_family;
    cmp_family.key = logical_key_of(cmp_owner);
    cmp_family.compiled_linear = cmp_owner.start_linear;
    cmp_owner.native_family = &cmp_family;
    typename J::native_block cmp_artifact;
    cmp_artifact.key = cmp_family.key;
    cmp_artifact.family = &cmp_family;
    cmp_artifact.icount = 1;
    cmp_artifact.cells = cmp_owner.cells;
    cmp_artifact.modeled_sum = 1;
    cmp_artifact.dbg_eip = cmp_owner.start_linear;
    native_ci::sequence cmp_image;
    subcmp_ok = subcmp_ok &&
        J::build_baseline_register_image(cmp_artifact, cmp_image, error) &&
        J::publish_baseline_image(mc, st.get(), 0, cmp_artifact,
                                  cmp_owner, cmp_image, error);

    const auto execute_subcmp = [&](void *entry, u32 a, u32 b, bool writes,
                                    u64 expected_nzcv, u64 expected_aux) {
        register u64 destination asm(X86_JIT_HR_G0) = a;
        register u64 source asm(X86_JIT_HR_G1) = b;
        register u64 nzcv asm("x6") = 0x50000000u;
        register u64 aux asm("x12") = 0xffffu;
        register void *target asm("x8") = entry;
        register void *continuation asm(X86_JIT_HR_RET);
        asm volatile("adr %0,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target),
                       "+r"(destination), "+r"(source),
                       "+r"(nzcv), "+r"(aux)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        return destination == (writes ? static_cast<u32>(a - b) : a) &&
               source == b && nzcv == expected_nzcv && aux == expected_aux;
    };
    for (const auto [a, b] : add_cases) {
        if (!subcmp_ok) break;
        const u32 expected = a - b;
        const bool overflow = ((a ^ b) & (a ^ expected) & 0x80000000u) != 0;
        const u64 expected_nzcv =
            (static_cast<u64>(expected >> 31) << 31) |
            (static_cast<u64>(expected == 0) << 30) |
            (static_cast<u64>(a < b) << 29) |
            (static_cast<u64>(overflow) << 28);
        const u64 expected_aux = (expected & 0xffu) |
            (static_cast<u64>((a ^ b ^ expected) & 0x10u) << 4);
        subcmp_ok = execute_subcmp(sub_artifact.machine_code, a, b, true,
                                   expected_nzcv, expected_aux) &&
                    execute_subcmp(cmp_artifact.machine_code, a, b, false,
                                   expected_nzcv, expected_aux);
    }

    decoded_block subcmp_imm_owner;
    subcmp_imm_owner.valid = true;
    subcmp_imm_owner.cells.resize(3);
    subcmp_imm_owner.cells[0].opcode = 0x83; // SUB EAX,-1
    subcmp_imm_owner.cells[0].osize32 = true;
    subcmp_imm_owner.cells[0].has_modrm = true;
    subcmp_imm_owner.cells[0].modrm = 0xe8;
    subcmp_imm_owner.cells[0].immediate_count = 1;
    subcmp_imm_owner.cells[0].immediate0 = 0xff;
    subcmp_imm_owner.cells[0].modeled_cycles = 1;
    subcmp_imm_owner.cells[0].length = 3;
    subcmp_imm_owner.cells[1].opcode = 0x83; // CMP EAX,1
    subcmp_imm_owner.cells[1].osize32 = true;
    subcmp_imm_owner.cells[1].has_modrm = true;
    subcmp_imm_owner.cells[1].modrm = 0xf8;
    subcmp_imm_owner.cells[1].immediate_count = 1;
    subcmp_imm_owner.cells[1].immediate0 = 1;
    subcmp_imm_owner.cells[1].modeled_cycles = 1;
    subcmp_imm_owner.cells[1].pc_offset = 3;
    subcmp_imm_owner.cells[1].length = 3;
    subcmp_imm_owner.instruction_count = 2;
    subcmp_imm_owner.mode = 0x19u;
    subcmp_imm_owner.byte_span = 6;
    subcmp_imm_owner.start_linear = 0x6900;
    subcmp_imm_owner.physical_start = 0x7900;
    subcmp_imm_owner.code_hash = 0x1122334455667788ull;
    typename J::native_family subcmp_imm_family;
    subcmp_imm_family.key = logical_key_of(subcmp_imm_owner);
    subcmp_imm_family.compiled_linear = subcmp_imm_owner.start_linear;
    subcmp_imm_owner.native_family = &subcmp_imm_family;
    typename J::native_block subcmp_imm_artifact;
    subcmp_imm_artifact.key = subcmp_imm_family.key;
    subcmp_imm_artifact.family = &subcmp_imm_family;
    subcmp_imm_artifact.icount = 2;
    subcmp_imm_artifact.cells = subcmp_imm_owner.cells;
    subcmp_imm_artifact.modeled_sum = 2;
    subcmp_imm_artifact.dbg_eip = subcmp_imm_owner.start_linear;
    native_ci::sequence subcmp_imm_image;
    subcmp_ok = subcmp_ok && J::build_baseline_register_image(
        subcmp_imm_artifact, subcmp_imm_image, error) &&
        J::publish_baseline_image(mc, st.get(), 0, subcmp_imm_artifact,
                                  subcmp_imm_owner, subcmp_imm_image, error);
    if (subcmp_ok) {
        register u64 destination asm(X86_JIT_HR_G0) = 0xffffffffu;
        register u64 nzcv asm("x6") = 0;
        register u64 aux asm("x12") = 0;
        register void *target asm("x8") = subcmp_imm_artifact.machine_code;
        register void *continuation asm(X86_JIT_HR_RET);
        asm volatile("adr %0,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(destination),
                       "+r"(nzcv), "+r"(aux)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        subcmp_ok = destination == 0 && nzcv == 0xa0000000u && aux == 0x1ffu;
    }
    ok &= subcmp_ok;

    // TEST leaves its architectural destination untouched.
    bool logic_ok = true;
    const std::array<u8, 4> logic_opcode{0x09, 0x21, 0x31, 0x85};
    for (u32 operation = 0; logic_ok && operation < logic_opcode.size(); ++operation) {
        decoded_block logic_owner;
        logic_owner.valid = true;
        logic_owner.cells.resize(2);
        logic_owner.cells[0].opcode = logic_opcode[operation];
        logic_owner.cells[0].osize32 = true;
        logic_owner.cells[0].has_modrm = true;
        logic_owner.cells[0].modrm = 0xc8; // EAX,ECX
        logic_owner.cells[0].modeled_cycles = 1;
        logic_owner.cells[0].length = 2;
        logic_owner.instruction_count = 1;
        logic_owner.mode = 0x19u;
        logic_owner.byte_span = 2;
        logic_owner.start_linear = 0x6a00u + operation * 0x10u;
        logic_owner.physical_start = 0x7a00u + operation * 0x10u;
        logic_owner.code_hash = 0x2233445566778800ull + operation;
        typename J::native_family logic_family;
        logic_family.key = logical_key_of(logic_owner);
        logic_family.compiled_linear = logic_owner.start_linear;
        logic_owner.native_family = &logic_family;
        typename J::native_block logic_artifact;
        logic_artifact.key = logic_family.key;
        logic_artifact.family = &logic_family;
        logic_artifact.icount = 1;
        logic_artifact.cells = logic_owner.cells;
        logic_artifact.modeled_sum = 1;
        logic_artifact.dbg_eip = logic_owner.start_linear;
        native_ci::sequence logic_image;
        logic_ok = J::build_baseline_register_image(logic_artifact, logic_image, error) &&
            J::publish_baseline_image(mc, st.get(), 0, logic_artifact,
                                      logic_owner, logic_image, error);
        for (const auto [a, b] : add_cases) {
            if (!logic_ok) break;
            const u32 result = operation == 0        ? a | b
                             : (operation == 1 || operation == 3) ? a & b
                                                                  : a ^ b;
            register u64 destination asm(X86_JIT_HR_G0) = a;
            register u64 source asm(X86_JIT_HR_G1) = b;
            register u64 nzcv asm("x6") = 0xf0000000u;
            register u64 aux asm("x12") = 0xffffu;
            register void *target asm("x8") = logic_artifact.machine_code;
            register void *continuation asm(X86_JIT_HR_RET);
            asm volatile("adr %0,1f\n\tbr x8\n1:"
                         : "=r"(continuation), "+r"(target),
                           "+r"(destination), "+r"(source),
                           "+r"(nzcv), "+r"(aux)
                         : : "x9", "x10", "x11", "x30", "cc", "memory");
            const u64 expected_nzcv =
                (static_cast<u64>(result >> 31) << 31) |
                (static_cast<u64>(result == 0) << 30);
            logic_ok = destination == (operation == 3 ? a : result) &&
                       source == b && nzcv == expected_nzcv &&
                       aux == (result & 0xffu);
        }
    }

    decoded_block logic_imm_owner;
    logic_imm_owner.valid = true;
    logic_imm_owner.cells.resize(6);
    logic_imm_owner.cells[0].opcode = 0x83; // OR EAX,-1
    logic_imm_owner.cells[0].osize32 = true;
    logic_imm_owner.cells[0].has_modrm = true;
    logic_imm_owner.cells[0].modrm = 0xc8;
    logic_imm_owner.cells[0].immediate_count = 1;
    logic_imm_owner.cells[0].immediate0 = 0xff;
    logic_imm_owner.cells[0].modeled_cycles = 1;
    logic_imm_owner.cells[0].length = 3;
    logic_imm_owner.cells[1].opcode = 0x81; // AND EAX,0f0f0f0fh
    logic_imm_owner.cells[1].osize32 = true;
    logic_imm_owner.cells[1].has_modrm = true;
    logic_imm_owner.cells[1].modrm = 0xe0;
    logic_imm_owner.cells[1].immediate_count = 1;
    logic_imm_owner.cells[1].immediate0 = 0x0f0f0f0fu;
    logic_imm_owner.cells[1].modeled_cycles = 1;
    logic_imm_owner.cells[1].pc_offset = 3;
    logic_imm_owner.cells[1].length = 6;
    logic_imm_owner.cells[2].opcode = 0x35; // XOR EAX,00ff00ffh
    logic_imm_owner.cells[2].osize32 = true;
    logic_imm_owner.cells[2].immediate_count = 1;
    logic_imm_owner.cells[2].immediate0 = 0x00ff00ffu;
    logic_imm_owner.cells[2].modeled_cycles = 1;
    logic_imm_owner.cells[2].pc_offset = 9;
    logic_imm_owner.cells[2].length = 5;
    logic_imm_owner.cells[3].opcode = 0xa9; // TEST EAX,0f000000h
    logic_imm_owner.cells[3].osize32 = true;
    logic_imm_owner.cells[3].immediate_count = 1;
    logic_imm_owner.cells[3].immediate0 = 0x0f000000u;
    logic_imm_owner.cells[3].modeled_cycles = 1;
    logic_imm_owner.cells[3].pc_offset = 14;
    logic_imm_owner.cells[3].length = 5;
    logic_imm_owner.cells[4].opcode = 0xf7; // TEST EAX,f0000000h
    logic_imm_owner.cells[4].osize32 = true;
    logic_imm_owner.cells[4].has_modrm = true;
    logic_imm_owner.cells[4].modrm = 0xc0;
    logic_imm_owner.cells[4].immediate_count = 1;
    logic_imm_owner.cells[4].immediate0 = 0xf0000000u;
    logic_imm_owner.cells[4].modeled_cycles = 1;
    logic_imm_owner.cells[4].pc_offset = 19;
    logic_imm_owner.cells[4].length = 6;
    logic_imm_owner.instruction_count = 5;
    logic_imm_owner.mode = 0x19u;
    logic_imm_owner.byte_span = 25;
    logic_imm_owner.start_linear = 0x6b00;
    logic_imm_owner.physical_start = 0x7b00;
    logic_imm_owner.code_hash = 0x3344556677889900ull;
    typename J::native_family logic_imm_family;
    logic_imm_family.key = logical_key_of(logic_imm_owner);
    logic_imm_family.compiled_linear = logic_imm_owner.start_linear;
    logic_imm_owner.native_family = &logic_imm_family;
    typename J::native_block logic_imm_artifact;
    logic_imm_artifact.key = logic_imm_family.key;
    logic_imm_artifact.family = &logic_imm_family;
    logic_imm_artifact.icount = 5;
    logic_imm_artifact.cells = logic_imm_owner.cells;
    logic_imm_artifact.modeled_sum = 5;
    logic_imm_artifact.dbg_eip = logic_imm_owner.start_linear;
    native_ci::sequence logic_imm_image;
    logic_ok = logic_ok && J::build_baseline_register_image(
        logic_imm_artifact, logic_imm_image, error) &&
        J::publish_baseline_image(mc, st.get(), 0, logic_imm_artifact,
                                  logic_imm_owner, logic_imm_image, error);
    if (logic_ok) {
        register u64 destination asm(X86_JIT_HR_G0) = 0x12345678u;
        register u64 nzcv asm("x6") = 0xf0000000u;
        register u64 aux asm("x12") = 0xffffu;
        register void *target asm("x8") = logic_imm_artifact.machine_code;
        register void *continuation asm(X86_JIT_HR_RET);
        asm volatile("adr %0,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(destination),
                       "+r"(nzcv), "+r"(aux)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        logic_ok = destination == 0x0ff00ff0u &&
                   nzcv == 0x40000000u && aux == 0;
    }
    ok &= logic_ok;

    decoded_block shell_owner;
    shell_owner.valid = true;
    shell_owner.cells = owner.cells;
    shell_owner.instruction_count = owner.instruction_count;
    shell_owner.mode = owner.mode;
    shell_owner.byte_span = owner.byte_span;
    shell_owner.start_linear = 0x1000;
    shell_owner.physical_start = 0x2000;
    shell_owner.code_hash++;
    typename J::native_family shell_family;
    shell_family.key = logical_key_of(shell_owner);
    shell_family.compiled_linear = shell_owner.start_linear;
    shell_owner.native_family = &shell_family;
    typename J::native_block shell_artifact;
    shell_artifact.key = shell_family.key;
    shell_artifact.family = &shell_family;
    shell_artifact.icount = shell_owner.instruction_count;
    shell_artifact.cells = shell_owner.cells;
    shell_artifact.modeled_sum = 12;
    shell_artifact.dbg_eip = shell_owner.start_linear;
    shell_artifact.snap_mask = NSM_CS4G | (NSM_FLAT0 << SEG_CS);
    st->layout = J::make_layout(this);
    st->layout_ready = true;
    native_ci::sequence shell_image;
    bool shell_ok = J::build_baseline_register_image(
        shell_artifact, shell_image, error, st.get()) &&
        shell_image.bodies().size() == shell_artifact.icount &&
        shell_artifact.required_mask == (NSM_CS4G | (NSM_FLAT0 << SEG_CS)) &&
        J::publish_baseline_image(mc, st.get(), 0, shell_artifact,
                                  shell_owner, shell_image, error);
    if (!shell_ok)
        std::fprintf(stderr,
                     "[baseline-shell-layout] eip=%lld cycles=%lld master=%lld deadline=%lld "
                     "aperture=%lld forced=%lld vbe=%lld acpl=%lld reset=%lld bias=%lld aux=%lld\n",
                     (long long)st->layout.eip, (long long)st->layout.cycles,
                     (long long)st->layout.ccmc, (long long)st->layout.ccdl,
                     (long long)st->layout.host_dispatch_aperture,
                     (long long)st->layout.host_dispatch_forced_boundary,
                     (long long)st->layout.vbe, (long long)st->layout.d_acpl,
                     (long long)st->layout.d_reset, (long long)st->layout.clock_bias,
                     (long long)st->layout.f_pa);
    if (shell_ok) {
        const u32 exit_words[]{0xd61f01c0u}; // br x14
        void *const exit = _MIR_publish_thunk(
            mc, reinterpret_cast<const u8 *>(exit_words), sizeof(exit_words));
        std::vector<void *> aperture(0x2000);
        constexpr u32 next_eip = 0x102d;
        aperture[next_eip] = exit;

        const auto saved_aperture = native_host_dispatch_aperture;
        const auto saved_forced = native_host_dispatch_forced_boundary;
        auto *const saved_master_pointer = cached_chain_master_cycles;
        const u64 saved_deadline = cached_chain_deadline;
        const u64 saved_cycles = cycles;
        const u64 saved_bias = native_clock_bias;
        const u32 saved_eip = regs.EIP;
        const u16 saved_aux = regs.F.PA;
        const i8 saved_access_cpl = d.access_cpl;
        u64 saved_decode_reset{};
        std::memcpy(&saved_decode_reset,
                    reinterpret_cast<const u8 *>(this) + st->layout.d_reset,
                    sizeof(saved_decode_reset));
        u64 master = 100;
        native_host_dispatch_aperture = aperture.data();
        native_host_dispatch_forced_boundary = exit;
        cached_chain_master_cycles = &master;
        cached_chain_deadline = 1000;
        cycles = 20;
        regs.EIP = shell_owner.start_linear;
        regs.F.PA = 0xa55au;
        d.access_cpl = -1;
        virtual_end() = false;

        const auto execute = [&](u64 source_seed, u64 expected_source, i64 &budget_io) {
            native_clock_bias = cycles - master;
            register i64 budget asm(X86_JIT_HR_BUDGET) =
                static_cast<i64>(master - cached_chain_deadline);
            register u64 g0 asm(X86_JIT_HR_G0) = 0x1111111111111111ull;
            register u64 g1 asm(X86_JIT_HR_G1) = 0x2222222222222222ull;
            register u64 g2 asm(X86_JIT_HR_G2) = 0x3333333333333333ull;
            register u64 g3 asm(X86_JIT_HR_G3) = 0x4444444444444444ull;
            register u64 g4 asm(X86_JIT_HR_G4) = 0x5555555555555555ull;
            register u64 g5 asm(X86_JIT_HR_G5) = 0x6666666666666666ull;
            register u64 g6 asm(X86_JIT_HR_G6) = 0x7777777777777777ull;
            register u64 g7 asm(X86_JIT_HR_G7) = 0x8888888888888888ull;
            register u64 nzcv asm("x6") = 0;
            register u64 aux asm("x12") = 0;
            register u64 source asm(X86_JIT_HR_SOURCE) = source_seed;
            register void *ret asm(X86_JIT_HR_RET) = nullptr;
            register void *target asm("x8") = shell_artifact.machine_code;
            register core *fixed_cpu asm(X86_JIT_HR_CPU) = this;
            register void *continuation asm("x14");
#if X86_JIT_PC_RESIDENT
            register u64 guest_pc asm(X86_JIT_HR_PC) = shell_owner.start_linear;
            asm volatile("adr x14,1f\n\tbr x8\n1:"
                         : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                           "+r"(ret), "+r"(source), "+r"(aux), "+r"(guest_pc),
                           "+r"(nzcv), "+r"(budget),
                           "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                           "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                         : : "x9", "x10", "x11", "x30", "cc", "memory");
            const bool pc_ok = guest_pc == next_eip;
#else
            asm volatile("adr x14,1f\n\tbr x8\n1:"
                         : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                           "+r"(ret), "+r"(source), "+r"(aux),
                           "+r"(nzcv), "+r"(budget),
                           "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                           "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                         : : "x9", "x10", "x11", "x30", "cc", "memory");
            const bool pc_ok = regs.EIP == next_eip;
#endif
            budget_io = budget;
            return pc_ok && nzcv == 0x60000000u && aux == 0x100u &&
                g0 == 0x89abcdf0u && g1 == 1 &&
                g3 == 0x89abcdefu && g2 == 0 &&
                g4 == 0x5555555555555555ull && g5 == 0x12345678u &&
                g6 == 0x89abcdffu && g7 == 0x26af37c4u &&
                source == expected_source;
        };

        i64 budget = 0;
        shell_ok = exit && execute(0x12345678u, 0x12345678u, budget) &&
            budget == 100 + 12 - 1000 && cycles == 20 && master == 100 &&
            d.access_cpl == -1 && !virtual_end();

        master = 200;
        cached_chain_deadline = 212;
        cycles = 50;
        regs.EIP = shell_owner.start_linear;
        virtual_end() = false;
        shell_ok = shell_ok && execute(0xfeedfaceu, 0, budget) &&
            budget == 0 && cycles == 62 && virtual_end();

        native_host_dispatch_aperture = saved_aperture;
        native_host_dispatch_forced_boundary = saved_forced;
        cached_chain_master_cycles = saved_master_pointer;
        cached_chain_deadline = saved_deadline;
        cycles = saved_cycles;
        native_clock_bias = saved_bias;
        regs.EIP = saved_eip;
        regs.F.PA = saved_aux;
        d.access_cpl = saved_access_cpl;
        std::memcpy(reinterpret_cast<u8 *>(this) + st->layout.d_reset,
                    &saved_decode_reset, sizeof(saved_decode_reset));
    }
    ok &= shell_ok;

    decoded_block raw_owner;
    raw_owner.valid = true;
    raw_owner.cells.resize(19);
    raw_owner.cells[0].opcode = 0x89; // MOV [EAX+4],ECX
    raw_owner.cells[0].osize32 = true;
    raw_owner.cells[0].asize32 = true;
    raw_owner.cells[0].has_modrm = true;
    raw_owner.cells[0].has_ea = true;
    raw_owner.cells[0].modrm = 0x48;
    raw_owner.cells[0].ea.address32 = true;
    raw_owner.cells[0].ea.base = 0;
    raw_owner.cells[0].ea.displacement = 4;
    raw_owner.cells[0].modeled_cycles = 2;
    raw_owner.cells[0].length = 3;
    raw_owner.cells[1].opcode = 0xc7; // MOV [EAX+8],13579bdfh
    raw_owner.cells[1].osize32 = true;
    raw_owner.cells[1].asize32 = true;
    raw_owner.cells[1].has_modrm = true;
    raw_owner.cells[1].has_ea = true;
    raw_owner.cells[1].modrm = 0x40;
    raw_owner.cells[1].ea.address32 = true;
    raw_owner.cells[1].ea.base = 0;
    raw_owner.cells[1].ea.displacement = 8;
    raw_owner.cells[1].immediate_count = 1;
    raw_owner.cells[1].immediate0 = 0x13579bdfu;
    raw_owner.cells[1].modeled_cycles = 2;
    raw_owner.cells[1].pc_offset = 3;
    raw_owner.cells[1].length = 7;
    raw_owner.cells[2].opcode = 0x01; // ADD [EAX+4],ECX
    raw_owner.cells[2].osize32 = true;
    raw_owner.cells[2].asize32 = true;
    raw_owner.cells[2].has_modrm = true;
    raw_owner.cells[2].has_ea = true;
    raw_owner.cells[2].modrm = 0x48;
    raw_owner.cells[2].ea.address32 = true;
    raw_owner.cells[2].ea.base = 0;
    raw_owner.cells[2].ea.displacement = 4;
    raw_owner.cells[2].modeled_cycles = 3;
    raw_owner.cells[2].pc_offset = 10;
    raw_owner.cells[2].length = 3;
    raw_owner.cells[3].opcode = 0x83; // SUB [EAX+4],1
    raw_owner.cells[3].osize32 = true;
    raw_owner.cells[3].asize32 = true;
    raw_owner.cells[3].has_modrm = true;
    raw_owner.cells[3].has_ea = true;
    raw_owner.cells[3].modrm = 0x68;
    raw_owner.cells[3].ea.address32 = true;
    raw_owner.cells[3].ea.base = 0;
    raw_owner.cells[3].ea.displacement = 4;
    raw_owner.cells[3].immediate_count = 1;
    raw_owner.cells[3].immediate0 = 1;
    raw_owner.cells[3].modeled_cycles = 3;
    raw_owner.cells[3].pc_offset = 13;
    raw_owner.cells[3].length = 4;
    raw_owner.cells[4].opcode = 0x29; // SUB [EAX+4],ECX
    raw_owner.cells[4].osize32 = true;
    raw_owner.cells[4].asize32 = true;
    raw_owner.cells[4].has_modrm = true;
    raw_owner.cells[4].has_ea = true;
    raw_owner.cells[4].modrm = 0x48;
    raw_owner.cells[4].ea.address32 = true;
    raw_owner.cells[4].ea.base = 0;
    raw_owner.cells[4].ea.displacement = 4;
    raw_owner.cells[4].modeled_cycles = 3;
    raw_owner.cells[4].pc_offset = 17;
    raw_owner.cells[4].length = 3;
    raw_owner.cells[5].opcode = 0x81; // OR [EAX+4],00ff0000h
    raw_owner.cells[5].osize32 = true;
    raw_owner.cells[5].asize32 = true;
    raw_owner.cells[5].has_modrm = true;
    raw_owner.cells[5].has_ea = true;
    raw_owner.cells[5].modrm = 0x48;
    raw_owner.cells[5].ea.address32 = true;
    raw_owner.cells[5].ea.base = 0;
    raw_owner.cells[5].ea.displacement = 4;
    raw_owner.cells[5].immediate_count = 1;
    raw_owner.cells[5].immediate0 = 0x00ff0000u;
    raw_owner.cells[5].modeled_cycles = 3;
    raw_owner.cells[5].pc_offset = 20;
    raw_owner.cells[5].length = 7;
    raw_owner.cells[6].opcode = 0x21; // AND [EAX+4],ECX
    raw_owner.cells[6].osize32 = true;
    raw_owner.cells[6].asize32 = true;
    raw_owner.cells[6].has_modrm = true;
    raw_owner.cells[6].has_ea = true;
    raw_owner.cells[6].modrm = 0x48;
    raw_owner.cells[6].ea.address32 = true;
    raw_owner.cells[6].ea.base = 0;
    raw_owner.cells[6].ea.displacement = 4;
    raw_owner.cells[6].modeled_cycles = 3;
    raw_owner.cells[6].pc_offset = 27;
    raw_owner.cells[6].length = 3;
    raw_owner.cells[7].opcode = 0x81; // XOR [EAX+4],0000ffffh
    raw_owner.cells[7].osize32 = true;
    raw_owner.cells[7].asize32 = true;
    raw_owner.cells[7].has_modrm = true;
    raw_owner.cells[7].has_ea = true;
    raw_owner.cells[7].modrm = 0x70;
    raw_owner.cells[7].ea.address32 = true;
    raw_owner.cells[7].ea.base = 0;
    raw_owner.cells[7].ea.displacement = 4;
    raw_owner.cells[7].immediate_count = 1;
    raw_owner.cells[7].immediate0 = 0x0000ffffu;
    raw_owner.cells[7].modeled_cycles = 3;
    raw_owner.cells[7].pc_offset = 30;
    raw_owner.cells[7].length = 7;
    raw_owner.cells[8].opcode = 0x8b; // MOV EDX,[EAX+4]
    raw_owner.cells[8].osize32 = true;
    raw_owner.cells[8].asize32 = true;
    raw_owner.cells[8].has_modrm = true;
    raw_owner.cells[8].has_ea = true;
    raw_owner.cells[8].modrm = 0x50;
    raw_owner.cells[8].ea.address32 = true;
    raw_owner.cells[8].ea.base = 0;
    raw_owner.cells[8].ea.displacement = 4;
    raw_owner.cells[8].modeled_cycles = 3;
    raw_owner.cells[8].pc_offset = 37;
    raw_owner.cells[8].length = 3;
    const std::array<u8, 7> memory_source_opcodes{
        0x03, 0x2b, 0x0b, 0x23, 0x33, 0x3b, 0x85};
    for (size_t n = 0; n < memory_source_opcodes.size(); ++n) {
        auto &cell = raw_owner.cells[9 + n];
        cell = raw_owner.cells[8];
        cell.opcode = memory_source_opcodes[n];
        cell.modrm = n == 6 ? 0x48 : 0x50; // TEST ECX,[...], otherwise EDX,[...]
        cell.ea.displacement = (n == 3 || n >= 5) ? 4 : 8;
        cell.pc_offset = 40 + static_cast<u32>(n) * 3;
    }
    raw_owner.cells[16] = raw_owner.cells[8];
    raw_owner.cells[16].opcode = 0x39; // CMP [EAX+4],ECX
    raw_owner.cells[16].modrm = 0x48;
    raw_owner.cells[16].ea.displacement = 4;
    raw_owner.cells[16].pc_offset = 61;
    raw_owner.cells[17] = raw_owner.cells[8];
    raw_owner.cells[17].opcode = 0x83; // CMP [EAX+8],-1
    raw_owner.cells[17].modrm = 0x78;
    raw_owner.cells[17].ea.displacement = 8;
    raw_owner.cells[17].immediate_count = 1;
    raw_owner.cells[17].immediate0 = 0xff;
    raw_owner.cells[17].pc_offset = 64;
    raw_owner.cells[17].length = 4;
    raw_owner.instruction_count = 18;
    raw_owner.mode = 0x19u;
    raw_owner.byte_span = 68;
    raw_owner.start_linear = 0x3000;
    raw_owner.physical_start = 0x4000;
    raw_owner.code_hash = 0x8877665544332211ull;
    typename J::native_family raw_family;
    raw_family.key = logical_key_of(raw_owner);
    raw_family.compiled_linear = raw_owner.start_linear;
    raw_owner.native_family = &raw_family;
    typename J::native_block raw_artifact;
    raw_artifact.key = raw_family.key;
    raw_artifact.family = &raw_family;
    raw_artifact.icount = raw_owner.instruction_count;
    raw_artifact.cells = raw_owner.cells;
    raw_artifact.modeled_sum = 52;
    raw_artifact.dbg_eip = raw_owner.start_linear;
    const u64 raw_capabilities = NSM_CS4G | (NSM_FLAT0 << SEG_CS) | NSM_AC_OFF |
        (NSM_FLAT0 << SEG_DS) | (NSM_FLATW0 << SEG_DS) | NSM_HOST_MMU;
    raw_artifact.snap_mask = raw_capabilities;
    native_ci::sequence raw_image;
    const bool saved_el1_direct_read = st->el1_direct_read;
    st->el1_direct_read = false;
    bool raw_ok = J::build_baseline_register_image(
        raw_artifact, raw_image, error, st.get()) &&
        raw_artifact.required_mask == raw_capabilities &&
        raw_image.bodies().size() == raw_artifact.icount &&
        raw_image.recovery_sites().size() == 24 &&
        raw_image.recovery_sites()[0].cell == 0 &&
        raw_image.recovery_sites()[0].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[0].first_visible_mutation ==
            raw_image.recovery_sites()[0].offset &&
        raw_image.recovery_sites()[1].cell == 1 &&
        raw_image.recovery_sites()[1].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[1].first_visible_mutation ==
            raw_image.recovery_sites()[1].offset &&
        raw_image.recovery_sites()[2].cell == 2 &&
        raw_image.recovery_sites()[2].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[2].first_visible_mutation ==
            raw_image.recovery_sites()[3].offset &&
        raw_image.recovery_sites()[3].cell == 2 &&
        raw_image.recovery_sites()[3].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[3].first_visible_mutation ==
            raw_image.recovery_sites()[3].offset &&
        raw_image.recovery_sites()[4].cell == 3 &&
        raw_image.recovery_sites()[4].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[4].first_visible_mutation ==
            raw_image.recovery_sites()[5].offset &&
        raw_image.recovery_sites()[5].cell == 3 &&
        raw_image.recovery_sites()[5].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[5].first_visible_mutation ==
            raw_image.recovery_sites()[5].offset &&
        raw_image.recovery_sites()[6].cell == 4 &&
        raw_image.recovery_sites()[6].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[6].first_visible_mutation ==
            raw_image.recovery_sites()[7].offset &&
        raw_image.recovery_sites()[7].cell == 4 &&
        raw_image.recovery_sites()[7].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[7].first_visible_mutation ==
            raw_image.recovery_sites()[7].offset &&
        raw_image.recovery_sites()[8].cell == 5 &&
        raw_image.recovery_sites()[8].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[8].first_visible_mutation ==
            raw_image.recovery_sites()[9].offset &&
        raw_image.recovery_sites()[9].cell == 5 &&
        raw_image.recovery_sites()[9].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[9].first_visible_mutation ==
            raw_image.recovery_sites()[9].offset &&
        raw_image.recovery_sites()[10].cell == 6 &&
        raw_image.recovery_sites()[10].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[10].first_visible_mutation ==
            raw_image.recovery_sites()[11].offset &&
        raw_image.recovery_sites()[11].cell == 6 &&
        raw_image.recovery_sites()[11].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[11].first_visible_mutation ==
            raw_image.recovery_sites()[11].offset &&
        raw_image.recovery_sites()[12].cell == 7 &&
        raw_image.recovery_sites()[12].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[12].first_visible_mutation ==
            raw_image.recovery_sites()[13].offset &&
        raw_image.recovery_sites()[13].cell == 7 &&
        raw_image.recovery_sites()[13].access == native_ci::fault_access::store &&
        raw_image.recovery_sites()[13].first_visible_mutation ==
            raw_image.recovery_sites()[13].offset &&
        raw_image.recovery_sites()[14].cell == 8 &&
        raw_image.recovery_sites()[14].access == native_ci::fault_access::load &&
        raw_image.recovery_sites()[14].first_visible_mutation >
            raw_image.recovery_sites()[14].offset &&
        J::publish_baseline_image(mc, st.get(), 0, raw_artifact,
                                  raw_owner, raw_image, error);
    for (size_t n = 15; raw_ok && n < 24; ++n) {
        const auto &site = raw_image.recovery_sites()[n];
        raw_ok = site.cell == n - 6 &&
                 site.access == native_ci::fault_access::load &&
                 site.first_visible_mutation > site.offset;
    }
    if (raw_ok) {
        const u32 exit_words[]{0xd61f01c0u}; // br x14
        void *const exit = _MIR_publish_thunk(
            mc, reinterpret_cast<const u8 *>(exit_words), sizeof(exit_words));
        std::vector<void *> aperture(0x4000);
        constexpr u32 next_eip = 0x3044;
        aperture[next_eip] = exit;
        alignas(16) std::array<u8, 64> memory{};

        const auto saved_dispatch_aperture = native_host_dispatch_aperture;
        const auto saved_forced_boundary = native_host_dispatch_forced_boundary;
        const auto saved_read_window = host_mmu_window;
        const auto saved_write_window = host_mmu_write_window;
        auto *const saved_master_pointer = cached_chain_master_cycles;
        const u64 saved_deadline = cached_chain_deadline;
        const u64 saved_cycles = cycles;
        const u64 saved_bias = native_clock_bias;
        const u32 saved_eip = regs.EIP;
        const i8 saved_access_cpl = d.access_cpl;
        u64 saved_decode_reset{};
        std::memcpy(&saved_decode_reset,
                    reinterpret_cast<const u8 *>(this) + st->layout.d_reset,
                    sizeof(saved_decode_reset));
        u64 master = 40;
        native_host_dispatch_aperture = aperture.data();
        native_host_dispatch_forced_boundary = exit;
        host_mmu_window = memory.data();
        host_mmu_write_window = memory.data();
        cached_chain_master_cycles = &master;
        cached_chain_deadline = 1000;
        cycles = 10;
        regs.EIP = raw_owner.start_linear;
        d.access_cpl = -1;

        native_clock_bias = cycles - master;
        register i64 budget asm(X86_JIT_HR_BUDGET) =
            static_cast<i64>(master - cached_chain_deadline);
        register u64 g0 asm(X86_JIT_HR_G0) = 8;
        register u64 g1 asm(X86_JIT_HR_G1) = 0xa1b2c3d4u;
        register u64 g2 asm(X86_JIT_HR_G2) = 0xeeeeeeeeu;
        register u64 g3 asm(X86_JIT_HR_G3) = 0;
        register u64 g4 asm(X86_JIT_HR_G4) = 0;
        register u64 g5 asm(X86_JIT_HR_G5) = 0;
        register u64 g6 asm(X86_JIT_HR_G6) = 0;
        register u64 g7 asm(X86_JIT_HR_G7) = 0;
        register u64 nzcv asm("x6") = 0;
        register u64 aux asm("x12") = regs.F.PA;
        register u64 source asm(X86_JIT_HR_SOURCE) = 0;
        register void *ret asm(X86_JIT_HR_RET) = nullptr;
        register void *target asm("x8") = raw_artifact.machine_code;
        register core *fixed_cpu asm(X86_JIT_HR_CPU) = this;
        register void *continuation asm("x14");
#if X86_JIT_PC_RESIDENT
        register u64 guest_pc asm(X86_JIT_HR_PC) = raw_owner.start_linear;
        asm volatile("adr x14,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                       "+r"(ret), "+r"(source), "+r"(aux), "+r"(guest_pc),
                       "+r"(nzcv), "+r"(budget),
                       "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                       "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        const bool pc_ok = guest_pc == next_eip;
#else
        asm volatile("adr x14,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                       "+r"(ret), "+r"(source), "+r"(aux),
                       "+r"(nzcv), "+r"(budget),
                       "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                       "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        const bool pc_ok = regs.EIP == next_eip;
#endif
        u32 stored_register{}, stored_immediate{};
        std::memcpy(&stored_register, memory.data() + 12, sizeof(stored_register));
        std::memcpy(&stored_immediate, memory.data() + 16, sizeof(stored_immediate));
        raw_ok = exit && pc_ok && stored_register == 0xa1b23c2fu &&
            stored_immediate == 0x13579bdfu && g2 == 0xb2e5a7f0u &&
            nzcv == 0x20000000u && aux == 0xe0u &&
            budget == 40 + 52 - 1000 && cycles == 10 && master == 40 &&
            d.access_cpl == -1 &&
            raw_artifact.fault_sites.size() == 24 &&
            raw_artifact.fault_markers.size() == 24 &&
            raw_artifact.memory_access_recipes.size() == 24 &&
            raw_artifact.fault_sites[0].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[1].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[2].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[3].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[4].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[5].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[6].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[7].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[8].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[9].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[10].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[11].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[12].kind == J::FSK_RAW_ACCESS &&
            raw_artifact.fault_sites[13].kind == J::FSK_RAW_COMMIT &&
            raw_artifact.fault_sites[14].kind == J::FSK_RAW_ACCESS;
        for (size_t n = 15; raw_ok && n < 24; ++n)
            raw_ok = raw_artifact.fault_sites[n].kind == J::FSK_RAW_ACCESS;

        u64 recovery_gprs[31]{};
        recovery_gprs[native_gpr_pin_hreg[1]] = 0xa1b2c3d4u;
        for (size_t n = 0; raw_ok && n < 24; ++n) {
            const auto &marker = raw_artifact.fault_markers[n];
            const bool second_location = n == 1 || n == 15 || n == 16 ||
                                         n == 17 || n == 19 || n == 23;
            const uintptr_t expected_address = reinterpret_cast<uintptr_t>(
                memory.data() + (second_location ? 16 : 12));
            recovery_gprs[10] = expected_address;
            recovery_gprs[30] = expected_address;
            if (n == 3) recovery_gprs[11] = 0x436587a8u;
            if (n == 5) recovery_gprs[11] = 0x436587a7u;
            if (n == 7) recovery_gprs[11] = 0xa1b2c3d3u;
            if (n == 9) recovery_gprs[11] = 0xa1ffc3d3u;
            if (n == 11) recovery_gprs[11] = 0xa1b2c3d0u;
            if (n == 13) recovery_gprs[11] = 0xa1b23c2fu;
            host_fault::access decoded{};
            raw_ok = J::decode_memory_access(
                raw_artifact.memory_access_recipes[marker.access],
                recovery_gprs, nullptr, decoded) &&
                decoded.address == expected_address && decoded.size == 4 &&
                decoded.store == (n < 2 || (n >= 3 && n <= 13 && (n & 1)));
            if (raw_ok && n == 0)
                raw_ok = decoded.bytes[0] == 0xd4 && decoded.bytes[1] == 0xc3 &&
                         decoded.bytes[2] == 0xb2 && decoded.bytes[3] == 0xa1;
            if (raw_ok && n == 1)
                raw_ok = decoded.bytes[0] == 0xdf && decoded.bytes[1] == 0x9b &&
                         decoded.bytes[2] == 0x57 && decoded.bytes[3] == 0x13;
            if (raw_ok && n == 3)
                raw_ok = decoded.bytes[0] == 0xa8 && decoded.bytes[1] == 0x87 &&
                         decoded.bytes[2] == 0x65 && decoded.bytes[3] == 0x43;
            if (raw_ok && n == 5)
                raw_ok = decoded.bytes[0] == 0xa7 && decoded.bytes[1] == 0x87 &&
                         decoded.bytes[2] == 0x65 && decoded.bytes[3] == 0x43;
            if (raw_ok && n == 7)
                raw_ok = decoded.bytes[0] == 0xd3 && decoded.bytes[1] == 0xc3 &&
                         decoded.bytes[2] == 0xb2 && decoded.bytes[3] == 0xa1;
            if (raw_ok && n == 9)
                raw_ok = decoded.bytes[0] == 0xd3 && decoded.bytes[1] == 0xc3 &&
                         decoded.bytes[2] == 0xff && decoded.bytes[3] == 0xa1;
            if (raw_ok && n == 11)
                raw_ok = decoded.bytes[0] == 0xd0 && decoded.bytes[1] == 0xc3 &&
                         decoded.bytes[2] == 0xb2 && decoded.bytes[3] == 0xa1;
            if (raw_ok && n == 13)
                raw_ok = decoded.bytes[0] == 0x2f && decoded.bytes[1] == 0x3c &&
                         decoded.bytes[2] == 0xb2 && decoded.bytes[3] == 0xa1;
        }

        native_host_dispatch_aperture = saved_dispatch_aperture;
        native_host_dispatch_forced_boundary = saved_forced_boundary;
        host_mmu_window = saved_read_window;
        host_mmu_write_window = saved_write_window;
        cached_chain_master_cycles = saved_master_pointer;
        cached_chain_deadline = saved_deadline;
        cycles = saved_cycles;
        native_clock_bias = saved_bias;
        regs.EIP = saved_eip;
        d.access_cpl = saved_access_cpl;
        std::memcpy(reinterpret_cast<u8 *>(this) + st->layout.d_reset,
                    &saved_decode_reset, sizeof(saved_decode_reset));
    }
    decoded_block direct_owner;
    direct_owner.valid = true;
    direct_owner.cells.resize(3);
    direct_owner.cells[0] = raw_owner.cells[8];
    direct_owner.cells[0].pc_offset = 0;
    direct_owner.cells[1] = raw_owner.cells[15];
    direct_owner.cells[1].pc_offset = 3;
    direct_owner.instruction_count = 2;
    direct_owner.mode = raw_owner.mode;
    direct_owner.byte_span = 6;
    direct_owner.start_linear = 0x5000;
    direct_owner.physical_start = 0x6000;
    direct_owner.code_hash = raw_owner.code_hash + 1;
    typename J::native_family direct_family;
    direct_family.key = logical_key_of(direct_owner);
    direct_family.compiled_linear = direct_owner.start_linear;
    direct_owner.native_family = &direct_family;
    typename J::native_block direct_artifact;
    direct_artifact.key = direct_family.key;
    direct_artifact.family = &direct_family;
    direct_artifact.icount = 2;
    direct_artifact.cells = direct_owner.cells;
    direct_artifact.modeled_sum = 6;
    direct_artifact.dbg_eip = direct_owner.start_linear;
    const u64 direct_capabilities = NSM_CS4G | (NSM_FLAT0 << SEG_CS) | NSM_AC_OFF |
        (NSM_FLAT0 << SEG_DS) | NSM_EL1_DIRECT;
    direct_artifact.snap_mask = direct_capabilities;
    native_ci::sequence direct_image;
    st->el1_direct_read = true;
    bool direct_ok = J::build_baseline_register_image(
        direct_artifact, direct_image, error, st.get()) &&
        direct_artifact.required_mask == direct_capabilities &&
        direct_image.bodies().size() == 2 &&
        direct_image.recovery_sites().size() == 2;
    if (direct_ok) {
        for (size_t n = 0; direct_ok && n < 2; ++n) {
            const auto &site = direct_image.recovery_sites()[n];
            direct_ok = site.cell == n &&
                site.access == native_ci::fault_access::load &&
                site.first_visible_mutation > site.offset &&
                site.offset >= sizeof(u32) &&
                native_ci::read_word(
                    direct_image.bytes().data() + site.offset - sizeof(u32)) ==
                    0x2a0903eau; // mov w10,w9
        }
    }
    st->el1_direct_read = saved_el1_direct_read;

    const auto saved_branch_aperture = native_host_dispatch_aperture;
    const auto saved_branch_forced = native_host_dispatch_forced_boundary;
    auto *const saved_branch_master = cached_chain_master_cycles;
    const u64 saved_branch_deadline = cached_chain_deadline;
    const u64 saved_branch_cycles = cycles;
    const u64 saved_branch_bias = native_clock_bias;
    const u32 saved_branch_eip = regs.EIP;
    const u16 saved_branch_aux = regs.F.PA;
    const i8 saved_branch_cpl = d.access_cpl;
    const bool saved_branch_virtual_end = virtual_end();
    u64 saved_branch_reset{};
    std::memcpy(&saved_branch_reset,
                reinterpret_cast<const u8 *>(this) + st->layout.d_reset,
                sizeof(saved_branch_reset));
    const u32 exit_words[]{0xd61f01c0u}; // br x14
    void *const branch_exit = _MIR_publish_thunk(
        mc, reinterpret_cast<const u8 *>(exit_words), sizeof(exit_words));
    std::vector<void *> branch_aperture(0x10000);
    u64 branch_master{};
    native_host_dispatch_aperture = branch_aperture.data();
    native_host_dispatch_forced_boundary = branch_exit;
    cached_chain_master_cycles = &branch_master;
    cached_chain_deadline = 1000;

    const auto condition_true = [](u8 cc, u64 nzcv, u64 aux) {
        const bool n = nzcv & 0x80000000u;
        const bool z = nzcv & 0x40000000u;
        const bool c = nzcv & 0x20000000u;
        const bool v = nzcv & 0x10000000u;
        const bool p = !__builtin_parity(static_cast<u8>(aux));
        switch (cc & 15) {
            case 0x0: return v;
            case 0x1: return !v;
            case 0x2: return c;
            case 0x3: return !c;
            case 0x4: return z;
            case 0x5: return !z;
            case 0x6: return c || z;
            case 0x7: return !c && !z;
            case 0x8: return n;
            case 0x9: return !n;
            case 0xa: return p;
            case 0xb: return !p;
            case 0xc: return n != v;
            case 0xd: return n == v;
            case 0xe: return z || n != v;
            default: return !z && n == v;
        }
    };
    const auto execute_branch = [&](void *entry, u32 start, u32 expected_eip,
                                    u64 packed, u64 aux) {
        cycles = 10;
        branch_master = 20;
        regs.EIP = start;
        regs.F.PA = static_cast<u16>(aux);
        d.access_cpl = -1;
        virtual_end() = false;
        native_clock_bias = cycles - branch_master;
        register i64 budget asm(X86_JIT_HR_BUDGET) =
            static_cast<i64>(branch_master - cached_chain_deadline);
        register u64 g0 asm(X86_JIT_HR_G0) = 0x11111111u;
        register u64 g1 asm(X86_JIT_HR_G1) = 0x22222222u;
        register u64 g2 asm(X86_JIT_HR_G2) = 0x33333333u;
        register u64 g3 asm(X86_JIT_HR_G3) = 0x44444444u;
        register u64 g4 asm(X86_JIT_HR_G4) = 0x55555555u;
        register u64 g5 asm(X86_JIT_HR_G5) = 0x66666666u;
        register u64 g6 asm(X86_JIT_HR_G6) = 0x77777777u;
        register u64 g7 asm(X86_JIT_HR_G7) = 0x88888888u;
        register u64 nzcv asm("x6") = packed;
        register u64 resident_aux asm("x12") = aux;
        register u64 source asm(X86_JIT_HR_SOURCE) = 0x12345678u;
        register void *ret asm(X86_JIT_HR_RET) = nullptr;
        register void *target asm("x8") = entry;
        register core *fixed_cpu asm(X86_JIT_HR_CPU) = this;
        register void *continuation asm("x14");
#if X86_JIT_PC_RESIDENT
        register u64 guest_pc asm(X86_JIT_HR_PC) = start;
        asm volatile("adr x14,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                       "+r"(ret), "+r"(source), "+r"(resident_aux),
                       "+r"(guest_pc), "+r"(nzcv), "+r"(budget),
                       "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                       "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        const bool pc_ok = guest_pc == expected_eip;
#else
        asm volatile("adr x14,1f\n\tbr x8\n1:"
                     : "=r"(continuation), "+r"(target), "+r"(fixed_cpu),
                       "+r"(ret), "+r"(source), "+r"(resident_aux),
                       "+r"(nzcv), "+r"(budget),
                       "+r"(g0), "+r"(g1), "+r"(g2), "+r"(g3),
                       "+r"(g4), "+r"(g5), "+r"(g6), "+r"(g7)
                     : : "x9", "x10", "x11", "x30", "cc", "memory");
        const bool pc_ok = regs.EIP == expected_eip;
#endif
        return pc_ok && g0 == 0x11111111u && nzcv == packed &&
               resident_aux == aux && budget == 20 + 1 - 1000 &&
               cycles == 10 && branch_master == 20 && d.access_cpl == -1 &&
               !virtual_end();
    };

    bool branch_ok = branch_exit != nullptr;
    for (u8 cc = 0; branch_ok && cc < 16; ++cc) {
        decoded_block branch_owner;
        branch_owner.valid = true;
        branch_owner.cells.resize(2);
        const bool near_form = cc & 1;
        branch_owner.cells[0].opcode = near_form ? 0x0f : static_cast<u8>(0x70 | cc);
        branch_owner.cells[0].opcode2 = near_form ? static_cast<u8>(0x80 | cc) : 0;
        branch_owner.cells[0].osize32 = true;
        branch_owner.cells[0].immediate_count = 1;
        branch_owner.cells[0].immediate0 = near_form ? 0x0a : 0x0e;
        branch_owner.cells[0].modeled_cycles = 1;
        branch_owner.cells[0].length = near_form ? 6 : 2;
        branch_owner.instruction_count = 1;
        branch_owner.mode = 0x19u;
        branch_owner.byte_span = branch_owner.cells[0].length;
        branch_owner.start_linear = 0x7000u + static_cast<u32>(cc) * 0x100u;
        branch_owner.physical_start = 0x17000u + static_cast<u32>(cc) * 0x100u;
        branch_owner.code_hash = 0xabcdef0000000000ull + cc;
        typename J::native_family branch_family;
        branch_family.key = logical_key_of(branch_owner);
        branch_family.compiled_linear = branch_owner.start_linear;
        branch_owner.native_family = &branch_family;
        typename J::native_block branch_artifact;
        branch_artifact.key = branch_family.key;
        branch_artifact.family = &branch_family;
        branch_artifact.icount = 1;
        branch_artifact.cells = branch_owner.cells;
        branch_artifact.modeled_sum = 1;
        branch_artifact.dbg_eip = branch_owner.start_linear;
        branch_artifact.snap_mask = NSM_CS4G | (NSM_FLAT0 << SEG_CS);
        native_ci::sequence branch_image;
        branch_ok = J::build_baseline_register_image(
            branch_artifact, branch_image, error, st.get()) &&
            branch_artifact.required_mask == (NSM_CS4G | (NSM_FLAT0 << SEG_CS)) &&
            J::publish_baseline_image(mc, st.get(), 0, branch_artifact,
                                      branch_owner, branch_image, error);
        const u32 fallthrough = branch_owner.start_linear + branch_owner.cells[0].length;
        const u32 taken = branch_owner.start_linear + 0x10;
        branch_aperture[fallthrough] = branch_exit;
        branch_aperture[taken] = branch_exit;
        for (u32 flags = 0; branch_ok && flags < 16; ++flags) {
            const u64 packed = ((flags & 8u) ? 0x80000000u : 0) |
                               ((flags & 4u) ? 0x40000000u : 0) |
                               ((flags & 2u) ? 0x20000000u : 0) |
                               ((flags & 1u) ? 0x10000000u : 0);
            for (u64 byte : {0ull, 1ull}) {
                const u64 aux = 0x100u | byte;
                const u32 expected = condition_true(cc, packed, aux)
                    ? taken : fallthrough;
                branch_ok = execute_branch(branch_artifact.machine_code,
                                            branch_owner.start_linear,
                                            expected, packed, aux);
                if (!branch_ok) break;
            }
        }
        branch_aperture[fallthrough] = nullptr;
        branch_aperture[taken] = nullptr;
    }

    for (u32 near_form = 0; branch_ok && near_form < 2; ++near_form) {
        decoded_block jump_owner;
        jump_owner.valid = true;
        jump_owner.cells.resize(2);
        jump_owner.cells[0].opcode = near_form ? 0xe9 : 0xeb;
        jump_owner.cells[0].osize32 = true;
        jump_owner.cells[0].immediate_count = 1;
        jump_owner.cells[0].immediate0 = near_form ? 0xffffffe0u : 0xf0u;
        jump_owner.cells[0].modeled_cycles = 1;
        jump_owner.cells[0].length = near_form ? 5 : 2;
        jump_owner.instruction_count = 1;
        jump_owner.mode = 0x19u;
        jump_owner.byte_span = jump_owner.cells[0].length;
        jump_owner.start_linear = 0x6000u + near_form * 0x200u;
        jump_owner.physical_start = 0x16000u + near_form * 0x200u;
        jump_owner.code_hash = 0x1234567800000000ull + near_form;
        typename J::native_family jump_family;
        jump_family.key = logical_key_of(jump_owner);
        jump_family.compiled_linear = jump_owner.start_linear;
        jump_owner.native_family = &jump_family;
        typename J::native_block jump_artifact;
        jump_artifact.key = jump_family.key;
        jump_artifact.family = &jump_family;
        jump_artifact.icount = 1;
        jump_artifact.cells = jump_owner.cells;
        jump_artifact.modeled_sum = 1;
        jump_artifact.dbg_eip = jump_owner.start_linear;
        jump_artifact.snap_mask = NSM_CS4G | (NSM_FLAT0 << SEG_CS);
        native_ci::sequence jump_image;
        branch_ok = J::build_baseline_register_image(
            jump_artifact, jump_image, error, st.get()) &&
            J::publish_baseline_image(mc, st.get(), 0, jump_artifact,
                                      jump_owner, jump_image, error);
        const u32 target_eip = jump_owner.start_linear + jump_owner.cells[0].length +
            (near_form ? static_cast<u32>(static_cast<i32>(0xffffffe0u))
                       : static_cast<u32>(static_cast<i8>(0xf0u)));
        branch_aperture[target_eip] = branch_exit;
        branch_ok = branch_ok && execute_branch(jump_artifact.machine_code,
                                                jump_owner.start_linear,
                                                target_eip, 0xa0000000u, 0x155u);
        branch_aperture[target_eip] = nullptr;
    }

    native_host_dispatch_aperture = saved_branch_aperture;
    native_host_dispatch_forced_boundary = saved_branch_forced;
    cached_chain_master_cycles = saved_branch_master;
    cached_chain_deadline = saved_branch_deadline;
    cycles = saved_branch_cycles;
    native_clock_bias = saved_branch_bias;
    regs.EIP = saved_branch_eip;
    regs.F.PA = saved_branch_aux;
    d.access_cpl = saved_branch_cpl;
    virtual_end() = saved_branch_virtual_end;
    std::memcpy(reinterpret_cast<u8 *>(this) + st->layout.d_reset,
                &saved_branch_reset, sizeof(saved_branch_reset));

    ok &= raw_ok && direct_ok && branch_ok;
    if (!ok) std::fprintf(stderr,
                          "[baseline-register-test] raw=%u direct=%u branch=%u: %s\n",
                          raw_ok, direct_ok, branch_ok, error.c_str());
    MIR_gen_finish(mc);
    MIR_finish(mc);
    return ok;
#else
    return true;
#endif
    }
}

template<variants V>
bool core<V>::native_test_validation_landing_growth() {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return false;
    else {
    using J = x86_native_jit<V>;
    MIR_context_t mc = MIR_init2(nullptr, native_code::allocator());
    MIR_set_thunk_prefix(mc, 16, 16);
    decoded_block block;
    block.page_count = 2;
    const auto ci = &core::cached_block_validate_prefix_entry;
    auto *first = J::make_dispatch_validation_landing(mc, this, &block, ci);
    block.host_dispatch_validation_landing = first;
    const auto saved_small = native_host_dispatch_validation_handoff;
    const auto saved_many = native_host_dispatch_validation_many_handoff;
    const u32 small_code[] = {0xd2800050u, 0xd61f01e0u}; // x16=2; br x15
    const u32 many_code[] = {0xd2800070u, 0xd61f01e0u}; // x16=3; br x15
    native_host_dispatch_validation_handoff = _MIR_publish_thunk(
        mc, reinterpret_cast<const u8 *>(small_code), sizeof small_code);
    native_host_dispatch_validation_many_handoff = _MIR_publish_thunk(
        mc, reinterpret_cast<const u8 *>(many_code), sizeof many_code);
    const auto run = [&](void *entry) -> u64 {
        register void *input asm("x8") = entry;
        register void *cpu asm("x19") = this;
        register u64 result asm("x16");
        asm volatile("adr x15,1f\n\tbr x8\n1:"
                     : "+r"(input), "+r"(cpu), "=r"(result)
                     : : "x9", "x15", "x24", "cc", "memory");
        return result;
    };
    bool ok = first && run(first) == 2;
    block.page_count = 3;
    auto *grown = J::make_dispatch_validation_landing(mc, this, &block, ci);
    ok &= grown == first && run(first) == 3;
    ok &= *reinterpret_cast<decoded_block **>(static_cast<u8 *>(first) - 16) == &block;
    ok &= *reinterpret_cast<cached_insfunc *>(static_cast<u8 *>(first) - 8) == ci;
    ok &= J::make_dispatch_validation_landing(mc, this, &block, ci) == first && run(first) == 3;
    native_host_dispatch_validation_handoff = saved_small;
    native_host_dispatch_validation_many_handoff = saved_many;
    MIR_finish(mc);
    return ok;
    }
}
#endif
#endif

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
bool core<V>::native_test_promotion_owner_index() {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        typename J::native_family family{}, historical{};
        family.key.physical_start = 0xfffffff0u;
        family.key.mode = 0xfdu;
        family.compiled_linear = 0x13579bdfu;
        historical.key = family.key;
        historical.key.code_hash = 1;
        historical.compiled_linear = family.compiled_linear;
        const u64 key = persistent_block_key(
            family.key.physical_start, family.compiled_linear, family.key.mode, 0);
        const u64 unrelated_key = persistent_block_key(
            family.key.physical_start - 1, family.compiled_linear, family.key.mode, 0);
        std::array<decoded_block, 5> owners{};
        for (auto &owner : owners) {
            owner.valid = true;
            owner.native_family = &family;
        }
        owners[2].native_family = &historical;
        owners[2].code_hash = historical.key.code_hash;
        owners[3].valid = false;
        persistent_index.emplace(key, &owners[0]);
        persistent_index.emplace(key, &owners[1]);
        persistent_index.emplace(key, &owners[2]);
        persistent_index.emplace(key, &owners[3]);
        persistent_index.emplace(unrelated_key, &owners[4]);

        std::array<u32, 5> visits{};
        J::for_each_decoded_owner(*this, family, [&](decoded_block &owner) {
            for (size_t n = 0; n < owners.size(); ++n)
                if (&owner == &owners[n]) ++visits[n];
        });
        for (size_t n = 0; n < owners.size(); ++n) {
            const u64 owner_key = n == 4 ? unrelated_key : key;
            auto [first, last] = persistent_index.equal_range(owner_key);
            for (auto it = first; it != last; ++it)
                if (it->second == &owners[n]) {
                    persistent_index.erase(it);
                    break;
                }
        }
        return visits == std::array<u32, 5>{1, 1, 0, 0, 0};
    }
#endif
    return true;
}

template<variants V>
u32 core<V>::native_test_deferred_upgrade_bind() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->tiered_compilation || native_executing) return 2;
        typename J::native_block *next = nullptr;
        for (auto *candidate = st->upgrade_ready.load(std::memory_order_acquire);
             candidate; candidate = candidate->ready_next) {
            auto *base = candidate->upgrade_from;
            if (candidate->async_state.load(std::memory_order_acquire) != 2 || !base ||
                !candidate->code_context) continue;
            auto *owner = __atomic_load_n(&base->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
            if (owner) {
                next = candidate;
                break;
            }
        }
        if (!next) return 0;
        auto *base = next->upgrade_from;
        auto *owner = __atomic_load_n(&base->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
        auto &context_mutex = st->code_context_mutex[next->code_context];
        if (!g_work_pool.active()) return 2;
        {
            std::lock_guard context_lock(context_mutex);
            J::initialize_dispatch_prefix(
                st->worker_ctx[next->code_context - 1], next->async_entry, nullptr,
                &core::cached_block_native_prefix_entry);
        }
        std::atomic<bool> held{false}, release{false}, done{false};
        g_work_pool.submit_low([&](i32) {
            {
                std::unique_lock context_lock(context_mutex);
                held.store(true, std::memory_order_release);
                while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
            }
            done.store(true, std::memory_order_release);
        });
        while (!held.load(std::memory_order_acquire)) std::this_thread::yield();
        const u64 adopted_before = st->upgrades_adopted;
        const size_t fault_sites_before = st->fault_sites_published;
        native_service_compilation();
        u32 queued = 0;
        for (auto *candidate = st->upgrade_ready.load(std::memory_order_acquire);
             candidate; candidate = candidate->ready_next)
            queued += candidate == next;
        const bool deferred = queued == 1 &&
            base->optimized.get() == next && base->state == 1 && next->state == 0 &&
            next->async_state.load(std::memory_order_acquire) == 2 &&
            st->upgrades_adopted == adopted_before && st->fault_sites_published == fault_sites_before &&
            owner->native == base;
        release.store(true, std::memory_order_release);
        while (!done.load(std::memory_order_acquire)) std::this_thread::yield();
        if (!deferred) return 2;
        native_service_compilation();
        auto **prefix_owner = reinterpret_cast<void **>(
            static_cast<u8 *>(next->async_entry) - 16);
        cached_insfunc prefix_ci{};
        memcpy(&prefix_ci, static_cast<const u8 *>(next->async_entry) - 8,
               sizeof(prefix_ci));
        u32 remaining = 0;
        for (auto *candidate = st->upgrade_ready.load(std::memory_order_acquire);
             candidate; candidate = candidate->ready_next)
            remaining += candidate == next;
        return !remaining && next->state == 1 &&
               next->async_state.load(std::memory_order_acquire) == 0 &&
               st->upgrades_adopted == adopted_before + 1 && owner->native == next &&
               __atomic_load_n(prefix_owner, __ATOMIC_ACQUIRE) == owner &&
               prefix_ci == &core::cached_block_native_prefix_entry ? 1 : 2;
    }
    return 2;
}
#endif
