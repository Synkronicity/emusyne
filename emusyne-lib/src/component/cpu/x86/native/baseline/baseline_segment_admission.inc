            } else if (layout && baseline_segment_load_form(cell).form != segment_load_none) {
                const auto [segment, form] = baseline_segment_load_form(cell);
                const bool key_vm = key_pm && (key_mode & 4);
                const bool region = artifact.region != nullptr;
                const u32 shadow = form == segment_load_pointer || segment != SEG_SS ? 0u
                    : n + 1 < artifact.icount &&
                      (artifact.cells[n + 1].prefix_cycles & C::decoded_cell_shadow_successor)
                    ? 1u : 2u;
                if (shadow && region) {
                    error = "Copied MOV SS/POP SS inside a CFG region";
                    return false;
                }
                std::vector<native_ci::parameter> bindings;
                const u64 service =
                    segment == SEG_ES ? reinterpret_cast<u64>(&baseline_segment_load<SEG_ES>) :
                    segment == SEG_SS ? reinterpret_cast<u64>(&baseline_segment_load<SEG_SS>) :
                    segment == SEG_DS                                                                           ? reinterpret_cast<u64>(&baseline_segment_load<SEG_DS>) :
                    segment == SEG_FS                                                                           ? reinterpret_cast<u64>(&baseline_segment_load<SEG_FS>) :
                                        reinterpret_cast<u64>(&baseline_segment_load<SEG_GS>);
                bind_exception_arm(bindings, service, baseline_template_library::P_SERVICE);
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {baseline_template_library::P_MASK_REG,
                     baseline_host_register(X86_JIT_HR_MASK)},
                    {baseline_template_library::P_BUDGET_REG,
                     baseline_host_register(X86_JIT_HR_BUDGET)}});
                if (segment != SEG_SS && key_pm && !key_vm)
                    bindings.insert(bindings.end(), {
                        {baseline_template_library::P_GDTR_BASE,
                         static_cast<u64>(layout->gdtr_base)},
                        {baseline_template_library::P_GDTR_LIMIT,
                         static_cast<u64>(layout->gdtr_limit)},
                        {baseline_template_library::P_LDTR_BASE,
                         static_cast<u64>(layout->ldtr_base)},
                        {baseline_template_library::P_LDTR_LIMIT,
                         static_cast<u64>(layout->ldtr_limit)},
                        {baseline_template_library::P_TLB_POINTER, static_cast<u64>(
                             layout->native_pointer + NP_TLB * i64{sizeof(void *)})},
                        {baseline_template_library::P_TLB_STRIDE,
                         static_cast<u64>(layout->te_stride)},
                        {baseline_template_library::P_TE_TAG, static_cast<u64>(layout->te_tag)},
                        {baseline_template_library::P_TE_HOST, static_cast<u64>(layout->te_host)},
                        {baseline_template_library::P_KEY_CPL, key_cpl}});
                if (segment != SEG_SS) {
                    const i64 segd = layout->segd + static_cast<i64>(segment) * layout->segd_stride;
                    bindings.insert(bindings.end(), {
                        {baseline_template_library::P_SEGD, static_cast<u64>(segd)},
                        {baseline_template_library::P_SG_BASE, static_cast<u64>(layout->sg_base)},
                        {baseline_template_library::P_SG_LIMIT,
                         static_cast<u64>(layout->sg_limit)},
                        {baseline_template_library::P_SG_DB, static_cast<u64>(layout->sg_db)},
                        {baseline_template_library::P_SG_WR, static_cast<u64>(layout->sg_wr)},
                        {baseline_template_library::P_SG_ED, static_cast<u64>(layout->sg_ed)},
                        {baseline_template_library::P_SG_FLAT, static_cast<u64>(layout->sg_flat)},
                        {baseline_template_library::P_SG_FLATW,
                         static_cast<u64>(layout->sg_flatw)},
                        {baseline_template_library::P_SG_VALID,
                         static_cast<u64>(layout->sg_valid)},
                        {baseline_template_library::P_SG_PL, static_cast<u64>(layout->sg_pl)},
                        {baseline_template_library::P_SEGSEL,
                         static_cast<u64>(layout->segsel[segment])}});
                }
                if (shadow)
                    bindings.insert(bindings.end(), {
                        {baseline_template_library::P_INHIBIT,
                         static_cast<u64>(layout->interrupt_inhibit)},
                        {baseline_template_library::P_OWNER_REQUIRED,
                         reinterpret_cast<u64>(&artifact.baseline_required_mask)}});
                if (shadow == 1) {
                    u64 through{};
                    for (u32 i = 0; i <= n; ++i) through += artifact.cells[i].modeled_cycles;
                    bindings.insert(bindings.end(), {
                        {baseline_template_library::P_GATE_EIP, next_offset},
                        {baseline_template_library::P_GATE_CYCLES, through},
                        {baseline_template_library::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                        {baseline_template_library::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                        {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                        {baseline_template_library::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {baseline_template_library::P_RETURN_REG,
                         baseline_host_register(X86_JIT_HR_RET)}});
                }
                const u32 template_form = segment == SEG_SS ? shadow
                                        : !key_pm                               ? 3u : key_vm                                ? 4u : 0u;
                if (form == segment_load_pop) {
                    if (!admit_raw_stack(false)) return false;
                    bindings.insert(bindings.end(), {
                        {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                        {baseline_template_library::P_READ_WINDOW,
                         static_cast<u64>(layout->hread)}});
                    appended = result.append(
                        library.segment_pop[template_form][region][cell.osize32],
                        bindings, error);
                } else if (form == segment_load_move && cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(library.segment_load_reg[template_form][region],
                                             bindings, error);
                } else {
                    const u32 source = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(false, source, direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    bindings.push_back({baseline_template_library::P_DISPLACEMENT,
                                        static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                    if (has_base) bindings.push_back({baseline_template_library::P_BASE,
                                                      C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index) bindings.push_back({baseline_template_library::P_INDEX,
                                                       C::native_gpr_pin_hreg[cell.ea.index]});
                    if (!direct) bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                                     static_cast<u64>(layout->hread)});
                    if (form == segment_load_move) {
                        appended = result.append(
                            library.segment_load_mem[template_form][region][direct]
                                                    [!cell.ea.address32][has_base][has_index]
                                                    [cell.ea.scale],
                            bindings, error);
                    } else {
                        bindings.push_back({baseline_template_library::P_DESTINATION,
                                            C::native_gpr_pin_hreg[(cell.modrm >> 3) & 7]});
                        appended = result.append(
                            library.segment_pointer[segment == SEG_SS ? 1 : !key_pm ? 2
                                                    : key_vm                                        ? 3 : 0][region][cell.osize32]
                                                   [direct][!cell.ea.address32][has_base]
                                                   [has_index][cell.ea.scale],
                            bindings, error);
                    }
                }
            } else if (cell.opcode == 0x8c && cell.has_modrm && cell.has_ea &&
                       ((cell.modrm >> 3) & 7) < 6 && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                const u32 selector = (cell.modrm >> 3) & 7;
                if (cell.ea.is_reg) {
                    const std::array bindings{
                        native_ci::parameter{
                            baseline_template_library::P_SEGMENT_SELECTOR,
                            static_cast<u64>(layout->segsel[selector])},
                        native_ci::parameter{
                            baseline_template_library::P_DESTINATION,
                            C::native_gpr_pin_hreg[cell.modrm & 7]}};
                    appended = result.append(
                        library.mov_segment_reg[cell.osize32], bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool ignored_direct{};
                    if (!admit_raw_memory(true, segment, ignored_direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    std::vector<native_ci::parameter> bindings{
                        {baseline_template_library::P_DISPLACEMENT,
                         static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                        {baseline_template_library::P_SEGMENT_SELECTOR,
                         static_cast<u64>(layout->segsel[selector])},
                        {baseline_template_library::P_WRITE_WINDOW,
                         static_cast<u64>(layout->hwrite)}};
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                                            C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(
                        library.mov_segment_store[!cell.ea.address32]
                                                  [has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
