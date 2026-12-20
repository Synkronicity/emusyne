            } else if (x87_memory < baseline_template_library::X87_FORMS) {
                using L = baseline_template_library;
                const u32 form = x87_memory;
                const bool write = baseline_x87_memory_write(form);
                const u32 width = baseline_x87_memory_width(form);
                const u32 segment = cell.seg_override < 0
                    ? static_cast<u32>(cell.ea.default_seg)
                    : static_cast<u32>(cell.seg_override);
                bool direct{};
                if (!admit_raw_memory(write, segment, direct)) return false;
                const bool has_base = cell.ea.base != 0xff;
                const bool has_index = cell.ea.index != 0xff;
                const u8 precision = build_state->x87precision;
                const u32 bank = precision == X87::core::NATIVE_FP32 ? 0u
                               : precision == X87::core::NATIVE_FP64            ? 1u : 2u;
                const bool linear_notes = !key_pm || (key_mode & 4);
                const u32 note = build_state->x87notemode == X87_NOTE_NONE ? 3u
                               : linear_notes                                         ? 2u : segmented_cell                                       ? 1u : 0u;
                const bool fpu_tested = (sse_ready & L::X87_PROVES_GUARD) != 0;
                const auto *composed = baseline_x87_compose(
                    library.x87_address[direct && !write][write][!cell.ea.address32][has_base]
                                       [has_index][cell.ea.scale][width],
                    fpu_tested ? library.x87_body_warm[form][bank][note]
                               : library.x87_body[form][bank][note], error);
                if (composed && !x87_run_live)
                    composed = baseline_x87_compose(library.x87_run_prologue, *composed, error);
                if (!composed) return false;
                x87_run_live = true;
                std::vector<native_ci::parameter> bindings;
                if (!bind_x87_service(bindings)) return false;
                const u64 x87_note = static_cast<u64>(((cell.opcode & 7u) << 8) | cell.modrm)
                                     << 48 | cell_offset;
                bindings.insert(bindings.end(), {
                    {L::P_DISPLACEMENT,
                     static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                    {write ? L::P_WRITE_WINDOW : L::P_READ_WINDOW,
                     static_cast<u64>(write ? layout->hwrite : layout->hread)},
                    {L::P_FSW, static_cast<u64>(layout->fsw)},
                    {L::P_FCW, static_cast<u64>(layout->fcw)},
                    {L::P_FTOP, static_cast<u64>(layout->ftop)},
                    {L::P_FTAG, static_cast<u64>(layout->ftag)},
                    {L::P_FST_F, static_cast<u64>(layout->fst_f)},
                    {L::P_FST_D, static_cast<u64>(layout->fst_d)},
                    {L::P_FWIDE, static_cast<u64>(layout->fwide)},
                    {L::P_FMMX_RAW, static_cast<u64>(layout->fmmx_raw_mask)},
                    {L::P_FHOST_PENDING, static_cast<u64>(layout->fhost_control_pending)},
                    {L::P_FHOST_VALID, static_cast<u64>(layout->fhost_control_valid)},
                    {L::P_FHOST_APPLIED, static_cast<u64>(layout->fhost_rounding_applied)},
                    {L::P_X87_NOTE, x87_note},
                    {L::P_CS_BASE, static_cast<u64>(layout->segd +
                        static_cast<i64>(SEG_CS) * layout->segd_stride + layout->sg_base)},
                    {L::P_NOTE_CS, static_cast<u64>(layout->cs)},
                    {L::P_NOTE_SEG, static_cast<u64>(layout->segsel[segment])},
                    {L::P_FNOTE_INS, static_cast<u64>(layout->fins_off)},
                    {L::P_FNOTE_DATA, static_cast<u64>(layout->fdata_off)},
                    {L::P_NSM_NARROW, C::NSM_X87_NARROW},
                    {L::P_NSM_WIDE, C::NSM_X87_WIDE}});
                if (has_base) bindings.push_back({L::P_BASE, C::native_gpr_pin_hreg[cell.ea.base]});
                if (has_index)
                    bindings.push_back({L::P_INDEX, C::native_gpr_pin_hreg[cell.ea.index]});
                std::erase_if(bindings, [&](const native_ci::parameter &bound) {
                    return !composed->has_parameter(bound.id);
                });
                appended = result.append(*composed, bindings, error);
                sse_ready |= L::X87_PROVES_GUARD;
            } else if (layout && artifact.snap_x87mode == 2 &&
                       baseline_x87_register_kind(cell) < baseline_template_library::X87R_KINDS) {
                using L = baseline_template_library;
                const u8 precision = build_state->x87precision;
                const u32 bank = precision == X87::core::NATIVE_FP32 ? 0u
                               : precision == X87::core::NATIVE_FP64            ? 1u : 2u;
                const bool linear_notes = !key_pm || (key_mode & 4);
                u32 note = build_state->x87notemode == X87_NOTE_NONE ? 2u
                         : linear_notes                                   ? 1u : 0u;
                if (note != 2u && n + 1 < artifact.icount &&
                    !(cell.prefix_cycles & C::decoded_cell_shadow_successor)) {
                    const cell_t &next = artifact.cells[n + 1];
                    const u32 next_kind = baseline_x87_register_kind(next);
                    if (next.exec != &C::cached_deferred_fetch && next_kind < L::X87R_KINDS &&
                        !(artifact.region && !artifact.region->sites[n + 1].local_retired) &&
                        library.x87_register[next_kind][bank][note].has_parameter(L::P_FNOTE_INS))
                        note = 2u;
                }
                const u32 register_kind = baseline_x87_register_kind(cell);
                const bool fpu_tested = (sse_ready & L::X87_PROVES_GUARD) != 0;
                const auto *form_body = fpu_tested
                    ? &library.x87_register_warm[register_kind][bank][note]
                    : &library.x87_register[register_kind][bank][note];
                if (!x87_run_live)
                    form_body = baseline_x87_compose(library.x87_run_prologue, *form_body, error);
                if (!form_body) return false;
                x87_run_live = true;
                const auto &body = *form_body;
                std::vector<native_ci::parameter> bindings;
                if (!bind_x87_service(bindings)) return false;
                const u64 x87_note = static_cast<u64>(((cell.opcode & 7u) << 8) | cell.modrm)
                                     << 48 | cell_offset;
                const u32 constant = cell.opcode == 0xD9 && cell.modrm >= 0xE8 &&
                                     cell.modrm <= 0xEE ? cell.modrm - 0xE8u : 0u;
                bindings.insert(bindings.end(), {
                    {L::P_X87_STI, static_cast<u64>(cell.modrm & 7u)},
                    {L::P_X87_AX, static_cast<u64>(C::native_gpr_pin_hreg[0])},
                    {L::P_X87_CONST,
                     std::bit_cast<u64>(X87::core::native_constants[constant])},
                    {L::P_FHOST_VALID, static_cast<u64>(layout->fhost_control_valid)},
                    {L::P_FHOST_APPLIED, static_cast<u64>(layout->fhost_rounding_applied)},
                    {L::P_FSW, static_cast<u64>(layout->fsw)},
                    {L::P_FCW, static_cast<u64>(layout->fcw)},
                    {L::P_FTOP, static_cast<u64>(layout->ftop)},
                    {L::P_FTAG, static_cast<u64>(layout->ftag)},
                    {L::P_FST_F, static_cast<u64>(layout->fst_f)},
                    {L::P_FST_D, static_cast<u64>(layout->fst_d)},
                    {L::P_FWIDE, static_cast<u64>(layout->fwide)},
                    {L::P_FMMX_RAW, static_cast<u64>(layout->fmmx_raw_mask)},
                    {L::P_FHOST_PENDING, static_cast<u64>(layout->fhost_control_pending)},
                    {L::P_X87_NOTE, x87_note},
                    {L::P_CS_BASE, static_cast<u64>(layout->segd +
                        static_cast<i64>(SEG_CS) * layout->segd_stride + layout->sg_base)},
                    {L::P_NOTE_CS, static_cast<u64>(layout->cs)},
                    {L::P_FNOTE_INS, static_cast<u64>(layout->fins_off)},
                    {L::P_NSM_NARROW, C::NSM_X87_NARROW},
                    {L::P_NSM_WIDE, C::NSM_X87_WIDE}});
                std::erase_if(bindings, [&](const native_ci::parameter &bound) {
                    return !body.has_parameter(bound.id);
                });
                appended = result.append(body, bindings, error);
                sse_ready |= L::X87_PROVES_GUARD;
            } else if (layout && cell.opcode >= 0xd8 && cell.opcode <= 0xdf && !cell.has_lock) {
                std::vector<native_ci::parameter> bindings;
                if (!bind_x87_service(bindings)) return false;
                std::erase_if(bindings, [&](const native_ci::parameter &bound) {
                    return !library.x87_call.has_parameter(bound.id);
                });
                appended = result.append(library.x87_call, bindings, error);
                x87_run_live = true;
            } else if (simd.form < baseline_template_library::SIMD_FORMS) {
                using L = baseline_template_library;
                const u8 checks = library.simd_checks[simd.form];
                const u8 proved = sse_ready & checks;
                const native_ci::instruction_template *body =
                    proved & L::SIMD_PROVES_ROUNDING ? &library.simd_hot[simd.form]
                    : proved & L::SIMD_PROVES_GUARD  ? &library.simd_warm[simd.form]
                                                     : &library.simd[simd.form];
                if (proved && build_state) build_state->baseline_sse_twins++;
                std::vector<native_ci::parameter> bindings;
                if (simd.memory) {
                    bool direct{};
                    if (!admit_raw_memory(simd.write, operand_segment, direct)) return false;
                    const bool has_base = cell.ea.base != 0xff;
                    const bool has_index = cell.ea.index != 0xff;
                    const u32 width = simd.width == 4 ? 1u : simd.width == 8 ? 2u : 4u;
                    body = baseline_x87_compose(
                        library.x87_address[direct && !simd.write][simd.write]
                                           [!cell.ea.address32][has_base][has_index]
                                           [cell.ea.scale][width],
                        *body, error);
                    if (!body) return false;
                    bindings.insert(bindings.end(), {
                        {L::P_DISPLACEMENT,
                         static_cast<u64>(static_cast<i64>(cell.ea.displacement))},
                        {simd.write ? L::P_WRITE_WINDOW : L::P_READ_WINDOW,
                         static_cast<u64>(simd.write ? layout->hwrite : layout->hread)}});
                    if (has_base)
                        bindings.push_back({L::P_BASE, C::native_gpr_pin_hreg[cell.ea.base]});
                    if (has_index)
                        bindings.push_back({L::P_INDEX, C::native_gpr_pin_hreg[cell.ea.index]});
                }
                if (body->has_parameter(L::P_SERVICE_SITE) &&
                    !bind_x87_service(bindings, reinterpret_cast<u64>(&baseline_simd_exact)))
                    return false;
                static_assert(sizeof(floatx80) == 16);
                const u8 precision = build_state->x87precision;
                const u64 bank_kind = artifact.snap_x87mode != 2 ? 0x100u
                                    : precision == X87::core::NATIVE_FP32        ? 0xffu : 0u;
                bindings.insert(bindings.end(), {
                    {L::P_FTOP, static_cast<u64>(layout->ftop)},
                    {L::P_FTAG, static_cast<u64>(layout->ftag)},
                    {L::P_FWIDE, static_cast<u64>(layout->fwide)},
                    {L::P_FMMX_RAW, static_cast<u64>(layout->fmmx_raw_mask)},
                    {L::P_FST_F, static_cast<u64>(layout->fst_f)},
                    {L::P_FST_D, static_cast<u64>(layout->fst_d)},
                    {L::P_FMMX, static_cast<u64>(layout->fmmx)},
                    {L::P_FST_RAW,
                     static_cast<u64>(layout->fst_raw + offsetof(floatx80, low))},
                    {L::P_X87_BANK_KIND, bank_kind},
                    {L::P_NSM_NARROW, C::NSM_X87_NARROW},
                    {L::P_NSM_WIDE, C::NSM_X87_WIDE},
                    {L::P_CR4, static_cast<u64>(layout->cr4)},
                    {L::P_MXCSR, static_cast<u64>(layout->mxcsr)},
                    {L::P_ESTIMATES, static_cast<u64>(layout->estimates) & 0xfff},
                    {L::P_ESTIMATES_PAGE, static_cast<u64>(layout->estimates) >> 12},
                    {L::P_ESTIMATES_ROOT_PAGE, (static_cast<u64>(layout->estimates) >> 12) + 1},
                    {L::P_SIMD_DST, static_cast<u64>(simd.dst)},
                    {L::P_SIMD_DST_HI, static_cast<u64>(simd.dst + 8)},
                    {L::P_SIMD_SRC, static_cast<u64>(simd.src)},
                    {L::P_SIMD_SRC_HI, static_cast<u64>(simd.src + 8)},
                    {L::P_SIMD_GPR, static_cast<u64>(C::native_gpr_pin_hreg[simd.gpr & 7])},
                    {L::P_SIMD_COUNT, simd.count},
                    {L::P_SIMD_INDEX_LO, simd.index_lo},
                    {L::P_SIMD_INDEX_HI, simd.index_hi}});
                std::erase_if(bindings, [&](const native_ci::parameter &bound) {
                    return !body->has_parameter(bound.id);
                });
                appended = result.append(*body, bindings, error);
                sse_ready |= checks & (artifact.snap_x87mode >= 1
                                           ? L::SIMD_PROVES_GUARD | L::SIMD_PROVES_ROUNDING
                                           : L::SIMD_PROVES_GUARD);
                if (checks & L::SIMD_PROVES_GUARD) sse_ready |= L::X87_PROVES_GUARD;
                if (body->has_parameter(L::P_FTAG) || body->has_parameter(L::P_FTOP) ||
                    body->has_parameter(L::P_FWIDE) || body->has_parameter(L::P_FMMX_RAW) ||
                    body->has_parameter(L::P_FSW))
                    x87_run_live = false;
            } else if (layout && C::traits::isa_sse && cell.opcode == 0x0f &&
                       cell.opcode2 == 0x18 && !cell.ea.is_reg && !cell.has_lock &&
                       !cell.rep && cell.osize32 == cs32 && ((cell.modrm >> 3) & 7) <= 3) {
                // PREFETCHNTA/T0/T1/T2: a hint that never reads or faults memory, and needs no
                // FPU or OSFXSR.
                appended = result.append(library.nop, {}, error);
            } else if (layout && C::traits::isa686 && cell.opcode == 0x0f &&
                       p6_hint_nop_0f(cell.opcode2) && !cell.has_lock) {
                // NOP Ev and the reserved NOPs: any prefix but LOCK, the operand never touched.
                appended = result.append(library.nop, {}, error);
            } else if (layout && cell.opcode == 0x0f && !cell.has_lock &&
                       ((C::traits::isa_mmx && original_mmx_0f(cell.opcode2)) ||
                        (C::traits::isa_fxsr && cell.opcode2 == 0xae) ||
                        (C::traits::isa_sse && katmai_simd_0f(cell.opcode2)))) {
                // MMX, SSE and FXSAVE/FXRSTOR/MXCSR
                std::vector<native_ci::parameter> bindings;
                if (!bind_x87_service(bindings, reinterpret_cast<u64>(&baseline_simd_exact)))
                    return false;
                std::erase_if(bindings, [&](const native_ci::parameter &bound) {
                    return !library.x87_call.has_parameter(bound.id);
                });
                appended = result.append(library.x87_call, bindings, error);
                x87_run_live = true;
