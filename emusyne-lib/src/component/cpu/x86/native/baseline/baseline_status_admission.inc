            } else if (layout && baseline_static_ud(cell, key_mode)) {
                appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<6>));
            } else if (layout && plain && (cell.opcode == 0xfa || cell.opcode == 0xfb) &&
                       key_cpl > key_iopl) {
                appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
            } else if (layout && plain && cell.opcode == 0xfa) {
                const std::array bindings{
                    native_ci::parameter{baseline_template_library::P_IF,
                                         static_cast<u64>(layout->f_if)}};
                appended = result.append(library.interrupt_clear, bindings, error);
            } else if (layout && plain && cell.opcode == 0xfb) {
                const bool successor = n + 1 < artifact.icount &&
                    (artifact.cells[n + 1].prefix_cycles & C::decoded_cell_shadow_successor);
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_IF, static_cast<u64>(layout->f_if)}};
                if (!successor)
                    bindings.push_back({baseline_template_library::P_INHIBIT,
                                        static_cast<u64>(layout->interrupt_inhibit)});
                appended = result.append(successor ? library.interrupt_set
                                                   : library.interrupt_set_shadow,
                                         bindings, error);
            } else if (layout && plain && (cell.opcode == 0x9c || cell.opcode == 0x9d) &&
                       (key_mode & 4) && key_iopl < 3) {
                // PUSHF/POPF in V86 need IOPL 3 (no VME): #GP before any access.
                appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
            } else if (layout && plain && cell.opcode == 0x9c) {
                if (!admit_raw_stack(true)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW, static_cast<u64>(layout->hwrite)},
                    {baseline_template_library::P_F_TF, static_cast<u64>(layout->f_tf)},
                    {baseline_template_library::P_IF, static_cast<u64>(layout->f_if)},
                    {baseline_template_library::P_DF, static_cast<u64>(layout->f_df)},
                    {baseline_template_library::P_F_IOPL, static_cast<u64>(layout->f_iopl)},
                    {baseline_template_library::P_F_NT, static_cast<u64>(layout->f_nt)}};
                if (cell.osize32 && (C::traits::eflags_mask32 & (1u << 18)))
                    bindings.push_back({baseline_template_library::P_F_AC,
                                        static_cast<u64>(layout->f_ac)});
                if (cell.osize32 && (C::traits::eflags_mask32 & (1u << 21)))
                    bindings.push_back({baseline_template_library::P_F_ID,
                                        static_cast<u64>(layout->f_id)});
                appended = result.append(library.pushf[cell.osize32], bindings, error);
            } else if (layout && plain && cell.opcode == 0x9d) {
                if (!admit_raw_stack(false)) return false;
                const bool iopl_locked = key_pm && key_cpl != 0;
                const bool if_locked = key_pm && key_cpl > key_iopl;
                u32 writable = cell.osize32 ? C::traits::eflags_mask32
                                            : (C::traits::eflags_mask32 & 0xffffu);
                if (iopl_locked) writable &= ~0x3000u;
                if (if_locked) writable &= ~0x200u;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_READ_WINDOW, static_cast<u64>(layout->hread)},
                    {baseline_template_library::P_F_TF, static_cast<u64>(layout->f_tf)},
                    {baseline_template_library::P_DF, static_cast<u64>(layout->f_df)},
                    {baseline_template_library::P_F_NT, static_cast<u64>(layout->f_nt)}};
                if (writable & 0x200u)
                    bindings.push_back({baseline_template_library::P_IF,
                                        static_cast<u64>(layout->f_if)});
                if (writable & 0x3000u)
                    bindings.push_back({baseline_template_library::P_F_IOPL,
                                        static_cast<u64>(layout->f_iopl)});
                if (writable & (1u << 18))
                    bindings.push_back({baseline_template_library::P_F_AC,
                                        static_cast<u64>(layout->f_ac)});
                if (writable & (1u << 21))
                    bindings.push_back({baseline_template_library::P_F_ID,
                                        static_cast<u64>(layout->f_id)});
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_GATE_PIN, static_cast<u64>(layout->pin_intr)},
                    {baseline_template_library::P_GATE_IF, static_cast<u64>(layout->f_if)},
                    {baseline_template_library::P_INHIBIT,
                     static_cast<u64>(layout->interrupt_inhibit)},
                    {baseline_template_library::P_PIN_NMI, static_cast<u64>(layout->pin_nmi)}});
                bind_service(bindings, reinterpret_cast<u64>(&baseline_popf_service));
                appended = result.append(
                    library.popf[cell.osize32][iopl_locked][if_locked], bindings, error);
            } else if (layout && plain && (cell.opcode == 0x60 || cell.opcode == 0x61)) {
                if (!admit_raw_stack(cell.opcode == 0x60)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]}};
                bindings.push_back(cell.opcode == 0x60
                    ? native_ci::parameter{baseline_template_library::P_WRITE_WINDOW,
                                           static_cast<u64>(layout->hwrite)}
                    : native_ci::parameter{baseline_template_library::P_READ_WINDOW,
                                           static_cast<u64>(layout->hread)});
                for (u32 i = 0; i < 8; ++i)
                    if (i != 4 || cell.opcode == 0x60)
                        bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + i,
                                            C::native_gpr_pin_hreg[i]});
                appended = result.append(cell.opcode == 0x60 ? library.pusha[cell.osize32]
                                                             : library.popa[cell.osize32],
                                         bindings, error);
            } else if (layout && cell.opcode == 0x62 && cell.has_modrm && !cell.ea.is_reg &&
                       !cell.has_lock && !cell.rep && !cell.immediate_count) {
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(cell.ea.default_seg)
                    : static_cast<u32>(cell.seg_override);
                bool direct{};
                if (!admit_raw_memory(false, segment, direct)) return false;
                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DISPLACEMENT,
                     static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[(cell.modrm >> 3) & 7]}};
                if (has_base) bindings.push_back({baseline_template_library::P_BASE,
                                                  C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index) bindings.push_back({baseline_template_library::P_INDEX,
                                                   C::native_gpr_pin_hreg[cell.ea.index]});
                if (!direct) bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                                 static_cast<u64>(layout->hread)});
                bind_exception_arm(bindings, reinterpret_cast<u64>(&baseline_raise_fault<5>));
                appended = result.append(
                    library.bound[artifact.region != nullptr][cell.osize32][direct]
                                 [!cell.ea.address32][has_base][has_index][cell.ea.scale],
                    bindings, error);
            } else if (layout && cell.opcode == 0x63 && cell.has_modrm && !cell.has_lock &&
                       !cell.rep && !cell.immediate_count) {
                const u32 source = (cell.modrm >> 3) & 7;
                if (cell.ea.is_reg) {
                    const std::array bindings{
                        native_ci::parameter{baseline_template_library::P_DESTINATION,
                                             C::native_gpr_pin_hreg[cell.modrm & 7]},
                        native_ci::parameter{baseline_template_library::P_SOURCE,
                                             C::native_gpr_pin_hreg[source]}};
                    appended = result.append(library.arpl_reg, bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(true, segment, direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    std::vector<native_ci::parameter> bindings{
                        {baseline_template_library::P_DISPLACEMENT,
                         static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                        {baseline_template_library::P_SOURCE, C::native_gpr_pin_hreg[source]},
                        {baseline_template_library::P_WRITE_WINDOW,
                         static_cast<u64>(layout->hwrite)}};
                    if (has_base) bindings.push_back({baseline_template_library::P_BASE,
                                                      C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index) bindings.push_back({baseline_template_library::P_INDEX,
                                                       C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(
                        library.arpl_mem[!cell.ea.address32][has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (layout && cell.opcode == 0xc8 && !cell.has_lock && !cell.rep) {
                if (!admit_raw_stack(true)) return false;
                const u32 level = static_cast<u32>(cell.ea.displacement) & 31;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_STACK, C::native_gpr_pin_hreg[4]},
                    {baseline_template_library::P_WRITE_WINDOW, static_cast<u64>(layout->hwrite)},
                    {baseline_template_library::P_BASE, C::native_gpr_pin_hreg[5]},
                    {baseline_template_library::P_DESTINATION, C::native_gpr_pin_hreg[5]},
                    {baseline_template_library::P_IMMEDIATE,
                     static_cast<u64>(static_cast<u16>(cell.immediate0))}};
                if (level > 1) bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                                   static_cast<u64>(layout->hread)});
                appended = result.append(library.enter[cell.osize32][level], bindings, error);
            } else if (layout && plain && cell.opcode == 0xf4 && key_cpl != 0) {
                appended = append_exception(reinterpret_cast<u64>(&baseline_raise_fault<13>));
            } else if (layout && plain && cell.opcode == 0xf4) {
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_HALTED, static_cast<u64>(layout->halted)}};
                bind_branch(bindings, baseline_template_library::P_BRANCH_TARGET, next_offset,
                            false, true);
                appended = result.append(library.halt, bindings, error);
                terminal_eip_written = appended;
