            } else if (cell.opcode >= 0xa0 && cell.opcode <= 0xa3 &&
                       !cell.has_modrm && cell.immediate_count == 1 &&
                       !cell.has_lock && !cell.rep) {
                const bool byte = !(cell.opcode & 1);
                const u32 width = byte ? 0u : cell.osize32 ? 2u : 1u;
                const bool write = (cell.opcode & 2) != 0;
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(SEG_DS)
                    : static_cast<u32>(cell.seg_override);
                bool direct{};
                if (!admit_raw_memory(write, segment, direct)) return false;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DISPLACEMENT, cell.immediate0}};
                if (write) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[0]});
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                    appended = result.append(
                        library.mov_store[width][0][!cell.asize32][0][0][0],
                        bindings, error);
                } else {
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[0]});
                    if (!direct)
                        bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                            static_cast<u64>(layout->hread)});
                    appended = result.append(
                        library.mov_load[width][0][direct][!cell.asize32][0][0][0],
                        bindings, error);
                }
            } else if (cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xb6 || cell.opcode2 == 0xb7 ||
                        cell.opcode2 == 0xbe || cell.opcode2 == 0xbf) &&
                       cell.has_modrm && cell.has_ea && !cell.ea.is_reg &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const bool source16 = (cell.opcode2 & 1) != 0;
                const bool sign = cell.opcode2 >= 0xbe;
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
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[(cell.modrm >> 3) & 7]}};
                if (has_base)
                    bindings.push_back({baseline_template_library::P_BASE,
                                        C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index)
                    bindings.push_back({baseline_template_library::P_INDEX,
                                        C::native_gpr_pin_hreg[cell.ea.index]});
                if (!direct)
                    bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                        static_cast<u64>(layout->hread)});
                appended = result.append(
                    library.mov_extend_mem[source16][sign][cell.osize32][direct]
                                           [!cell.ea.address32]
                                           [has_base][has_index][cell.ea.scale],
                    bindings, error);
            } else if ((cell.opcode == 0x86 || cell.opcode == 0x87) &&
                       cell.has_modrm && cell.has_ea && !cell.ea.is_reg &&
                       !cell.immediate_count && !cell.rep) {
                const bool byte = cell.opcode == 0x86;
                const u32 width = byte ? 0u : cell.osize32 ? 2u : 1u;
                const u8 encoded_source = (cell.modrm >> 3) & 7;
                const u8 source = byte ? encoded_source & 3 : encoded_source;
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
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[source]},
                    {baseline_template_library::P_WRITE_WINDOW,
                     static_cast<u64>(layout->hwrite)}};
                if (has_base)
                    bindings.push_back({baseline_template_library::P_BASE,
                                        C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index)
                    bindings.push_back({baseline_template_library::P_INDEX,
                                        C::native_gpr_pin_hreg[cell.ea.index]});
                appended = result.append(
                    library.xchg_mem[width][byte && encoded_source >= 4]
                                    [!cell.ea.address32]
                                    [has_base][has_index][cell.ea.scale],
                    bindings, error);
            } else if (cell.opcode == 0x8d && cell.has_modrm &&
                       !cell.ea.is_reg &&
                       !cell.has_lock && !cell.rep) {
                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DISPLACEMENT,
                     static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[(cell.modrm >> 3) & 7]}};
                if (has_base)
                    bindings.push_back({baseline_template_library::P_BASE,
                                        C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index)
                    bindings.push_back({baseline_template_library::P_INDEX,
                                        C::native_gpr_pin_hreg[cell.ea.index]});
                appended = result.append(
                    library.lea[!cell.osize32][!cell.ea.address32]
                               [has_base][has_index][cell.ea.scale], bindings, error);
            } else if (((cell.opcode >= 0x88 && cell.opcode <= 0x8b) ||
                        ((cell.opcode == 0xc6 || cell.opcode == 0xc7) &&
                         ((cell.modrm >> 3) & 7) == 0)) &&
                       cell.has_modrm && cell.has_ea &&
                       !cell.ea.is_reg &&
                       (((cell.opcode == 0xc6 || cell.opcode == 0xc7) &&
                         cell.immediate_count == 1) ||
                        ((cell.opcode >= 0x88 && cell.opcode <= 0x8b) &&
                         !cell.immediate_count)) &&
                       !cell.has_lock && !cell.rep) {
                if (!build_state) {
                    error = "Memory stencil requires a production native state";
                    return false;
                }
                const bool immediate_store = cell.opcode == 0xc6 || cell.opcode == 0xc7;
                const bool byte = !(cell.opcode & 1);
                const u32 width = byte ? 0u : cell.osize32 ? 2u : 1u;
                const bool write = immediate_store || (cell.opcode & 2) == 0;
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(cell.ea.default_seg)
                    : static_cast<u32>(cell.seg_override);
                bool direct{};
                if (!admit_raw_memory(write, segment, direct)) return false;

                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DISPLACEMENT,
                     static_cast<u64>(static_cast<i64>(cell.ea.displacement))}};
                if (has_base)
                    bindings.push_back({baseline_template_library::P_BASE,
                                        C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index)
                    bindings.push_back({baseline_template_library::P_INDEX,
                                        C::native_gpr_pin_hreg[cell.ea.index]});
                if (write) {
                    if (immediate_store)
                        bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                            cell.immediate0});
                    else {
                        const u8 encoded_source = (cell.modrm >> 3) & 7;
                        bindings.push_back({baseline_template_library::P_SOURCE,
                                            C::native_gpr_pin_hreg[
                                                byte ? encoded_source & 3 : encoded_source]});
                    }
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                    appended = result.append(
                        immediate_store
                            ? library.mov_store_imm[width][!cell.ea.address32]
                                                     [has_base][has_index][cell.ea.scale]
                            : library.mov_store[width]
                                  [byte && ((cell.modrm >> 3) & 7) >= 4]
                                  [!cell.ea.address32][has_base][has_index][cell.ea.scale],
                        bindings, error);
                } else {
                    const u8 encoded_destination = (cell.modrm >> 3) & 7;
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[
                                            byte ? encoded_destination & 3
                                                 : encoded_destination]});
                    if (!direct)
                        bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                            static_cast<u64>(layout->hread)});
                    appended = result.append(
                        library.mov_load[width]
                            [byte && encoded_destination >= 4][direct]
                            [!cell.ea.address32][has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
