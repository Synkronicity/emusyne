            } else if (region_direct_edge && !cs_limited) {
                appended = result.append(library.nop, {}, error);
            } else if ((cell.opcode == 0xe9 || cell.opcode == 0xeb) &&
                (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                build_state &&
                !cell.has_modrm && cell.immediate_count == 1 &&
                !cell.has_lock && !cell.rep) {
                const u32 next_offset = artifact.region
                    ? artifact.region->sites[n].next_offset
                    : cell.pc_offset + cell.length;
                const i32 displacement = cell.opcode == 0xeb
                    ? static_cast<i8>(cell.immediate0)
                    : cell.osize32 ? static_cast<i32>(cell.immediate0)
                                   : static_cast<i16>(cell.immediate0);
                std::vector<native_ci::parameter> bindings;
                bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET,
                            next_offset + static_cast<u32>(displacement), true, cell.osize32);
                appended = result.append(library.jump_rel, bindings, error);
                terminal_eip_written = appended;
            } else if ((((cell.opcode >= 0x70 && cell.opcode <= 0x7f) &&
                          cell.immediate_count == 1) ||
                         (cell.opcode == 0x0f && cell.opcode2 >= 0x80 &&
                          cell.opcode2 <= 0x8f && cell.immediate_count == 1)) &&
                        (!artifact.region ? n + 1 == artifact.icount : region_terminal) &&
                        build_state && X86_JIT_FLAG_NZCV && !cell.has_modrm &&
                        !cell.has_lock && !cell.rep) {
                // o16 forms mask only the taken target to 16 bits.
                const bool short_form = cell.opcode != 0x0f;
                const i32 displacement = short_form ? static_cast<i8>(cell.immediate0)
                    : cell.osize32                  ? static_cast<i32>(cell.immediate0)
                                   : static_cast<i16>(cell.immediate0);
                const u8 cc = (short_form ? cell.opcode : cell.opcode2) & 15;
                std::vector<native_ci::parameter> bindings;
                bind_branch(bindings, baseline_template_library::P_FALLTHROUGH, next_offset,
                            false, cell.osize32);
                bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET,
                            next_offset + static_cast<u32>(displacement), true, cell.osize32);
                const auto host = result.host_nzcv();
                const bool from_host = baseline_host_condition(cc, host) >= 0;
                appended = result.append(from_host ? library.jcc_host[cc][host.carry_inverted]
                                                   : library.jcc[cc],
                                         bindings, error);
                if (appended && from_host) {
                    artifact.landing_checks[n] |= baseline_template_library::LANDS_HOST_NZCV;
                    build_state->baseline_host_conditions++;
                }
                terminal_eip_written = appended;
            } else if (cell.opcode >= 0xe0 && cell.opcode <= 0xe3 &&
                       (region_terminal || n + 1 == artifact.icount) && build_state &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       !cell.has_lock && !cell.rep) {
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[1]}};
                if (cell.opcode != 0xe3)
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[1]});
                if (artifact.region && !cs_limited) {
                    appended = result.append(
                        library.loop_condition[cell.opcode - 0xe0][!cell.asize32],
                        bindings, error);
                } else {
                    // The taken target wraps to the operand size.
                    bind_branch(bindings, baseline_template_library::P_FALLTHROUGH, next_offset,
                                false, cell.osize32);
                    bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET,
                                next_offset + static_cast<u32>(static_cast<i32>(
                                    static_cast<i8>(cell.immediate0))), true, cell.osize32);
                    appended = result.append(
                        library.loop[cell.opcode - 0xe0][!cell.asize32],
                        bindings, error);
                    terminal_eip_written = appended;
                }
            } else if (cell.opcode == 0xd4 && !static_cast<u8>(cell.immediate0) &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       !cell.has_lock && !cell.rep && layout) {
                std::vector<native_ci::parameter> bindings;
                bind_exception_arm(bindings,
                    reinterpret_cast<u64>(&baseline_divide_error));
                appended = result.append(library.aam_zero[artifact.region != nullptr],
                                         bindings, error);
            } else if (C::traits::isa286 &&
                       (cell.opcode == 0x27 || cell.opcode == 0x2f ||
                        cell.opcode == 0x37 || cell.opcode == 0x3f) &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_SOURCE,
                                         C::native_gpr_pin_hreg[0]},
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[0]}};
                appended = result.append(
                    library.bcd_adjust[(cell.opcode >> 3 & 1) | (cell.opcode >> 3 & 2)],
                    bindings, error);
            } else if ((cell.opcode == 0xd4 || cell.opcode == 0xd5) &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       !cell.has_lock && !cell.rep &&
                       (cell.opcode != 0xd4 || static_cast<u8>(cell.immediate0))) {
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_IMMEDIATE,
                     static_cast<u8>(cell.immediate0)}};
                appended = result.append(
                    cell.opcode == 0xd4 ? library.aam : library.aad,
                    bindings, error);
            } else if (cell.opcode == 0xd6 && !cell.has_modrm &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_DESTINATION,
                                         C::native_gpr_pin_hreg[0]}};
                appended = result.append(library.salc, bindings, error);
