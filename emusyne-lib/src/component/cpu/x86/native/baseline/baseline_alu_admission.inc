            } else if (X86_JIT_FLAG_NZCV && cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xbc || cell.opcode2 == 0xbd) &&
                       cell.has_modrm && cell.has_ea && !cell.immediate_count &&
                       !cell.has_lock && !cell.rep) {
                const u32 reverse = cell.opcode2 == 0xbd;
                const u32 width = cell.osize32 ? 1u : 0u;
                const u32 destination = (cell.modrm >> 3) & 7;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[destination]}};
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(
                        library.scalar_bitscan_reg[reverse][width],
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
                        library.scalar_bitscan_mem[reverse][width][direct]
                                                   [!cell.ea.address32]
                                                   [has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (cell.opcode == 0x0f && cell.opcode2 >= 0x40 &&
                       cell.opcode2 <= 0x4f && cell.has_modrm && cell.has_ea &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const u32 cc = cell.opcode2 & 15;
                const u32 width = cell.osize32 ? 1u : 0u;
                const u32 destination = (cell.modrm >> 3) & 7;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[destination]}};
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(
                        library.scalar_cmov_reg[cc][width], bindings, error);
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
                        library.scalar_cmov_mem[cc][width][direct]
                                               [!cell.ea.address32]
                                               [has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV &&
                       (cell.opcode == 0xf6 || cell.opcode == 0xf7) &&
                       cell.has_modrm && cell.has_ea &&
                       (((cell.modrm >> 3) & 7) == 6 ||
                        ((cell.modrm >> 3) & 7) == 7) &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep &&
                       layout) {
                const u32 sign = ((cell.modrm >> 3) & 7) == 7;
                const u32 width = cell.opcode == 0xf6 ? 0u : cell.osize32 ? 2u : 1u;
                const u32 encoded_source = cell.modrm & 7;
                const u32 source = width == 0 ? encoded_source & 3 : encoded_source;
                const u32 source_high = width == 0 && encoded_source >= 4;
                const u32 region = artifact.region != nullptr;
                u64 body_address{};
#if defined(__aarch64__)
                if (width != 2) {
                    if (!sign)
                        body_address = reinterpret_cast<u64>(width == 0
                            ? &x86_native_div8u : &x86_native_div16u);
                    else if constexpr (C::traits::isa686)
                        body_address = reinterpret_cast<u64>(width == 0
                            ? &x86_native_div8s_p6 : &x86_native_div16s_p6);
                    else
                        body_address = reinterpret_cast<u64>(width == 0
                            ? &x86_native_div8s_p5 : &x86_native_div16s_p5);
                }
#endif
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_ACCUMULATOR,
                     C::native_gpr_pin_hreg[0]}};
                bind_exception_arm(bindings,
                    reinterpret_cast<u64>(&baseline_divide_error));
                if (width != 0)
                    bindings.push_back({baseline_template_library::P_DIV_HIGH,
                                        C::native_gpr_pin_hreg[2]});
                if (width != 2)
                    bindings.push_back({baseline_template_library::P_DIV_NATIVE_BODY,
                                        body_address});
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[source]});
                    appended = result.append(
                        library.scalar_div_reg[sign][width][source_high][region],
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
                        library.scalar_div_mem[sign][width][region][direct]
                                              [!cell.ea.address32][has_base]
                                              [has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV &&
                       (cell.opcode == 0xf6 || cell.opcode == 0xf7) &&
                       cell.has_modrm && cell.has_ea &&
                       (((cell.modrm >> 3) & 7) == 4 ||
                        ((cell.modrm >> 3) & 7) == 5) &&
                       !cell.immediate_count && !cell.has_lock && !cell.rep) {
                const bool signed_multiply = ((cell.modrm >> 3) & 7) == 5;
                const bool byte = cell.opcode == 0xf6;
                const u32 width = byte ? 0u : cell.osize32 ? 2u : 1u;
                const u32 encoded_source = cell.modrm & 7;
                const u32 source = byte ? encoded_source & 3 : encoded_source;
                const bool source_high = byte && encoded_source >= 4;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_ACCUMULATOR,
                     C::native_gpr_pin_hreg[0]}};
                if (!byte)
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[2]});
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[source]});
                    appended = result.append(
                        library.scalar_mul_reg[signed_multiply][width][source_high],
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
                        library.scalar_mul_mem[signed_multiply][width][direct]
                                               [!cell.ea.address32]
                                               [has_base][has_index][cell.ea.scale],
                        bindings, error);
                }
            } else if (cell.opcode == 0x0f && cell.opcode2 == 0xc7 &&
                       cell.has_modrm && cell.has_ea && !cell.ea.is_reg &&
                       ((cell.modrm >> 3) & 7) == 1 && !cell.immediate_count &&
                       !cell.rep) {
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(cell.ea.default_seg)
                    : static_cast<u32>(cell.seg_override);
                bool ignored_direct{};
                if (!admit_raw_memory(true, segment, ignored_direct)) return false;
                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_ACCUMULATOR,
                     C::native_gpr_pin_hreg[0]},
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[2]},
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[3]},
                    {baseline_template_library::P_COUNT,
                     C::native_gpr_pin_hreg[1]},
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
                    library.scalar_cmpxchg8b_mem[!cell.ea.address32]
                                                   [has_base][has_index]
                                                   [cell.ea.scale],
                    bindings, error);
            } else if (X86_JIT_FLAG_NZCV && cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xc0 || cell.opcode2 == 0xc1 ||
                        cell.opcode2 == 0xb0 || cell.opcode2 == 0xb1) &&
                       cell.has_modrm && cell.has_ea && !cell.immediate_count &&
                       !cell.rep && (!cell.has_lock || !cell.ea.is_reg)) {
                const bool cmpxchg = cell.opcode2 == 0xb0 || cell.opcode2 == 0xb1;
                const bool byte = (cell.opcode2 & 1) == 0;
                const u32 width = byte ? 0u : cell.osize32 ? 2u : 1u;
                const u32 encoded_source = (cell.modrm >> 3) & 7;
                const u32 source = byte ? encoded_source & 3 : encoded_source;
                const bool source_high = byte && encoded_source >= 4;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[source]}};
                if (cmpxchg)
                    bindings.push_back({baseline_template_library::P_ACCUMULATOR,
                                        C::native_gpr_pin_hreg[0]});
                if (cell.ea.is_reg) {
                    const u32 encoded_destination = cell.modrm & 7;
                    const u32 destination = byte
                        ? encoded_destination & 3 : encoded_destination;
                    const bool destination_high = byte && encoded_destination >= 4;
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[destination]});
                    appended = result.append(
                        cmpxchg
                            ? library.scalar_cmpxchg_reg[width][source_high]
                                                         [destination_high]
                            : library.scalar_xadd_reg[width][source_high]
                                                      [destination_high],
                        bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool ignored_direct{};
                    if (!admit_raw_memory(true, segment, ignored_direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    bindings.push_back({baseline_template_library::P_DISPLACEMENT,
                        static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                                            C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(
                        cmpxchg
                            ? library.scalar_cmpxchg_mem[width][source_high]
                                                         [!cell.ea.address32]
                                                         [has_base][has_index]
                                                         [cell.ea.scale]
                            : library.scalar_xadd_mem[width][source_high]
                                                      [!cell.ea.address32]
                                                      [has_base][has_index]
                                                      [cell.ea.scale],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xa3 || cell.opcode2 == 0xab ||
                        cell.opcode2 == 0xb3 || cell.opcode2 == 0xbb ||
                        cell.opcode2 == 0xba) && cell.has_modrm && cell.has_ea &&
                       !cell.rep) {
                const bool immediate = cell.opcode2 == 0xba;
                if ((immediate && cell.immediate_count != 1) ||
                    (!immediate && cell.immediate_count)) return false;
                const u32 operation = immediate
                    ? ((cell.modrm >> 3) & 7) - 4
                    : cell.opcode2 == 0xa3 ? 0u
                    : cell.opcode2 == 0xab ? 1u
                    : cell.opcode2 == 0xb3 ? 2u : 3u;
                if (operation >= 4 || (cell.has_lock &&
                    (operation == 0 || cell.ea.is_reg))) return false;
                const u32 width = cell.osize32 ? 1u : 0u;
                std::vector<native_ci::parameter> bindings;
                if (immediate)
                    bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                        cell.immediate0});
                else
                    bindings.push_back({baseline_template_library::P_COUNT,
                                        C::native_gpr_pin_hreg[
                                            (cell.modrm >> 3) & 7]});
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(
                        library.scalar_bt_reg[operation][width][immediate],
                        bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool direct{};
                    if (!admit_raw_memory(operation != 0, segment, direct))
                        return false;
                    if (operation) direct = false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    bindings.push_back({baseline_template_library::P_DISPLACEMENT,
                        static_cast<u64>(static_cast<i64>(cell.ea.displacement))});
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                                            C::native_gpr_pin_hreg[cell.ea.index]});
                    if (operation)
                        bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                            static_cast<u64>(layout->hwrite)});
                    else if (!direct)
                        bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                            static_cast<u64>(layout->hread)});
                    appended = result.append(
                        library.scalar_bt_mem[operation][width][immediate][direct]
                                             [!cell.ea.address32][has_base]
                                             [has_index][cell.ea.scale],
                        bindings, error);
                }
