            } else if (X86_JIT_FLAG_NZCV && cell.has_modrm && cell.has_ea &&
                       !cell.has_lock && !cell.rep &&
                       (((cell.opcode == 0x69 || cell.opcode == 0x6b) &&
                         cell.immediate_count == 1) ||
                        (cell.opcode == 0x0f && cell.opcode2 == 0xaf &&
                         !cell.immediate_count))) {
                const bool immediate = cell.opcode != 0x0f;
                const u32 width = cell.osize32 ? 1u : 0u;
                const u32 destination = (cell.modrm >> 3) & 7;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[destination]}};
                if (immediate) {
                    const u64 value = cell.opcode == 0x6b
                        ? static_cast<u64>(static_cast<i64>(
                              static_cast<i8>(cell.immediate0)))
                        : cell.osize32
                        ? static_cast<u64>(static_cast<i64>(
                              static_cast<i32>(cell.immediate0)))
                        : static_cast<u64>(static_cast<i64>(
                              static_cast<i16>(cell.immediate0)));
                    bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                        value});
                } else {
                    bindings.push_back({baseline_template_library::P_MULTIPLIER,
                                        C::native_gpr_pin_hreg[destination]});
                }
                if (cell.ea.is_reg) {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(
                        library.scalar_imul_reg[width][immediate],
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
                        library.scalar_imul_mem[width][direct]
                                               [!cell.ea.address32]
                                               [has_base][has_index]
                                               [cell.ea.scale][immediate],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && cell.opcode == 0x0f &&
                       (cell.opcode2 == 0xa4 || cell.opcode2 == 0xa5 ||
                        cell.opcode2 == 0xac || cell.opcode2 == 0xad) &&
                       !cell.rep && !cell.has_lock && cell.has_modrm &&
                       cell.has_ea &&
                       (((cell.opcode2 & 1) == 0 && cell.immediate_count == 1) ||
                        ((cell.opcode2 & 1) != 0 && !cell.immediate_count))) {
                const u32 direction = cell.opcode2 >= 0xac ? 1u : 0u;
                const u32 width = cell.osize32 ? 1u : 0u;
                const bool from_cl = (cell.opcode2 & 1) != 0;
                const u32 source = (cell.modrm >> 3) & 7;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_SOURCE,
                     C::native_gpr_pin_hreg[source]}};
                if (from_cl)
                    bindings.push_back({baseline_template_library::P_COUNT,
                                        C::native_gpr_pin_hreg[1]});
                else
                    bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                        cell.immediate0 & 31u});
                if (cell.ea.is_reg) {
                    bindings.push_back({
                        baseline_template_library::P_DESTINATION,
                        C::native_gpr_pin_hreg[cell.modrm & 7]});
                    appended = result.append(
                        library.scalar_dshift_reg[direction][width][from_cl],
                        bindings, error);
                } else {
                    const u32 segment = cell.seg_override < 0
                        ? static_cast<u32>(cell.ea.default_seg)
                        : static_cast<u32>(cell.seg_override);
                    bool ignored_direct{};
                    if (!admit_raw_memory(true, segment, ignored_direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    bindings.push_back({
                        baseline_template_library::P_DISPLACEMENT,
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
                        library.scalar_dshift_mem[direction][width]
                                                 [!cell.ea.address32]
                                                 [has_base][has_index]
                                                 [cell.ea.scale][from_cl],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && !cell.rep && !cell.has_lock &&
                       cell.has_modrm && cell.has_ea &&
                       (((cell.opcode == 0xc0 || cell.opcode == 0xc1) &&
                         cell.immediate_count == 1) ||
                        ((cell.opcode >= 0xd0 && cell.opcode <= 0xd3) &&
                         !cell.immediate_count))) {
                const u32 operation = (cell.modrm >> 3) & 7;
                const u32 width = !(cell.opcode & 1)
                    ? 0u : cell.osize32 ? 2u : 1u;
                const bool from_cl = (cell.opcode & 2) != 0;
                const u64 count = cell.opcode == 0xc0 || cell.opcode == 0xc1
                    ? cell.immediate0 & 31u : 1u;
                if (cell.ea.is_reg) {
                    const u8 encoded_destination = cell.modrm & 7;
                    const bool high = width == 0 && encoded_destination >= 4;
                    std::vector<native_ci::parameter> bindings{
                        {baseline_template_library::P_DESTINATION,
                         C::native_gpr_pin_hreg[
                             high ? encoded_destination - 4
                                  : encoded_destination]}};
                    if (from_cl)
                        bindings.push_back({baseline_template_library::P_SOURCE,
                                            C::native_gpr_pin_hreg[1]});
                    else
                        bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                            count});
                    appended = result.append(
                        library.scalar_shift_reg[operation][width][high][from_cl],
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
                         static_cast<u64>(static_cast<i64>(
                             cell.ea.displacement))},
                        {baseline_template_library::P_READ_WINDOW,
                         static_cast<u64>(layout->hread)},
                        {baseline_template_library::P_WRITE_WINDOW,
                         static_cast<u64>(layout->hwrite)}};
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                            C::native_gpr_pin_hreg[cell.ea.index]});
                    if (from_cl)
                        bindings.push_back({baseline_template_library::P_SOURCE,
                                            C::native_gpr_pin_hreg[1]});
                    else
                        bindings.push_back({baseline_template_library::P_IMMEDIATE,
                                            count});
                    appended = result.append(
                        library.scalar_shift_mem[operation][width]
                                                [!cell.ea.address32]
                                                [has_base][has_index]
                                                [cell.ea.scale][from_cl],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && !cell.rep &&
                       (((cell.opcode >= 0x40 && cell.opcode <= 0x4f) &&
                         !cell.has_modrm && !cell.immediate_count &&
                         !cell.has_lock) ||
                        ((cell.opcode == 0xfe || cell.opcode == 0xff) &&
                         cell.has_modrm && cell.has_ea &&
                         ((cell.modrm >> 3) & 7) <= 1 &&
                         !cell.immediate_count) ||
                        ((cell.opcode == 0xf6 || cell.opcode == 0xf7) &&
                         cell.has_modrm && cell.has_ea &&
                         ((cell.modrm >> 3) & 7) >= 2 &&
                         ((cell.modrm >> 3) & 7) <= 3 &&
                         !cell.immediate_count))) {
                u32 operation{}, width{};
                u8 encoded_destination{};
                bool memory = false;
                if (cell.opcode >= 0x40 && cell.opcode <= 0x4f) {
                    operation = (cell.opcode & 8) ? 1u : 0u;
                    width = cell.osize32 ? 2u : 1u;
                    encoded_destination = cell.opcode & 7;
                } else {
                    const u32 subop = (cell.modrm >> 3) & 7;
                    operation = subop;
                    width = cell.opcode == 0xfe || cell.opcode == 0xf6
                        ? 0u : cell.osize32 ? 2u : 1u;
                    encoded_destination = cell.modrm & 7;
                    memory = !cell.ea.is_reg;
                }
                if (cell.has_lock && !memory) {
                    error = "LOCKed unary register stencil is illegal";
                    return false;
                }
                if (!memory) {
                    const bool high = width == 0 && encoded_destination >= 4;
                    const std::array bindings{
                        native_ci::parameter{
                            baseline_template_library::P_DESTINATION,
                            C::native_gpr_pin_hreg[
                                high ? encoded_destination - 4
                                     : encoded_destination]}};
                    appended = result.append(
                        library.scalar_unary_reg[operation][width][high],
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
                         static_cast<u64>(static_cast<i64>(
                             cell.ea.displacement))},
                        {baseline_template_library::P_WRITE_WINDOW,
                         static_cast<u64>(layout->hwrite)}};
                    if (has_base)
                        bindings.push_back({baseline_template_library::P_BASE,
                            C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({baseline_template_library::P_INDEX,
                            C::native_gpr_pin_hreg[cell.ea.index]});
                    appended = result.append(
                        library.scalar_unary_mem[operation][width]
                                                 [!cell.ea.address32]
                                                 [has_base][has_index]
                                                 [cell.ea.scale],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && !cell.has_lock && !cell.rep &&
                       (((cell.opcode <= 0x3d && (cell.opcode & 7) <= 5) &&
                         (((cell.opcode & 7) >= 4 && cell.immediate_count == 1 &&
                          !cell.has_modrm) ||
                          ((cell.opcode & 7) < 4 && cell.has_modrm &&
                           (cell.modrm >> 6) == 3 && !cell.immediate_count))) ||
                        ((cell.opcode == 0x80 || cell.opcode == 0x81 ||
                          cell.opcode == 0x82 || cell.opcode == 0x83) &&
                         cell.has_modrm && (cell.modrm >> 6) == 3 &&
                         cell.immediate_count == 1) ||
                        ((cell.opcode == 0x84 || cell.opcode == 0x85) &&
                         cell.has_modrm && (cell.modrm >> 6) == 3 &&
                         !cell.immediate_count) ||
                        ((cell.opcode == 0xa8 || cell.opcode == 0xa9) &&
                         !cell.has_modrm && cell.immediate_count == 1) ||
                        ((cell.opcode == 0xf6 || cell.opcode == 0xf7) &&
                         cell.has_modrm && (cell.modrm >> 6) == 3 &&
                         ((cell.modrm >> 3) & 7) <= 1 &&
                         cell.immediate_count == 1))) {
                u32 operation{}, width{};
                u8 destination{}, source{};
                bool immediate = false;
                if (cell.opcode <= 0x3d) {
                    operation = cell.opcode >> 3;
                    const u32 form = cell.opcode & 7;
                    width = form & 1 ? (cell.osize32 ? 2u : 1u) : 0u;
                    immediate = form >= 4;
                    if (immediate) destination = 0;
                    else {
                        const u8 reg = (cell.modrm >> 3) & 7;
                        const u8 rm = cell.modrm & 7;
                        const bool destination_is_reg = (form & 2) != 0;
                        destination = destination_is_reg ? reg : rm;
                        source = destination_is_reg ? rm : reg;
                    }
                } else if (cell.opcode >= 0x80 && cell.opcode <= 0x83) {
                    operation = (cell.modrm >> 3) & 7;
                    width = (cell.opcode == 0x80 || cell.opcode == 0x82)
                        ? 0u : cell.osize32 ? 2u : 1u;
                    destination = cell.modrm & 7;
                    immediate = true;
                } else if (cell.opcode == 0x84 || cell.opcode == 0x85) {
                    operation = 8;
                    width = cell.opcode == 0x84 ? 0u : cell.osize32 ? 2u : 1u;
                    destination = cell.modrm & 7;
                    source = (cell.modrm >> 3) & 7;
                } else if (cell.opcode == 0xa8 || cell.opcode == 0xa9) {
                    operation = 8;
                    width = cell.opcode == 0xa8 ? 0u : cell.osize32 ? 2u : 1u;
                    destination = 0;
                    immediate = true;
                } else {
                    operation = 8;
                    width = cell.opcode == 0xf6 ? 0u : cell.osize32 ? 2u : 1u;
                    destination = cell.modrm & 7;
                    immediate = true;
                }
                const bool destination_high = width == 0 && destination >= 4;
                const bool source_high = width == 0 && source >= 4;
                const u8 destination_pin = destination_high ? destination - 4 : destination;
                const u8 source_pin = source_high ? source - 4 : source;
                std::vector<native_ci::parameter> bindings{
                    {baseline_template_library::P_DESTINATION,
                     C::native_gpr_pin_hreg[destination_pin]}};
                if (immediate) {
                    const u64 value = cell.opcode == 0x83
                        ? static_cast<u64>(static_cast<i64>(
                              static_cast<i8>(cell.immediate0)))
                        : cell.immediate0;
                    bindings.push_back({baseline_template_library::P_IMMEDIATE, value});
                    appended = result.append(
                        library.scalar_alu_imm[operation][width][destination_high],
                        bindings, error);
                } else {
                    bindings.push_back({baseline_template_library::P_SOURCE,
                                        C::native_gpr_pin_hreg[source_pin]});
                    appended = result.append(
                        library.scalar_alu_rr[operation][width]
                                             [source_high][destination_high],
                        bindings, error);
                }
            } else if (X86_JIT_FLAG_NZCV && !cell.rep &&
                       cell.has_modrm && cell.has_ea && !cell.ea.is_reg &&
                       (((cell.opcode <= 0x3b && (cell.opcode & 7) <= 3) &&
                         !cell.immediate_count) ||
                        ((cell.opcode == 0x80 || cell.opcode == 0x81 ||
                          cell.opcode == 0x82 || cell.opcode == 0x83) &&
                         cell.immediate_count == 1) ||
                        ((cell.opcode == 0x84 || cell.opcode == 0x85) &&
                         !cell.immediate_count) ||
                        ((cell.opcode == 0xf6 || cell.opcode == 0xf7) &&
                         ((cell.modrm >> 3) & 7) <= 1 &&
                         cell.immediate_count == 1))) {
                u32 operation{}, width{};
                bool memory_destination = true;
                bool immediate = false;
                u8 encoded_register{};
                if (cell.opcode <= 0x3b) {
                    operation = cell.opcode >> 3;
                    const u32 form = cell.opcode & 7;
                    width = form & 1 ? (cell.osize32 ? 2u : 1u) : 0u;
                    memory_destination = form < 2;
                    encoded_register = (cell.modrm >> 3) & 7;
                } else if (cell.opcode >= 0x80 && cell.opcode <= 0x83) {
                    operation = (cell.modrm >> 3) & 7;
                    width = cell.opcode == 0x80 || cell.opcode == 0x82
                        ? 0u : cell.osize32 ? 2u : 1u;
                    immediate = true;
                } else if (cell.opcode == 0x84 || cell.opcode == 0x85) {
                    operation = 8;
                    width = cell.opcode == 0x84 ? 0u
                                                : cell.osize32          ? 2u : 1u;
                    encoded_register = (cell.modrm >> 3) & 7;
                } else {
                    operation = 8;
                    width = cell.opcode == 0xf6 ? 0u
                                                : cell.osize32          ? 2u : 1u;
                    immediate = true;
                }
                // Only memory-destination ALU operations through XOR are lockable.
                if (cell.has_lock && (!memory_destination || operation >= 7)) {
                    error = "LOCKed scalar ALU stencil has a non-writable destination";
                    return false;
                }
                const bool compare = operation >= 7;
                const bool write = memory_destination && !compare;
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
                if (write)
                    bindings.push_back({baseline_template_library::P_WRITE_WINDOW,
                                        static_cast<u64>(layout->hwrite)});
                else if (!direct)
                    bindings.push_back({baseline_template_library::P_READ_WINDOW,
                                        static_cast<u64>(layout->hread)});
                const u32 address16 = !cell.ea.address32;
                if (!memory_destination) {
                    const bool high = width == 0 && encoded_register >= 4;
                    bindings.push_back({baseline_template_library::P_DESTINATION,
                        C::native_gpr_pin_hreg[high ? encoded_register - 4
                                                   : encoded_register]});
                    appended = result.append(
                        library.scalar_alu_reg_mem[operation][width][high][direct]
                                                  [address16][has_base][has_index]
                                                  [cell.ea.scale],
                        bindings, error);
                } else if (immediate) {
                    const u64 value = cell.opcode == 0x83
                        ? static_cast<u64>(static_cast<i64>(
                              static_cast<i8>(cell.immediate0)))
                        : cell.immediate0;
                    bindings.push_back({baseline_template_library::P_IMMEDIATE, value});
                    appended = result.append(
                        library.scalar_alu_mem_imm[operation][width][direct]
                                                  [address16][has_base][has_index]
                                                  [cell.ea.scale],
                        bindings, error);
                } else {
                    const bool high = width == 0 && encoded_register >= 4;
                    bindings.push_back({baseline_template_library::P_SOURCE,
                        C::native_gpr_pin_hreg[high ? encoded_register - 4
                                                   : encoded_register]});
                    appended = result.append(
                        library.scalar_alu_mem_reg[operation][width][high][direct]
                                                  [address16][has_base][has_index]
                                                  [cell.ea.scale],
                        bindings, error);
                }
