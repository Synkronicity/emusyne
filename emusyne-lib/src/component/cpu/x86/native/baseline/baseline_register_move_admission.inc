            } else if ((cell.opcode >= 0x88 && cell.opcode <= 0x8b) &&
                       cell.has_modrm && !cell.immediate_count &&
                       (cell.modrm >> 6) == 3 && !cell.has_lock && !cell.rep) {
                const u8 reg = (cell.modrm >> 3) & 7;
                const u8 rm = cell.modrm & 7;
                const bool byte = !(cell.opcode & 1);
                const bool destination_is_rm = (cell.opcode & 2) == 0;
                const u8 source = destination_is_rm ? reg : rm;
                const u8 destination = destination_is_rm ? rm : reg;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[byte ? source & 3 : source]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[byte ? destination & 3
                                                                    : destination]}};
                appended = result.append(
                    byte               ? library.mov8_rr[source >= 4][destination >= 4]
                         : cell.osize32 ? library.mov32_rr : library.mov16_rr,
                    bindings, error);
            } else if (cell.opcode >= 0xb0 && cell.opcode <= 0xbf &&
                       cell.immediate_count == 1 &&
                       !cell.has_modrm && !cell.has_lock && !cell.rep) {
                const bool byte = cell.opcode < 0xb8;
                const u8 encoded_destination = cell.opcode & 7;
                const u8 destination = byte ? encoded_destination & 3
                                            : encoded_destination;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_IMMEDIATE,
                                         cell.immediate0},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[destination]}};
                appended = result.append(
                    byte               ? library.mov8_imm[encoded_destination >= 4]
                         : cell.osize32 ? library.mov32_imm : library.mov16_imm,
                    bindings, error);
            } else if ((cell.opcode == 0xc6 || cell.opcode == 0xc7) &&
                       cell.has_modrm && (cell.modrm >> 6) == 3 &&
                       ((cell.modrm >> 3) & 7) == 0 && cell.immediate_count == 1 &&
                       !cell.has_lock && !cell.rep) {
                const bool byte = cell.opcode == 0xc6;
                const u8 encoded_destination = cell.modrm & 7;
                const u8 destination = byte ? encoded_destination & 3
                                            : encoded_destination;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_IMMEDIATE,
                                         cell.immediate0},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[destination]}};
                appended = result.append(
                    byte               ? library.mov8_imm[encoded_destination >= 4]
                         : cell.osize32 ? library.mov32_imm : library.mov16_imm,
                    bindings, error);
            } else if (cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xb6 || cell.opcode2 == 0xb7 ||
                        cell.opcode2 == 0xbe || cell.opcode2 == 0xbf) &&
                       cell.has_modrm && (cell.modrm >> 6) == 3 &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const bool source16 = (cell.opcode2 & 1) != 0;
                const bool sign = cell.opcode2 >= 0xbe;
                const u8 encoded_source = cell.modrm & 7;
                const u8 source = source16 ? encoded_source : encoded_source & 3;
                const u8 destination = (cell.modrm >> 3) & 7;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[source]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[destination]}};
                appended = result.append(
                    library.mov_extend[source16][sign]
                                      [!source16 && encoded_source >= 4]
                                      [cell.osize32], bindings, error);
            } else if ((cell.opcode == 0x86 || cell.opcode == 0x87) &&
                       cell.has_modrm && (cell.modrm >> 6) == 3 &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const bool byte = cell.opcode == 0x86;
                const u8 encoded_source = (cell.modrm >> 3) & 7;
                const u8 encoded_destination = cell.modrm & 7;
                const u8 source = byte ? encoded_source & 3 : encoded_source;
                const u8 destination = byte ? encoded_destination & 3
                                            : encoded_destination;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[source]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[destination]}};
                appended = result.append(
                    byte               ? library.xchg8_rr[encoded_source >= 4]
                                               [encoded_destination >= 4]
                         : cell.osize32 ? library.xchg32_rr : library.xchg16_rr,
                    bindings, error);
            } else if (cell.opcode >= 0x91 && cell.opcode <= 0x97 &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[0]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[cell.opcode & 7]}};
                appended = result.append(cell.osize32 ? library.xchg32_rr
                                                      : library.xchg16_rr,
                                         bindings, error);
            } else if ((cell.opcode == 0x98 || cell.opcode == 0x99) &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[0]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[
                                             cell.opcode == 0x98 ? 0 : 2]}};
                appended = result.append(
                    cell.opcode == 0x98 ? library.conv98[cell.osize32]
                                        : library.conv99[cell.osize32],
                    bindings, error);
            } else if (cell.opcode == 0x0f && cell.opcode2 >= 0x90 &&
                       cell.opcode2 <= 0x9f && cell.has_modrm && cell.has_ea &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const u32 cc = cell.opcode2 & 15;
                if (cell.ea.is_reg) {
                    const u8 encoded_destination = cell.modrm & 7;
                    const std::array bindings{
                        native_ci::parameter{
                            baseline_template_library::P_DESTINATION,
                            C::native_gpr_pin_hreg[encoded_destination & 3]}};
                    appended = result.append(
                        library.setcc_reg[cc][encoded_destination >= 4],
                        bindings, error);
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
                        {baseline_template_library::P_WRITE_WINDOW,
                         static_cast<u64>(layout->hwrite)}};
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                                            C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(
                        library.setcc_mem[cc][!cell.ea.address32]
                                               [has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (cell.opcode == 0x0f && cell.opcode2 >= 0xc8 &&
                       cell.opcode2 <= 0xcf && !cell.has_modrm &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const u8 destination = cell.opcode2 & 7;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[destination]}};
                if (cell.osize32)
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[destination]});
                appended = result.append(cell.osize32 ? library.bswap32
                                                      : library.bswap16,
                                         bindings, error);
