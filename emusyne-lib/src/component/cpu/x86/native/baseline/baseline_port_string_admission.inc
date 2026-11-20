            } else if (layout &&
                       ((cell.opcode >= 0xe4 && cell.opcode <= 0xe7) ||
                        (cell.opcode >= 0xec && cell.opcode <= 0xef)) &&
                       !cell.has_modrm && !cell.has_lock) {
                // IN/OUT: real mode and privileged protected mode need no bitmap; V86 and CPL
                // above IOPL walk the TSS bitmap first.
                const bool out = cell.opcode & 2;
                const bool dx = cell.opcode >= 0xec;
                const u32 width = !(cell.opcode & 1) ? 0u : cell.osize32 ? 2u : 1u;
                const u32 bytes = 1u << width;
                const bool key_vm = (key_mode >> 2) & 1;
                const bool checked = key_pm && (key_vm || key_cpl > key_iopl);
                const u64 service = out
                    ? (checked ? baseline_port_service<true, true>(bytes)
                               : baseline_port_service<true, false>(bytes))
                    : (checked ? baseline_port_service<false, true>(bytes)
                               : baseline_port_service<false, false>(bytes));
                const auto &body = library.port_io[out][dx][width];
                std::vector<native_ci::parameter> offered{
                    {baseline_template_library::P_SOURCE, C::native_gpr_pin_hreg[2]},
                    {baseline_template_library::P_ACCUMULATOR, C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_IMMEDIATE,
                     static_cast<u64>(cell.immediate0 & 0xff)},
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
                     static_cast<u64>(layout->host_dispatch_forced_boundary)}};
                bind_service(offered, service);
                bind_clock(offered, true);
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body.has_parameter(binding.id)) bindings.push_back(binding);
                appended = result.append(body, bindings, error);
            } else if (layout && cell.opcode >= 0x6c && cell.opcode <= 0x6f &&
                       !cell.has_modrm && !cell.has_lock) {
                // INS/OUTS
                const bool outs = cell.opcode >= 0x6e;
                const u32 width = !(cell.opcode & 1) ? 0u : cell.osize32 ? 2u : 1u;
                const u32 bytes = 1u << width;
                const bool key_vm = (key_mode >> 2) & 1;
                const bool checked = key_pm && (key_vm || key_cpl > key_iopl);
                bool direct{}, ignored{};
                if (outs) {
                    const u32 source = cell.seg_override < 0
                        ? static_cast<u32>(SEG_DS) : static_cast<u32>(cell.seg_override);
                    if (!admit_raw_memory(false, source, direct)) return false;
                } else if (!admit_raw_memory(true, SEG_ES, ignored, true)) {
                    return false;
                }
                if (cell.rep && (!cell.modeled_cycles || cell.modeled_cycles >= 4096)) {
                    error = "Copied REP INS/OUTS has no representable element cost";
                    return false;
                }
                const auto &body = library.port_string[outs][width][cell.rep != 0]
                                                      [!cell.asize32][direct][checked];
                const u64 service = outs ? baseline_port_service<true, false>(bytes)
                                         : baseline_port_service<false, false>(bytes);
                const u64 permission = bytes == 1
                    ? reinterpret_cast<u64>(&baseline_io_permission<1>)
                    : bytes == 2 ? reinterpret_cast<u64>(&baseline_io_permission<2>)
                                 : reinterpret_cast<u64>(&baseline_io_permission<4>);
                std::vector<native_ci::parameter> offered{
                    {baseline_template_library::P_STR_COUNT, C::native_gpr_pin_hreg[1]},
                    {baseline_template_library::P_STR_SOURCE, C::native_gpr_pin_hreg[6]},
                    {baseline_template_library::P_STR_DEST, C::native_gpr_pin_hreg[7]},
                    {baseline_template_library::P_STR_PORT, C::native_gpr_pin_hreg[2]},
                    {baseline_template_library::P_PORT_VALUE,
                     static_cast<u64>(layout->port_value)},
                    {baseline_template_library::P_REP_YIELD,
                     static_cast<u64>(layout->rep_yield)},
                    {baseline_template_library::P_PERMISSION, permission},
                    {baseline_template_library::P_DF, static_cast<u64>(layout->f_df)},
                    {baseline_template_library::P_READ_WINDOW, static_cast<u64>(layout->hread)},
                    {baseline_template_library::P_WRITE_WINDOW, static_cast<u64>(layout->hwrite)},
                    {baseline_template_library::P_REP_START, local_prefix},
                    {baseline_template_library::P_REP_ITER, u64{cell.modeled_cycles}},
                    {baseline_template_library::P_REP_BASE, local_prefix + cell.modeled_cycles},
                    {baseline_template_library::P_REP_NEXT, next_offset},
                    {baseline_template_library::P_REP_REWIND, cell_offset},
                    {baseline_template_library::P_EIP_BASE, eip_base},
                    {baseline_template_library::P_EXC_CELL,
                     reinterpret_cast<u64>(&artifact.cells[n])},
                    {baseline_template_library::P_EXC_PREFIX, local_prefix},
                    {baseline_template_library::P_GATE_CYCLES,
                     local_prefix + cell.modeled_cycles},
                    {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {baseline_template_library::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)}};
                bind_service(offered, service);
                bind_clock(offered, true);
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body.has_parameter(binding.id) &&
                        std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == binding.id;
                                     }))
                        bindings.push_back(binding);
                appended = result.append(body, bindings, error);
            } else if (layout &&
                       ((cell.opcode >= 0xa4 && cell.opcode <= 0xa7) ||
                        (cell.opcode >= 0xaa && cell.opcode <= 0xaf)) &&
                       !cell.has_modrm && !cell.immediate_count && !cell.has_lock) {
                // MOVS/CMPS/STOS/LODS/SCAS
                const u32 op = cell.opcode <= 0xa5 ? 0u : cell.opcode <= 0xa7 ? 1u
                             : cell.opcode <= 0xab                                     ? 2u : cell.opcode <= 0xad                                     ? 3u : 4u;
                const bool compare = op == 1 || op == 4;
                const u32 width = !(cell.opcode & 1) ? 0u : cell.osize32 ? 2u : 1u;
                const u32 repeat = !cell.rep ? 0u : cell.rep == 0xf2 && compare ? 2u : 1u;
                const u32 source = cell.seg_override < 0
                    ? static_cast<u32>(SEG_DS) : static_cast<u32>(cell.seg_override);
                bool direct{}, ignored{};
                if (op == 0 || op == 1 || op == 3) { // [seg:ESI] read
                    if (!admit_raw_memory(false, source, direct)) return false;
                }
                if (op == 1 || op == 4) { // [ES:EDI] read
                    if (!admit_raw_memory(false, SEG_ES, direct, true)) return false;
                }
                if (op == 0 || op == 2) { // [ES:EDI] write
                    if (!admit_raw_memory(true, SEG_ES, ignored, true)) return false;
                }
                const u64 prefix = local_prefix;
                const u64 each = cell.modeled_cycles;
                if (repeat && (!each || each >= 4096)) {
                    error = "Copied REP string has no representable element cost";
                    return false;
                }
                const auto &body = library.string_op[op][width][repeat][!cell.asize32][direct];
                std::vector<native_ci::parameter> offered{
                    {baseline_template_library::P_REP_CHECKPOINT,
                     build_state && build_state->dynamic_timing ? 0xf81f027fu : 0xd503201fu},
                    {baseline_template_library::P_STR_COUNT, C::native_gpr_pin_hreg[1]},
                    {baseline_template_library::P_STR_SOURCE, C::native_gpr_pin_hreg[6]},
                    {baseline_template_library::P_STR_DEST, C::native_gpr_pin_hreg[7]},
                    {baseline_template_library::P_ACCUMULATOR, C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_DF, static_cast<u64>(layout->f_df)},
                    {baseline_template_library::P_READ_WINDOW, static_cast<u64>(layout->hread)},
                    {baseline_template_library::P_WRITE_WINDOW, static_cast<u64>(layout->hwrite)},
                    {baseline_template_library::P_REP_START, prefix},
                    {baseline_template_library::P_REP_ITER, each},
                    {baseline_template_library::P_REP_BASE, prefix + each},
                    {baseline_template_library::P_REP_NEXT, next_offset},
                    {baseline_template_library::P_REP_REWIND, cell_offset},
                    {baseline_template_library::P_EIP_BASE, eip_base},
                    {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {baseline_template_library::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)}};
                bind_clock(offered, true);
                std::vector<native_ci::parameter> bindings;
                for (const auto &binding : offered)
                    if (body.has_parameter(binding.id)) bindings.push_back(binding);
                appended = result.append(body, bindings, error);
            } else if (cell.opcode == 0xd7 && !cell.has_modrm &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(SEG_DS)
                    : static_cast<u32>(cell.seg_override);
                bool direct{};
                if (!admit_raw_memory(false, segment, direct)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_BASE,
                     C::native_gpr_pin_hreg[3]},
                    {baseline_template_library::P_DISPLACEMENT, 0}};
                if (!direct)
                    bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                        static_cast<u64>(layout->hread)});
                appended = result.append(
                    library.xlat[direct][!cell.asize32], bindings, error);
            } else if (cell.opcode == 0x90 && !cell.has_modrm && !cell.immediate_count &&
                !cell.has_lock && !cell.rep) {
                appended = result.append(library.nop, {}, error);
            } else if ((cell.opcode == 0x9e || cell.opcode == 0x9f ||
                        cell.opcode == 0xf5 || cell.opcode == 0xf8 ||
                        cell.opcode == 0xf9 || cell.opcode == 0xfc ||
                        cell.opcode == 0xfd) && !cell.has_modrm &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                if (cell.opcode == 0x9e) {
                    const std::array bindings{
                        native_ci::parameter{baseline_template_library::P_SOURCE,
                                             C::native_gpr_pin_hreg[0]}};
                    appended = result.append(library.sahf, bindings, error);
                } else if (cell.opcode == 0x9f) {
                    const std::array bindings{
                        native_ci::parameter{baseline_template_library::P_DESTINATION,
                                             C::native_gpr_pin_hreg[0]}};
                    appended = result.append(library.lahf, bindings, error);
                } else if (cell.opcode >= 0xfc) {
                    if (!layout) return false;
                    const std::array bindings{
                        native_ci::parameter{baseline_template_library::P_DF,
                                             static_cast<u64>(layout->f_df)}};
                    appended = result.append(
                        library.direction_control[cell.opcode == 0xfd],
                        bindings, error);
                } else {
                    const u32 operation = cell.opcode == 0xf5 ? 0u
                                        : cell.opcode == 0xf8                 ? 1u : 2u;
                    appended = result.append(
                        library.carry_control[operation], {}, error);
                }
            } else if (cell.opcode == 0xfa &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep && layout) {
                const u8 cpl = static_cast<u8>((artifact.key.mode >> 3) & 3);
                if (cpl != 0) return false;
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_IF,
                                         static_cast<u64>(layout->f_if)}};
                appended = result.append(library.interrupt_clear, bindings, error);
            } else if (cell.opcode == 0x0f && cell.opcode2 == 0xa2 &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep && build_state) {
                std::vector<native_ci::parameter> bindings;
                if constexpr (C::traits::isa686)
                    bindings.push_back({baseline_template_library::P_APIC_BASE,
                                        static_cast<u64>(layout->apic_base)});
                appended = result.append(
                    library.cpuid[build_state->xbox_cpuid], bindings, error);
            } else if (cell.opcode == 0x0f &&
                       (cell.opcode2 == 0x08 || cell.opcode2 == 0x09) &&
                       !cell.has_modrm && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep &&
                       ((artifact.key.mode >> 3) & 3) == 0) {
                appended = result.append(library.nop, {}, error);
