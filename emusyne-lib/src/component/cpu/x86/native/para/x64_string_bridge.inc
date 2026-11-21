                const bool copy = op == 0xa4 || op == 0xa5;
                const bool load = op == 0xac || op == 0xad;
                const bool compare = op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf;
                const bool reads_source = copy || load || op == 0xa6 || op == 0xa7;
                const bool destination = !load, writes_destination = destination && !compare;
                const u32 destination_base = writes_destination ? 15 : 14;
                const u32 source = c.seg_override >= 0 ? c.seg_override : SEG_DS;
                const u32 iteration = c.modeled_cycles;
                const bool a16 = !c.asize32;
                const i32 dst_kind = destination ? segment_kind(SEG_ES, writes_destination) : 0;
                const i32 src_kind = reads_source ? segment_kind(source, false) : 0;
                if ((c.rep && !iteration) ||
                   (destination && (!admission(SEG_ES, writes_destination) || (a16 && dst_kind == 1))) ||
                   (reads_source && (!admission(source, false) || (a16 && src_kind == 1)))) return false;
                const bool dst_based = destination && (a16 || dst_kind == 2);
                const bool src_based = reads_source && (a16 || src_kind == 2);
                // Win9x expand-down data segments: base zero, valid offsets strictly
                // above the limit.
                const u32 element = (op & 1) ? (c.osize32 ? 4u : 2u) : 1u;
                const auto expand_down_checks = [&] {
                    for (u32 side = 0; side < 2; ++side) {
                        const bool src = side == 0;
                        if (src ? !reads_source : !destination) continue;
                        const u32 seg = src ? source : SEG_ES;
                        if (segment_kind(seg, src ? false : writes_destination) != 1) continue;
                        const u32 reg = src ? 6 : 7;
                        const auto limit = l.segd + seg * l.segd_stride + l.sg_limit;
                        ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                        slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                        const bool save = (flags_live[n] & status_flags) != 0;
                        slow.on_stack = save;
                        if (save) body.byte(0x9c);
                        body.mem(0x3b, reg, 15, limit); slow.patches.push_back(body.branch(6)); // offset <= limit
                        if (c.rep) {
                            body.rr(0x89, reg, 8); // mov r8d,esi/edi
                            body.rr(0x89, 1, 9); // mov r9d,ecx
                            body.mem(0x8d, 9, 9, -1, true);
                            body.bytes({0x4d, 0x6b, 0xc9, element}); // imul r9,r9,element
                            body.bytes({0x4d, 0x29, 0xc8}); // sub r8,r9
                            body.mem(0x8b, 9, 15, limit);
                            body.bytes({0x4d, 0x39, 0xc8}); // cmp r8,r9
                            slow.patches.push_back(body.branch(0xe)); // jle
                        }
                        if (save) body.byte(0x9d);
                        ci_exits.push_back(std::move(slow));
                    }
                };
                const auto based_checks = [&] {
                    if (!src_based && !dst_based) return;
                    ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                    slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                    const bool save = (flags_live[n] & status_flags) != 0;
                    slow.on_stack = save;
                    if (save) body.byte(0x9c);
                    body.bytes({0x9c, 0x41, 0x58}); // pushfq; pop r8
                    body.bytes({0x41, 0xf7, 0xc0}); body.imm32(0x400); // test r8d,DF
                    slow.patches.push_back(body.branch(5));
                    if (!c.rep) body.mov_imm(9, 1);
                    else if (a16) body.bytes({0x44, 0x0f, 0xb7, 0xc9}); // movzx r9d,cx
                    else body.rr(0x89, 1, 9); // mov r9d,ecx
                    body.bytes({0x4d, 0x6b, 0xc9, static_cast<u8>(element)}); // imul r9,r9,element
                    for (u32 side = 0; side < 2; ++side) {
                        const bool src = side == 0;
                        if (src ? !src_based : !dst_based) continue;
                        const i64 sd = l.segd + (src ? source : SEG_ES) * l.segd_stride;
                        if (a16) body.bytes({0x44, 0x0f, 0xb7, static_cast<u8>(src ? 0xc6 : 0xc7)}); // movzx r8d,si/di
                        else body.rr(0x89, src ? 6 : 7, 8); // mov r8d,esi/edi
                        body.bytes({0x4f, 0x8d, 0x44, 0x08, 0xff}); // lea r8,[r8+r9-1]
                        body.mem(0x8b, 10, 15, sd + l.sg_limit);
                        body.bytes({0x4d, 0x39, 0xd0}); // cmp r8,r10
                        slow.patches.push_back(body.branch(7));
                        if (a16) {
                            body.bytes({0x49, 0x81, 0xf8}); body.imm32(0xffff); // cmp r8,0xffff
                            slow.patches.push_back(body.branch(7));
                        }
                        body.mem(0x8b, 10, 15, sd + l.sg_base);
                        body.bytes({0x4d, 0x01, 0xd0}); // add r8,r10
                        body.bytes({0x49, 0xc1, 0xe8, 32}); // shr r8,32
                        slow.patches.push_back(body.branch(5));
                    }
                    if (save) body.byte(0x9d);
                    ci_exits.push_back(std::move(slow));
                };
                // A forward-overlapping REP MOVS: the host sees no overlap, and Intel's fast strings
                // read ahead of the writes the copy depends on.
                const auto overlap_checks = [&] {
#if defined(PC_PARA_VIEWS)
                    return;
#endif
                    if (!copy || !c.rep || a16) return;
                    ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                    slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                    const bool save = (flags_live[n] & status_flags) != 0;
                    slow.on_stack = save;
                    if (save) body.byte(0x9c);
                    body.rr(0x89, 7, 8); // mov r8d,edi
                    body.rr(0x29, 6, 8); // sub r8d,esi
                    if (dst_based) body.mem(0x03, 8, 15, l.segd + SEG_ES * l.segd_stride + l.sg_base);
                    if (src_based) body.mem(0x2b, 8, 15, l.segd + source * l.segd_stride + l.sg_base);
                    body.rr(0x89, 1, 9); // mov r9d,ecx
                    body.bytes({0x4d, 0x6b, 0xc9, static_cast<u8>(element)}); // imul r9,r9,element
                    body.mem(0x8d, 10, 8, -1, true); // lea r10,[r8-1]
                    body.bytes({0x4d, 0x39, 0xca}); // cmp r10,r9
                    slow.patches.push_back(body.branch(2)); // jb
                    if (save) body.byte(0x9d);
                    ci_exits.push_back(std::move(slow));
                };
                const auto to_xmm = [&](u32 xmm, u32 reg) {
                    body.byte(0x66); body.byte(0x48 | ((xmm >> 3) << 2) | (reg >> 3));
                    body.bytes({0x0f, 0x6e, 0xc0 | ((xmm & 7) << 3) | (reg & 7)});
                };

                const auto from_xmm = [&](u32 reg, u32 xmm, bool wide = true) {
                    body.byte(0x66); body.byte(0x40 | (wide ? 8 : 0) | ((xmm >> 3) << 2) | (reg >> 3));
                    body.bytes({0x0f, 0x7e, 0xc0 | ((xmm & 7) << 3) | (reg & 7)});
                };

                const auto sub_xmm = [&](u32 dst, u32 src) {
                    body.byte(0x66); body.byte(0x40 | ((dst >> 3) << 2) | (src >> 3));
                    body.bytes({0x0f, 0xfb, 0xc0 | ((dst & 7) << 3) | (src & 7)});
                };

                const auto lea_add = [&](u32 reg, u32 index, u8 disp8) { // lea reg,[reg+index+disp8]
                    body.bytes({static_cast<u8>(0x48 | ((reg >> 3) << 2) | ((index >> 3) << 1) | (reg >> 3)), 0x8d,
                                static_cast<u8>((disp8 ? 0x44 : 0x04) | ((reg & 7) << 3)),
                                static_cast<u8>(((index & 7) << 3) | (reg & 7))});
                    if (disp8) body.byte(disp8);
                };

                const auto movzx16 = [&](u32 reg) {
                    body.bytes({0x0f, 0xb7, static_cast<u8>(0xc0 | ((reg & 7) << 3) | (reg & 7))});
                };

                const auto rebase = [&](u32 reg, u32 window, u32 seg, u32 upper) {
                    body.rr(0x89, reg, reg); // mov esi,esi
                    if (a16) {
                        body.rr(0x89, reg, upper); // mov r8d,esi
                        movzx16(reg); // movzx esi,si
                        body.rr(0x89, reg, 10); // mov r10d,esi
                        body.bytes({0x49, 0xf7, 0xd2}); // not r10
                        body.bytes({0x4f, 0x8d, static_cast<u8>(0x44 | ((upper & 7) << 3)),
                                    static_cast<u8>(0x10 | (upper & 7)), 0x01}); // lea r8,[r8+r10+1]
                    }
                    body.mem(0x8b, 10, 15, l.segd + seg * l.segd_stride + l.sg_base);
                    lea_add(reg, 10, 0);
                    from_xmm(10, window);
                    lea_add(reg, 10, 0);
                };

                const auto unbase = [&](u32 reg, u32 seg, u32 upper) {
                    body.mem(0x8b, 10, 15, l.segd + seg * l.segd_stride + l.sg_base);
                    body.bytes({0x49, 0xf7, 0xd2}); // not r10
                    lea_add(reg, 10, 1); // lea reg,[reg+r10+1]
                    if (a16) { movzx16(reg); lea_add(reg, upper, 0); }
                    body.rr(0x89, reg, reg);
                };
                u32 cycle_shift = 0;
                for (u32 cost = iteration; cost > 1; cost >>= 1) ++cycle_shift;
                const bool pow2_cost = iteration && !(iteration & (iteration - 1));
                const u32 reciprocal = pow2_cost ? 0 : static_cast<u32>(((1ull << 32) + iteration - 1) / iteration);
                const auto scale_cycles = [&](u32 xmm, bool right, bool live) {
                    if (pow2_cost) {
                        if (cycle_shift) body.bytes({0x66, 0x41, 0x0f, 0x73,
                            (right ? 0xd0u : 0xf0u) | (xmm & 7), cycle_shift});
                        return;
                    }
                    if (live) body.byte(0x9c);
                    from_xmm(10, xmm);
                    body.bytes({0x4d, 0x69, 0xd2}); body.imm32(right ? reciprocal : iteration); // imul r10,r10,k
                    if (right) {
                        body.bytes({0x49, 0xc1, 0xea, 32}); // shr r10,32
                        from_xmm(8, 8);
                        body.bytes({0x4d, 0x39, 0xc2}); // cmp r10,r8
                        body.bytes({0x4d, 0x0f, 0x47, 0xd0}); // cmova r10,r8
                        body.mov_imm(9, 1);
                        body.bytes({0x4d, 0x85, 0xd2}); // test r10,r10
                        body.bytes({0x4d, 0x0f, 0x44, 0xd1}); // cmovz r10,r9
                    }
                    to_xmm(xmm, 10);
                    if (live) body.byte(0x9d);
                };
                const bool live_in = (flags_live[n] & status_flags) != 0;
                const bool live_out = (flags_live[n + 1] & status_flags) != 0;
                size_t zero = 0;
                if (st->real_ts) x64::ts_border_enter_neutral(body, l.guest_ts);
                if (!c.rep) { expand_down_checks(); based_checks(); }

                if (c.rep) {
                    zero = body.count_branch(true, a16); // a 16-bit REP counts CX
                    expand_down_checks();
                    based_checks();
                    overlap_checks();
                    if (a16) {
                        body.bytes({0x44, 0x0f, 0xb7, 0xc9}); // movzx r9d,cx
                        body.rr(0x89, 1, 10); body.rr(0x89, 9, 8); // mov r10d,ecx; mov r8d,r9d
                        body.bytes({0x49, 0xf7, 0xd0, 0x4f, 0x8d, 0x54, 0x02, 0x01}); // not r8; lea r10,[r10+r8+1]
                        body.mem(0x89, 10, 15, l.string_count_upper);
                        to_xmm(8, 9);
                    } else { body.rr(0x89, 1, 9); to_xmm(8, 9); }
                }

                if (c.rep && !exit_deadline) {
                    to_xmm(9, 9); from_xmm(1, 9);
                } else if (c.rep) {
                    body.bytes({0x4d, 0x89, 0xe9, 0x49, 0xf7, 0xd1}); // mov r9,r13; not r9
                    body.mem(0x8d, 9, 9, 1 - static_cast<i64>(prefix), true);
                    if (iteration > 1) {
                        body.bytes({0x66, 0x45, 0x0f, 0x6f, 0xe0}); // movdqa xmm12,xmm8
                        scale_cycles(12, false, live_in);
                    }
                    to_xmm(9, 9); sub_xmm(9, iteration > 1 ? 12 : 8);
                    body.bytes({0x66, 0x41, 0x0f, 0x50, 0xc9}); // movmskpd ecx,xmm9
                    const auto all = body.count_branch(true);
                    body.mem(0x8d, 8, 9, -1, true); to_xmm(9, 8);
                    body.bytes({0x66, 0x41, 0x0f, 0x50, 0xc9});
                    const auto positive = body.count_branch(true);
                    body.mov_imm(9, 1); body.bind(positive);
                    if (iteration > 1) body.mem(0x8d, 9, 9, iteration - 1, true);
                    to_xmm(9, 9); scale_cycles(9, true, live_in);
                    body.byte(0xe9); const auto selected = body.code.size(); body.imm32(0);
                    body.bind(all); from_xmm(9, 8); to_xmm(9, 9); body.bind(selected);
                    from_xmm(1, 9);
                }

                if (reads_source) {
                    if (src_based) rebase(6, 14, source, 8);
                    else {
                        body.rr(0x89, 6, 6); from_xmm(8, 14);
                        body.bytes({0x4a, 0x8d, 0x34, 0x06}); // lea rsi,[rsi+r8]
                    }
                }

                if (destination) {
                    if (dst_based) rebase(7, destination_base, SEG_ES, 9);
                    else {
                        body.rr(0x89, 7, 7); from_xmm(10, destination_base);
                        lea_add(7, 10, 0); // lea rdi,[rdi+r10]
                    }
                }
                fault_site site{offset, prefix, C::decoded_prefix_cycles(c),
                                nb->ci_cell(n), 0, 1, FSK_RAW_ACCESS};
                site.x64_native_flags = true; site.x64_string_opcode = op;
                site.x64_string_based = static_cast<u8>((src_based ? 1 : 0) | (dst_based ? 2 : 0) | (a16 ? 4 : 0));
                site.x64_string_segs = static_cast<u8>((source << 4) | SEG_ES);
                if (c.rep) {
                    site.decoded_cycles = 0; site.x64_rep_recipe_slot = 10;
                }
                markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 8, static_cast<u16>(c.rep ? 2 : 0)});
                sites.push_back(site);
                if (c.rep) body.byte(compare ? c.rep : 0xf3); // data movement ignores the REP condition bit
                if ((op & 1) && !c.osize32) body.byte(0x66);
                body.byte(op);
                if (compare) body.flags_written = true;
                if (reads_source) {
                    to_xmm(12, 6); sub_xmm(12, 14); from_xmm(6, 12, false);
                    if (src_based) unbase(6, source, 8);
                }

                if (destination) {
                    to_xmm(12, 7); sub_xmm(12, destination_base); from_xmm(7, 12, false);
                    if (dst_based) unbase(7, SEG_ES, 9);
                }

                if (c.rep) {
                    // A compare may stop: hardware RCX contains the unexecuted part.
                    if (compare) { to_xmm(12, 1); sub_xmm(9, 12); }
                    sub_xmm(8, 9); from_xmm(1, 8, false);
                    if (a16) { body.mem(0x8b, 10, 15, l.string_count_upper); lea_add(1, 10, 0); }
                    scale_cycles(9, false, live_out);
                    from_xmm(10, 9); body.bytes({0x4f, 0x8d, 0x2c, 0x2a}); // lea r13,[r10+r13]
                    if (!exit_deadline) {
                        body.mem(0x8d, 13, 13, -static_cast<i64>(iteration), true);
                    } else {
                        body.mem(0x8d, 13, 13, static_cast<i64>(prefix), true);
                        const auto exhausted = body.deadline_neutral();
                        rep_exits.push_back({exhausted, offset, next, prefix, n + 1, iteration, compare ? (c.rep == 0xf3 ? 4 : 5) : -1});
                        body.mem(0x8d, 13, 13, -static_cast<i64>(prefix) - iteration, true);
                    }
                    body.bind(zero);
                }
                if (st->real_ts) x64::ts_border_leave_neutral(body, l.guest_ts);
