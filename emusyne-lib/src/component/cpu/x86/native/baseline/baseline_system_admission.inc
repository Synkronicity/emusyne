            } else if (layout && cell.opcode == 0x0f && !cell.has_lock && cell.has_modrm &&
                       ((cell.opcode2 == 0x00 && ((cell.modrm >> 3) & 7) <= 1) ||
                        (cell.opcode2 == 0x01 && ((cell.modrm >> 3) & 7) <= 4))) {
                // SLDT/STR, SGDT/SIDT, LGDT/LIDT and SMSW
                const u32 sub = (cell.modrm >> 3) & 7;
                const bool grp7 = cell.opcode2 == 0x01;
                const bool key_vm = (key_mode >> 2) & 1;
                const bool table = grp7 && sub <= 3;
                const bool load = table && sub >= 2;
                const bool a16 = !cell.ea.address32;
                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                std::vector<native_ci::parameter> offered;
                const auto offer = [&](u64 id, u64 value) {
                    if (std::none_of(offered.begin(), offered.end(),
                                     [&](const native_ci::parameter &p) { return p.id == id; }))
                        offered.push_back({id, value});
                };
                const auto ea = [&](bool write) {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool ignored_direct{};
                    if (!admit_raw_memory(write, segment, ignored_direct)) return false;
                    offer(baseline_template_library::P_DISPLACEMENT,
                          static_cast<u64>(static_cast<i64>(cell.ea.displacement)));
                    offer(write ? baseline_template_library::P_WRITE_WINDOW
                                : baseline_template_library::P_READ_WINDOW,
                          static_cast<u64>(write ? layout->hwrite : layout->hread));
                    if (has_base) offer(baseline_template_library::P_BASE,
                                        C::native_gpr_pin_hreg[cell.ea.base]);
                    if (has_index) offer(baseline_template_library::P_INDEX,
                                         C::native_gpr_pin_hreg[cell.ea.index]);
                    return true;
                };
                const native_ci::instruction_template *body{};
                if (load && key_pm && (key_cpl != 0 || key_vm)) {
                    appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
                } else if (table) {
                    const bool idt = sub & 1;
                    if (!ea(!load)) return false;
                    offer(baseline_template_library::P_TABLE_LIMIT,
                          static_cast<u64>(idt ? layout->idtr_limit : layout->gdtr_limit));
                    offer(baseline_template_library::P_TABLE_BASE,
                          static_cast<u64>(idt ? layout->idtr_base : layout->gdtr_base));
                    body = load ? &library.table_load[cell.osize32][a16][has_base][has_index]
                                                     [cell.ea.scale]
                                : &library.table_store[a16][has_base][has_index][cell.ea.scale];
                } else {
                    const bool smsw = grp7;
                    offer(baseline_template_library::P_SYS_FIELD, static_cast<u64>(
                        smsw ? layout->cr0 : sub == 0 ? layout->ldtr_sel : layout->tr_sel));
                    if (cell.ea.is_reg) {
                        // SMSW r32 takes CR0 whole; SLDT/STR r32 clear the high word on P6.
                        const bool wide = cell.osize32 && (smsw || C::traits::isa686);
                        offer(baseline_template_library::P_DESTINATION,
                              C::native_gpr_pin_hreg[cell.modrm & 7]);
                        body = &library.system_store_reg[smsw][wide];
                    } else {
                        if (!ea(true)) return false;
                        body = &library.system_store_mem[smsw][a16][has_base][has_index]
                                                        [cell.ea.scale];
                    }
                }
                if (body) {
                    std::vector<native_ci::parameter> bindings;
                    for (const auto &binding : offered)
                        if (body->has_parameter(binding.id)) bindings.push_back(binding);
                    appended = result.append(*body, bindings, error);
                }
            } else if (layout && cell.opcode == 0x0f && !cell.has_lock && cell.has_modrm &&
                       ((cell.opcode2 >= 0x20 && cell.opcode2 <= 0x23) ||
                        (cell.opcode2 == 0x01 && ((cell.modrm >> 3) & 7) >= 6))) {
                // MOV to/from CR and DR, LMSW and INVLPG
                const u32 sub = (cell.modrm >> 3) & 7;
                const u32 rm = cell.modrm & 7;
                const bool key_vm = (key_mode >> 2) & 1;
                if (key_pm && (key_cpl != 0 || key_vm)) {
                    appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
                } else {
                    std::vector<native_ci::parameter> offered;
                    u64 service{};
                    const native_ci::instruction_template *body{};
                    const auto cr_field = [&](u32 n) {
                        return static_cast<u64>(n == 0 ? layout->cr0 : n == 2 ? layout->cr2
                                                : n == 3                                      ? layout->cr3 : layout->cr4);
                    };
                    if (cell.opcode2 == 0x20 || cell.opcode2 == 0x21) {
                        offered.push_back({baseline_template_library::P_SYS_FIELD,
                            cell.opcode2 == 0x20 ? cr_field(sub)
                                                 : static_cast<u64>(layout->dr[sub])});
                        offered.push_back({baseline_template_library::P_DESTINATION,
                                           C::native_gpr_pin_hreg[rm]});
                        body = &library.system_store_reg[1][1];
                    } else if (cell.opcode2 == 0x22 || cell.opcode2 == 0x23) {
                        offered.push_back({baseline_template_library::P_SOURCE,
                                           C::native_gpr_pin_hreg[rm]});
                        const bool control = cell.opcode2 == 0x22;
                        if (control ? sub == 2 : (sub != 5 && sub != 7)) {
                            offered.push_back({baseline_template_library::P_SYS_FIELD,
                                control ? cr_field(2) : static_cast<u64>(layout->dr[sub])});
                            body = &library.system_load_reg;
                        } else if (control && sub == 0) {
                            offered.push_back({baseline_template_library::P_IMMEDIATE,
                                               u64{C::traits::cr0_mask}});
                            service = reinterpret_cast<u64>(&baseline_write_control<0>);
                            body = &library.system_service[1];
                        } else {
                            service = !control ? reinterpret_cast<u64>(&baseline_write_dr7)
                                : sub == 3     ? reinterpret_cast<u64>(&baseline_write_control<3>)
                                           : reinterpret_cast<u64>(&baseline_write_control<4>);
                            body = &library.system_service[2];
                        }
                    } else if (sub == 6) { // LMSW
                        service = reinterpret_cast<u64>(&baseline_mask_refresh);
                        offered.push_back({baseline_template_library::P_CR0,
                                           static_cast<u64>(layout->cr0)});
                        if (cell.ea.is_reg) {
                            offered.push_back({baseline_template_library::P_SOURCE,
                                               C::native_gpr_pin_hreg[rm]});
                            body = &library.lmsw_reg;
                        } else {
                            const u32 segment = cell.seg_override < 0
                                ? static_cast<u32>(cell.ea.default_seg)
                                : static_cast<u32>(cell.seg_override);
                            bool ignored_direct{};
                            if (!admit_raw_memory(false, segment, ignored_direct)) return false;
                            offered.push_back({baseline_template_library::P_READ_WINDOW,
                                               static_cast<u64>(layout->hread)});
                            body = &library.lmsw_mem[!cell.ea.address32]
                                                    [cell.ea.base != 0xff]
                                                    [cell.ea.index != 0xff][cell.ea.scale];
                        }
                    } else { // INVLPG m
                        const u32 segment = cell.seg_override < 0
                            ? static_cast<u32>(cell.ea.default_seg)
                            : static_cast<u32>(cell.seg_override);
                        const u64 flat = C::NSM_FLAT0 << segment;
                        if (segmented_cell) {
                            // Any segment: its base, never a limit.
                            offered.push_back({baseline_template_library::P_SEG_BASE,
                                static_cast<u64>(layout->segd + static_cast<i64>(segment) *
                                                 layout->segd_stride + layout->sg_base)});
                        } else if (!(artifact.snap_mask & flat)) {
                            error = "Copied INVLPG requires a flat segment";
                            return false;
                        } else {
                            artifact.required_mask |= flat;
                        }
                        service = reinterpret_cast<u64>(&baseline_invlpg);
                        body = &library.system_service_ea[!cell.ea.address32]
                                                         [cell.ea.base != 0xff]
                                                         [cell.ea.index != 0xff][cell.ea.scale];
                    }
                    if (!cell.ea.is_reg) {
                        offered.push_back({baseline_template_library::P_DISPLACEMENT,
                            static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                        if (cell.ea.base != 0xff)
                            offered.push_back({baseline_template_library::P_BASE,
                                               C::native_gpr_pin_hreg[cell.ea.base]});
                        if (cell.ea.index != 0xff)
                            offered.push_back({baseline_template_library::P_INDEX,
                                               C::native_gpr_pin_hreg[cell.ea.index]});
                    }
                    bind_exception_arm(offered, reinterpret_cast<u64>(&baseline_raise_fault<13>));
                    bind_service(offered, service);
                    offered.insert(offered.end(), {
                        {baseline_template_library::P_EXC_CELL,
                         reinterpret_cast<u64>(&artifact.cells[n])},
                        {baseline_template_library::P_REP_REWIND, cell_offset},
                        {baseline_template_library::P_REP_NEXT, next_offset},
                        {baseline_template_library::P_EIP_BASE, eip_base},
                        {baseline_template_library::P_GATE_CYCLES,
                         local_prefix + cell.modeled_cycles},
                        {baseline_template_library::P_VIRTUAL_END,
                         static_cast<u64>(layout->vbe)},
                        {baseline_template_library::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                        {baseline_template_library::P_MASK_REG,
                         baseline_host_register(X86_JIT_HR_MASK)}});
                    std::vector<native_ci::parameter> bindings;
                    for (const auto &binding : offered)
                        if (body->has_parameter(binding.id) &&
                            std::none_of(bindings.begin(), bindings.end(),
                                         [&](const native_ci::parameter &bound) {
                                             return bound.id == binding.id;
                                         }))
                            bindings.push_back(binding);
                    appended = result.append(*body, bindings, error);
                }
            } else if (layout && cell.opcode == 0x0f && cell.opcode2 == 0xff && !cell.has_lock &&
                       build_state) {
                const u32 flags = cell.immediate0;
                const u8 fn = static_cast<u8>(flags);
                if (flags & C::decoded_hypercall_two_byte_ud) {
                    appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<6>));
                } else {
                    native_hypercall_plan plan{};
                    const bool scalar =
                        (flags & (C::decoded_native_hypercall_interior |
                                  C::decoded_native_hypercall_terminal)) &&
                        build_state->native_hypercall_plan &&
                        build_state->native_hypercall_plan(fn, plan) && !plan.host_service;
                    native_ci::instruction_template combined;
                    const native_ci::instruction_template *body = &library.system_service_constant;
                    if (scalar) {
                        bool direct{};
                        const bool flat_ss = (artifact.snap_mask & (C::NSM_FLAT0 << SEG_SS)) != 0;
                        if (!admit_raw_memory(false, SEG_SS, direct, false, !flat_ss))
                            return false;
                        const i64 ss_base = flat_ss ? -1 : layout->segd +
                            static_cast<i64>(SEG_SS) * layout->segd_stride + layout->sg_base;
                        native_ci::instruction_template plan_body;
                        if (!build_hypercall_plan_body(plan_body, plan, C::native_gpr_pin_hreg[0],
                                                       C::native_gpr_pin_hreg[4], direct,
                                                       layout->hread,
                                                       layout->hypercall_acceleration, error,
                                                       ss_base) ||
                            !combined.define_wrapped(library.hypercall_head, plan_body, error))
                            return false;
                        body = &combined;
                    }
                    std::vector<native_ci::parameter> offered;
                    bind_service(offered, reinterpret_cast<u64>(&baseline_hypercall));
                    bind_clock(offered, true);
                    offered.insert(offered.end(), {
                        {baseline_template_library::P_IMMEDIATE, u64{fn}},
                        {baseline_template_library::P_HYPER_AREA,
                         static_cast<u64>(layout->hypercall_acceleration)},
                        {baseline_template_library::P_CALLSITE, cell_offset + cell.length - 3},
                        {baseline_template_library::P_CS_BASE, static_cast<u64>(
                             layout->segd + static_cast<i64>(SEG_CS) * layout->segd_stride +
                             layout->sg_base)},
                        {baseline_template_library::P_EXC_CELL,
                         reinterpret_cast<u64>(&artifact.cells[n])},
                        {baseline_template_library::P_EXC_PREFIX, local_prefix},
                        {baseline_template_library::P_REP_REWIND, cell_offset},
                        {baseline_template_library::P_REP_NEXT, next_offset},
                        {baseline_template_library::P_EIP_BASE, eip_base},
                        {baseline_template_library::P_GATE_CYCLES,
                         local_prefix + cell.modeled_cycles},
                        {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                        {baseline_template_library::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                        {baseline_template_library::P_MASK_REG,
                         baseline_host_register(X86_JIT_HR_MASK)}});
                    std::vector<native_ci::parameter> bindings;
                    for (const auto &binding : offered)
                        if (body->has_parameter(binding.id) &&
                            std::none_of(bindings.begin(), bindings.end(),
                                         [&](const native_ci::parameter &bound) {
                                             return bound.id == binding.id;
                                         }))
                            bindings.push_back(binding);
                    appended = result.append(*body, bindings, error);
                }
            } else if (layout && !cell.has_lock &&
                       ((cell.opcode == 0x0f && (cell.opcode2 == 0x34 || cell.opcode2 == 0x35)) ||
                        cell.opcode == 0x9a || cell.opcode == 0xea || cell.opcode == 0xca ||
                        cell.opcode == 0xcb || (cell.opcode >= 0xcc && cell.opcode <= 0xcf) ||
                        (cell.opcode == 0xf1 && C::traits::isa386) ||
                        (cell.opcode == 0xff && cell.has_modrm && !cell.ea.is_reg &&
                         (((cell.modrm >> 3) & 7) == 3 || ((cell.modrm >> 3) & 7) == 5)))) {
                // Far JMP/CALL/RET, IRET, INT n/INT3/INTO/INT1 and FF /3 /5
                const u16 code = cell.opcode == 0xff
                    ? static_cast<u16>(0x1ff0 | ((cell.modrm >> 3) & 7))
                    : cell.opcode == 0x0f ? static_cast<u16>(0x100 | cell.opcode2) : cell.opcode;
                u64 service{};
                switch (code) {
                    case 0x134: service = reinterpret_cast<u64>(&baseline_sysenter<false>); break;
                    case 0x135: service = reinterpret_cast<u64>(&baseline_sysenter<true>); break;
                    case 0x9a: service = reinterpret_cast<u64>(&baseline_far<0x9a>); break;
                    case 0xea: service = reinterpret_cast<u64>(&baseline_far<0xea>); break;
                    case 0xca: service = reinterpret_cast<u64>(&baseline_far<0xca>); break;
                    case 0xcb: service = reinterpret_cast<u64>(&baseline_far<0xcb>); break;
                    case 0xcc: service = reinterpret_cast<u64>(&baseline_far<0xcc>); break;
                    case 0xcd: service = reinterpret_cast<u64>(&baseline_far<0xcd>); break;
                    case 0xce: service = reinterpret_cast<u64>(&baseline_far<0xce>); break;
                    case 0xcf: service = reinterpret_cast<u64>(&baseline_far<0xcf>); break;
                    case 0xf1: service = reinterpret_cast<u64>(&baseline_far<0xf1>); break;
                    case 0x1ff3: service = reinterpret_cast<u64>(&baseline_far<0x1ff3>); break;
                    default: service = reinterpret_cast<u64>(&baseline_far<0x1ff5>); break;
                }
                std::vector<native_ci::parameter> offered;
                const native_ci::instruction_template *body{};
                const bool far_dynamic = build_state && build_state->dynamic_timing;
                if (cell.opcode == 0xff) {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(false, segment, direct)) return false;
                    offered.push_back({baseline_template_library::P_DISPLACEMENT,
                        static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                    offered.push_back({baseline_template_library::P_READ_WINDOW,
                                       static_cast<u64>(layout->hread)});
                    if (cell.ea.base != 0xff)
                        offered.push_back({baseline_template_library::P_BASE,
                                           C::native_gpr_pin_hreg[cell.ea.base]});
                    if (cell.ea.index != 0xff)
                        offered.push_back({baseline_template_library::P_INDEX,
                                           C::native_gpr_pin_hreg[cell.ea.index]});
                    body = &library.far_indirect[cell.osize32][direct][!cell.ea.address32]
                                                [cell.ea.base != 0xff][cell.ea.index != 0xff]
                                                [cell.ea.scale][far_dynamic];
                } else {
                    body = &library.far_control[cell.opcode == 0xce][far_dynamic];
                }
                bind_service(offered, service);
                bind_clock(offered, true);
                offered.insert(offered.end(), {
                    {baseline_template_library::P_EXC_CELL,
                     reinterpret_cast<u64>(&artifact.cells[n])},
                    {baseline_template_library::P_EXC_PREFIX, local_prefix},
                    {baseline_template_library::P_REP_REWIND, cell_offset},
                    {baseline_template_library::P_EIP_BASE, eip_base},
                    {baseline_template_library::P_EIP, static_cast<u64>(layout->eip)},
                    {baseline_template_library::P_GATE_CYCLES,
                     local_prefix + cell.modeled_cycles},
                    {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {baseline_template_library::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)},
                    {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {baseline_template_library::P_MASK_REG,
                     baseline_host_register(X86_JIT_HR_MASK)},
                    {baseline_template_library::P_CYCLES, static_cast<u64>(layout->cycles)},
                    {baseline_template_library::P_CLOCK_BIAS,
                     static_cast<u64>(layout->clock_bias)},
                    {baseline_template_library::P_DEADLINE, static_cast<u64>(layout->ccdl)},
                    {baseline_template_library::P_APERTURE,
                     static_cast<u64>(layout->host_dispatch_aperture)},
                    {baseline_template_library::P_LOOP_CS_BASE,
                     static_cast<u64>(layout->segd + SEG_CS * layout->segd_stride +
                                      layout->sg_base)}});
                append_sync_bindings(offered, *layout);
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body->has_parameter(binding.id) &&
                        std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == binding.id;
                                     }))
                        bindings.push_back(binding);
                appended = result.append(*body, bindings, error);
            } else if (layout && cell.opcode == 0x0f && !cell.has_lock && cell.has_modrm &&
                       ((cell.opcode2 == 0x00 && ((cell.modrm >> 3) & 7) >= 2 &&
                         ((cell.modrm >> 3) & 7) <= 5) ||
                        cell.opcode2 == 0x02 || cell.opcode2 == 0x03)) {
                // LLDT/LTR/VERR/VERW/LAR/LSL
                const u32 sub = (cell.modrm >> 3) & 7;
                if (cell.opcode2 == 0x00 && sub <= 3 && key_cpl != 0) {
                    appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
                } else {
                    const u64 service = cell.opcode2 == 0x02
                        ? reinterpret_cast<u64>(&baseline_descriptor<0x02, 0>)
                        : cell.opcode2 == 0x03
                        ? reinterpret_cast<u64>(&baseline_descriptor<0x03, 0>)
                        : sub == 2 ? reinterpret_cast<u64>(&baseline_descriptor<0x00, 2>)
                        : sub == 3 ? reinterpret_cast<u64>(&baseline_descriptor<0x00, 3>)
                        : sub == 4 ? reinterpret_cast<u64>(&baseline_descriptor<0x00, 4>)
                                   : reinterpret_cast<u64>(&baseline_descriptor<0x00, 5>);
                    std::vector<native_ci::parameter> offered;
                    const native_ci::instruction_template *body{};
                    if (cell.ea.is_reg) {
                        offered.push_back({baseline_template_library::P_SOURCE,
                                           C::native_gpr_pin_hreg[cell.modrm & 7]});
                        body = &library.system_service[2];
                    } else {
                        const u32 segment = cell.seg_override < 0
                            ? static_cast<u32>(cell.ea.default_seg)
                            : static_cast<u32>(cell.seg_override);
                        bool ignored_direct{};
                        if (!admit_raw_memory(false, segment, ignored_direct)) return false;
                        offered.push_back({baseline_template_library::P_DISPLACEMENT,
                            static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                        offered.push_back({baseline_template_library::P_READ_WINDOW,
                                           static_cast<u64>(layout->hread)});
                        if (cell.ea.base != 0xff)
                            offered.push_back({baseline_template_library::P_BASE,
                                               C::native_gpr_pin_hreg[cell.ea.base]});
                        if (cell.ea.index != 0xff)
                            offered.push_back({baseline_template_library::P_INDEX,
                                               C::native_gpr_pin_hreg[cell.ea.index]});
                        body = &library.system_service_word[!cell.ea.address32]
                                                           [cell.ea.base != 0xff]
                                                           [cell.ea.index != 0xff]
                                                           [cell.ea.scale];
                    }
                    bind_service(offered, service);
                    bind_clock(offered, true);
                    offered.insert(offered.end(), {
                        {baseline_template_library::P_EXC_CELL,
                         reinterpret_cast<u64>(&artifact.cells[n])},
                        {baseline_template_library::P_EXC_PREFIX, local_prefix},
                        {baseline_template_library::P_REP_REWIND, cell_offset},
                        {baseline_template_library::P_REP_NEXT, next_offset},
                        {baseline_template_library::P_EIP_BASE, eip_base},
                        {baseline_template_library::P_GATE_CYCLES,
                         local_prefix + cell.modeled_cycles},
                        {baseline_template_library::P_VIRTUAL_END,
                         static_cast<u64>(layout->vbe)},
                        {baseline_template_library::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                        {baseline_template_library::P_MASK_REG,
                         baseline_host_register(X86_JIT_HR_MASK)}});
                    std::vector<native_ci::parameter> bindings;
                    for (const auto &binding : offered)
                        if (body->has_parameter(binding.id) &&
                            std::none_of(bindings.begin(), bindings.end(),
                                         [&](const native_ci::parameter &bound) {
                                             return bound.id == binding.id;
                                         }))
                            bindings.push_back(binding);
                    appended = result.append(*body, bindings, error);
                }
            } else if (layout && cell.opcode == 0x9b && !cell.has_modrm && !cell.has_lock) {
                std::vector<native_ci::parameter> offered;
                bind_exception_arm(offered, reinterpret_cast<u64>(&baseline_raise_fault<7>));
                bind_service(offered, reinterpret_cast<u64>(&baseline_fpu_error));
                offered.insert(offered.end(), {
                    {baseline_template_library::P_CR0, static_cast<u64>(layout->cr0)},
                    {baseline_template_library::P_FSW, static_cast<u64>(layout->fsw)},
                    {baseline_template_library::P_EXC_CELL,
                     reinterpret_cast<u64>(&artifact.cells[n])},
                    {baseline_template_library::P_REP_REWIND, cell_offset},
                    {baseline_template_library::P_REP_NEXT, next_offset},
                    {baseline_template_library::P_EIP_BASE, eip_base},
                    {baseline_template_library::P_GATE_CYCLES,
                     local_prefix + cell.modeled_cycles},
                    {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {baseline_template_library::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)},
                    {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {baseline_template_library::P_MASK_REG,
                     baseline_host_register(X86_JIT_HR_MASK)}});
                const auto &body = library.fwait;
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body.has_parameter(binding.id) &&
                        std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == binding.id;
                                     }))
                        bindings.push_back(binding);
                appended = result.append(body, bindings, error);
            } else if (layout && cell.opcode == 0x0f && !cell.has_lock &&
                       (cell.opcode2 == 0x30 || cell.opcode2 == 0x32 || cell.opcode2 == 0x33)) {
                // WRMSR/RDMSR: CPL0 only in protected mode. RDPMC tests CR4.PCE.
                const bool key_vm = (key_mode >> 2) & 1;
                if (cell.opcode2 != 0x33 && key_pm && (key_cpl != 0 || key_vm)) {
                    appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
                } else {
                    const auto &body = library.system_service[0];
                    std::vector<native_ci::parameter> offered;
                    bind_service(offered, cell.opcode2 == 0x30
                        ? reinterpret_cast<u64>(&baseline_msr<true>)
                        : cell.opcode2 == 0x32 ? reinterpret_cast<u64>(&baseline_msr<false>)
                                               : reinterpret_cast<u64>(&baseline_rdpmc));
                    bind_clock(offered, true);
                    offered.insert(offered.end(), {
                        {baseline_template_library::P_EXC_CELL,
                         reinterpret_cast<u64>(&artifact.cells[n])},
                        {baseline_template_library::P_EXC_PREFIX, local_prefix},
                        {baseline_template_library::P_REP_REWIND, cell_offset},
                        {baseline_template_library::P_REP_NEXT, next_offset},
                        {baseline_template_library::P_EIP_BASE, eip_base},
                        {baseline_template_library::P_GATE_CYCLES,
                         local_prefix + cell.modeled_cycles},
                        {baseline_template_library::P_VIRTUAL_END,
                         static_cast<u64>(layout->vbe)},
                        {baseline_template_library::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                        {baseline_template_library::P_MASK_REG,
                         baseline_host_register(X86_JIT_HR_MASK)}});
                    std::vector<native_ci::parameter> bindings;
                    for (const auto &binding : offered)
                        if (body.has_parameter(binding.id) &&
                            std::none_of(bindings.begin(), bindings.end(),
                                         [&](const native_ci::parameter &bound) {
                                             return bound.id == binding.id;
                                         }))
                            bindings.push_back(binding);
                    appended = result.append(body, bindings, error);
                }
            } else if (layout && cell.opcode == 0x0f && cell.opcode2 == 0x31 &&
                       !cell.has_lock && build_state) {
                // RDTSC; CPL3 or V86 tests CR4.TSD.
                const bool check = key_cpl != 0;
                const u32 scaling = build_state->timestamp_rate_numerator ? 2u
                    : build_state->timestamp_tick_divisor != 1            ? 1u : 0u;
                const auto &body = build_state->dynamic_timing ? library.rdtsc_dynamic[check]
                                                              : library.rdtsc[check][scaling];
                std::vector<native_ci::parameter> offered;
                bind_exception_arm(offered, reinterpret_cast<u64>(&baseline_raise_fault<13>));
                offered.insert(offered.end(), {
                    {baseline_template_library::P_CR4, static_cast<u64>(layout->cr4)},
                    {baseline_template_library::P_ACCUMULATOR, C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_DIV_HIGH, C::native_gpr_pin_hreg[2]},
                    {baseline_template_library::P_TSC_OFFSET,
                     static_cast<u64>(layout->tsc_offset)},
                    {baseline_template_library::P_TSC_EPOCH_CYCLES,
                     static_cast<u64>(layout->timestamp_epoch_cycles)},
                    {baseline_template_library::P_TSC_EPOCH_VALUE,
                     static_cast<u64>(layout->timestamp_epoch_value)},
                    {baseline_template_library::P_TSC_DENOMINATOR,
                     static_cast<u64>(layout->timestamp_rate_denominator)},
                    {baseline_template_library::P_TSC_NUMERATOR,
                     u64{build_state->timestamp_rate_numerator}},
                    {baseline_template_library::P_TSC_DIVISOR,
                     u64{build_state->timestamp_tick_divisor}},
                    {baseline_template_library::P_DYNAMIC_COUNTER_START,
                     static_cast<u64>(layout->dynamic_tsc_counter_start)},
                    {baseline_template_library::P_DYNAMIC_TSC_BASE,
                     static_cast<u64>(layout->dynamic_tsc_base)},
                    {baseline_template_library::P_DYNAMIC_TSC_PER_TICK,
                     static_cast<u64>(layout->dynamic_tsc_per_tick)}});
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body.has_parameter(binding.id)) bindings.push_back(binding);
                appended = result.append(body, bindings, error);
            } else if (layout && cell.opcode == 0x0f && !cell.has_lock &&
                       (cell.opcode2 == 0x06 || cell.opcode2 == 0x08 || cell.opcode2 == 0x09) &&
                       key_pm && key_cpl != 0) {
                // CLTS/INVD/WBINVD above CPL0.
                appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
            } else if (layout && cell.opcode == 0x0f && cell.opcode2 == 0x06 && !cell.has_lock) {
                std::vector<native_ci::parameter> bindings;
                bind_service(bindings, reinterpret_cast<u64>(&baseline_mask_refresh));
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_CR0, static_cast<u64>(layout->cr0)},
                    {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {baseline_template_library::P_MASK_REG,
                     baseline_host_register(X86_JIT_HR_MASK)}});
                appended = result.append(library.clts, bindings, error);
