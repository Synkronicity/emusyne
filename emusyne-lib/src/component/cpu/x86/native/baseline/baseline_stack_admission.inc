            } else if (((cell.opcode >= 0x50 && cell.opcode <= 0x57 &&
                          !cell.immediate_count) ||
                         ((cell.opcode == 0x68 || cell.opcode == 0x6a) &&
                          cell.immediate_count == 1)) &&
                       cell.osize32 && !cell.has_modrm &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK,
                     C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                if (cell.opcode >= 0x50 && cell.opcode <= 0x57) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.opcode & 7]});
                    appended = result.append(library.push32_reg, bindings, error);
                } else {
                    const u64 value = cell.opcode == 0x6a
                        ? static_cast<u64>(static_cast<i64>(
                              static_cast<i32>(static_cast<i8>(cell.immediate0))))
                        : cell.immediate0;
                    bindings.push_back({baseline_template_library::P_IMMEDIATE, value});
                    appended = result.append(library.push32_imm, bindings, error);
                }
            } else if (cell.opcode >= 0x58 && cell.opcode <= 0x5f &&
                       cell.osize32 && !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_STACK,
                                         C::native_gpr_pin_hreg[4]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[cell.opcode & 7]},
                    native_ci::parameter{baseline_template_library::P_READ_WINDOW,
                                         static_cast<u64>(layout->hread)}};
                appended = result.append(library.pop32_reg, bindings, error);
            } else if (cell.opcode == 0xc9 && cell.osize32 &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_BASE,
                                         C::native_gpr_pin_hreg[5]},
                    native_ci::parameter{baseline_template_library::P_STACK,
                                         C::native_gpr_pin_hreg[4]},
                    native_ci::parameter{baseline_template_library::P_READ_WINDOW,
                                         static_cast<u64>(layout->hread)}};
                appended = result.append(library.leave32, bindings, error);
            } else if (cell.opcode == 0xe8 && cell.osize32 &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK,
                     C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                bind_branch(bindings, baseline_template_library::P_FALLTHROUGH, next_offset,
                            false, true);
                bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET,
                            next_offset + static_cast<u32>(static_cast<i32>(cell.immediate0)),
                            true, true);
                appended = result.append(library.call32_rel, bindings, error);
                terminal_eip_written = terminal_eip_written || appended;
            } else if ((cell.opcode == 0xc2 || cell.opcode == 0xc3) &&
                       cell.osize32 && !cell.has_modrm &&
                       ((cell.opcode == 0xc2 && cell.immediate_count == 1) ||
                        (cell.opcode == 0xc3 && !cell.immediate_count)) &&
                       (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK,
                     C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_READ_WINDOW,
                     static_cast<u64>(layout->hread)},
                    {baseline_template_library::P_IMMEDIATE,
                     4u + (cell.opcode == 0xc2
                         ? static_cast<u32>(static_cast<u16>(cell.immediate0)) : 0u)}};
                appended = result.append(library.ret32, bindings, error);
                terminal_eip_written = terminal_eip_written || appended;
            } else if ((cell.opcode == 0x06 || cell.opcode == 0x0e ||
                       cell.opcode == 0x16 || cell.opcode == 0x1e ||
                       (cell.opcode == 0x0f &&
                        (cell.opcode2 == 0xa0 || cell.opcode2 == 0xa8))) &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(true)) return false;
                const u32 segment = cell.opcode == 0x0f
                    ? (cell.opcode2 == 0xa0 ? SEG_FS : SEG_GS)
                    : ((cell.opcode >> 3) & 3);
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_STACK,
                                         C::native_gpr_pin_hreg[4]},
                    native_ci::parameter{baseline_template_library::P_WRITE_WINDOW,
                                         static_cast<u64>(layout->hwrite)},
                    native_ci::parameter{baseline_template_library::P_SEGMENT_SELECTOR,
                                         static_cast<u64>(layout->segsel[segment])}};
                appended = result.append(library.push_segment[cell.osize32],
                                         bindings, error);
            } else if (((cell.opcode >= 0x50 && cell.opcode <= 0x57) ||
                        cell.opcode == 0x68 || cell.opcode == 0x6a) &&
                       !cell.osize32 && !cell.has_modrm && !cell.has_lock &&
                       !cell.rep && ((cell.opcode >= 0x50 && cell.opcode <= 0x57)
                           ? !cell.immediate_count : cell.immediate_count == 1)) {
                if (!admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                if (cell.opcode >= 0x50 && cell.opcode <= 0x57) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.opcode & 7]});
                    appended = result.append(library.push16_reg, bindings, error);
                } else {
                    const u16 value = cell.opcode == 0x6a
                        ? static_cast<u16>(static_cast<i16>(static_cast<i8>(cell.immediate0)))
                        : static_cast<u16>(cell.immediate0);
                    bindings.push_back({baseline_template_library::P_IMMEDIATE, value});
                    appended = result.append(library.push16_imm, bindings, error);
                }
            } else if (cell.opcode >= 0x58 && cell.opcode <= 0x5f &&
                       !cell.osize32 && !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_STACK,
                                         C::native_gpr_pin_hreg[4]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[cell.opcode & 7]},
                    native_ci::parameter{baseline_template_library::P_READ_WINDOW,
                                         static_cast<u64>(layout->hread)}};
                appended = result.append(library.pop16_reg, bindings, error);
            } else if (cell.opcode == 0xc9 && !cell.osize32 &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[5]},
                    native_ci::parameter{baseline_template_library::P_BASE,
                                         C::native_gpr_pin_hreg[5]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[4]},
                    native_ci::parameter{baseline_template_library::P_READ_WINDOW,
                                         static_cast<u64>(layout->hread)}};
                appended = result.append(library.leave16, bindings, error);
            } else if (cell.opcode == 0xe8 && !cell.osize32 &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                bind_branch(bindings, baseline_template_library::P_FALLTHROUGH, next_offset,
                            false, false);
                bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET,
                            next_offset + static_cast<u32>(static_cast<i32>(
                                static_cast<i16>(cell.immediate0))), true, false);
                appended = result.append(library.call16_rel, bindings, error);
                terminal_eip_written = terminal_eip_written || appended;
            } else if ((cell.opcode == 0xc2 || cell.opcode == 0xc3) &&
                       !cell.osize32 && !cell.has_modrm &&
                       ((cell.opcode == 0xc2 && cell.immediate_count == 1) ||
                        (cell.opcode == 0xc3 && !cell.immediate_count)) &&
                       (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_READ_WINDOW,
                     static_cast<u64>(layout->hread)},
                    {baseline_template_library::P_IMMEDIATE,
                     2u + (cell.opcode == 0xc2
                         ? static_cast<u32>(static_cast<u16>(cell.immediate0)) : 0u)}};
                appended = result.append(library.ret16, bindings, error);
                terminal_eip_written = terminal_eip_written || appended;
            } else if (cell.opcode == 0xff && cell.has_modrm && cell.has_ea &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep &&
                       ((cell.modrm >> 3) & 7) == 6) {
                if (!admit_raw_stack(true)) return false;
                const u32 width = cell.osize32 ? 1u : 0u;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(width ? library.push32_reg
                                                   : library.push16_reg,
                                             bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(false, segment, direct)) return false;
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
                    appended = result.append(library.push_rm_mem[width][direct]
                        [!cell.ea.address32][has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (cell.opcode == 0x8f && cell.has_modrm && cell.has_ea &&
                       ((cell.modrm >> 3) & 7) == 0 && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(false)) return false;
                const u32 width = cell.osize32 ? 1u : 0u;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_READ_WINDOW,
                     static_cast<u64>(layout->hread)}};
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(width ? library.pop32_reg
                                                   : library.pop16_reg,
                                             bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool ignored_direct{};
                    if (!admit_raw_memory(true, segment, ignored_direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    const i64 displacement = static_cast<i64>(cell.ea.displacement) +
                        (cell.ea.address32 && cell.ea.base == 4 ? (width ? 4 : 2) : 0);
                    bindings.push_back({baseline_template_library::P_DISPLACEMENT,
                                        static_cast<u64>(displacement)});
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                    if (has_base) bindings.push_back({baseline_template_library::P_BASE,
                        C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index) bindings.push_back({baseline_template_library::P_INDEX,
                        C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(library.pop_rm_mem[width]
                        [!cell.ea.address32][has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (cell.opcode == 0xff && cell.has_modrm && cell.has_ea &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep &&
                       (((cell.modrm >> 3) & 7) == 2 ||
                        ((cell.modrm >> 3) & 7) == 4) &&
                       (!artifact.region ? n + 1 == artifact.icount : region_terminal)) {
                const bool call = ((cell.modrm >> 3) & 7) == 2;
                const u32 width = cell.osize32 ? 1u : 0u;
                if (call && !admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings;
                if (call) {
                    bindings.push_back({baseline_template_library::P_STACK,
                                        C::native_gpr_pin_hreg[4]});
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                    bind_branch(bindings, baseline_template_library::P_FALLTHROUGH, next_offset,
                                false, cell.osize32);
                }
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(library.near_indirect_reg[call][width],
                                             bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(false, segment, direct)) return false;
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
                    appended = result.append(library.near_indirect_mem[call][width]
                        [direct][!cell.ea.address32][has_base][has_index]
                        [cell.ea.scale], bindings, error);
                }
                terminal_eip_written = terminal_eip_written || appended;
