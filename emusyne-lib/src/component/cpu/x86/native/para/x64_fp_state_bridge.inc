// FXSAVE/FXRSTOR misaligned: #GP.
                nb->para_reject_reason = 5;
                flush_note();
                const bool fx = op == 0x0f, memory = !c.ea.is_reg;
                if (fx) {
                    // CR4.OSFXSR: saves and loads MXCSR and XMM0-7 too.
                    if (!(nb->snap_mask & C::NSM_SSE_NATIVE)) return false;
                    required |= para_fpu_ok | C::NSM_SSE_NATIVE;
                }
                has_host_x87 = true; required |= host_x87_mask;
                // FXSAVE/FXRSTOR 512, FNSAVE/FRSTOR 108, FNSTENV/FLDENV 28, LDMXCSR/STMXCSR 4 bytes.
                const u32 width = !memory ? 0 : fx ? (sub <= 1 ? 512 : 4) : op == 0xdd                   ? 108 : 28;
                const bool store = memory && (fx ? (sub == 0 || sub == 3) : sub == 6);
                const bool image = width > 4;
                const auto exit_unless = [&](auto &&tests) {
                    ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                    slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                    const bool save = (flags_live[n] & status_flags) != 0;
                    slow.on_stack = save;
                    if (save) body.byte(0x9c);
                    tests([&](u32 cc) { slow.patches.push_back(body.branch(cc)); });
                    if (save) body.byte(0x9d);
                    ci_exits.push_back(std::move(slow));
                };
                const bool pending_exit = (fx && sub == 0) || (!fx && memory && sub == 6) || c.modrm == 0xe2;
                if (memory) {
                    const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                    if (image && segment_kind(seg, store) != 0) return false;
                    if (!admission(seg, store) || checked(store)) return false;
                    body.effective_address(c.ea);
                    if (!image) segment_address(seg, store, width);
                }

                if (pending_exit || image) {
                    if (pending_exit) { // FNSTSW neither waits nor changes state
                        body.bytes({0x48, 0x8d, 0x64, 0x24, 0xf8}); // lea rsp,[rsp-8]
                        body.bytes({0xdd, 0x3c, 0x24}); // fnstsw [rsp]
                        body.bytes({0x44, 0x0f, 0xb7, 0x0c, 0x24}); // movzx r9d,word [rsp]
                        body.bytes({0x48, 0x8d, 0x64, 0x24, 0x08}); // lea rsp,[rsp+8]
                    }
                    exit_unless([&](auto &&exit_if) {
                        if (pending_exit) { body.bytes({0x41, 0xf6, 0xc1, 0x80}); exit_if(5); } // test r9b,ES
                        if (image) {
                            body.rr(0x89, 8, 9); // mov r9d,r8d
                            body.bytes({0x41, 0x81, 0xe1}); body.imm32(0xfff); // and r9d,0xfff
                            if (fx) body.bytes({0x41, 0xc1, 0xc9, 4}); // ror r9d,4
                            body.bytes({0x41, 0x81, 0xf9}); body.imm32(fx ? (0x1000u - width) >> 4 : 0x1000u - width);
                            exit_if(7); // ja
                        }
                    });
                }
                // #PF, and FLDENV/FRSTOR's #MF: they wait.
                if (memory) fault(store, width);
                const auto load9 = [&](u32 base, i64 d, u32 bytes) {
                    if (bytes == 2) { body.byte(0x40 | 4 | (base >> 3)); body.bytes({0x0f, 0xb7}); body.memory_operand(9, base, d); }
                    else body.mem(0x8b, 9, base, d, bytes == 8);
                };

                const auto store9 = [&](u32 base, i64 d, u32 bytes) {
                    if (bytes == 2) body.byte(0x66);
                    body.mem(0x89, 9, base, d, bytes == 8);
                };

                const auto word_at = [&](i64 d, u32 value) { // mov word [r8+d],imm16
                    body.byte(0x66); body.mem(0xc7, 0, 8, d); body.byte(value & 255); body.byte(value >> 8);
                };
                // The 32-bit protected-mode environment's bytes 12-27: ins_off, ins_sel, opcode,
                // data_off, data_sel, 0; the reserved halves read as ones.
                const auto environment = [&] {
                    body.bytes({0xf3, 0x45, 0x0f, 0x6f}); body.memory_operand(10, 15, l.fins_off); // movdqu xmm10
                    body.bytes({0xf3, 0x45, 0x0f, 0x7f}); body.memory_operand(10, 8, 12); // movdqu [r8+12],xmm10
                    for (const i64 d : {2, 6, 10, 26}) word_at(d, 0xffff);
                };
                // FLDENV/FRSTOR/FXRSTOR load the pointers: FIP, FCS and FOP are the environment's
                // 12-19; FXSAVE's are apart.
                const auto load_pointers = [&](bool fxsave) {
                    if (fxsave) {
                        load9(8, 6, 2); store9(15, l.fopc, 2);
                        load9(8, 8, 4); store9(15, l.fins_off, 4);
                        load9(8, 12, 2); store9(15, l.fins_sel, 2);
                        load9(8, 16, 4); store9(15, l.fdata_off, 4);
                        load9(8, 20, 2); store9(15, l.fdata_sel, 2);
                    } else {
                        load9(8, 12, 8); store9(15, l.fins_off, 8);
                        load9(8, 20, 4); store9(15, l.fdata_off, 4);
                        load9(8, 24, 2); store9(15, l.fdata_sel, 2);
                    }
                };
                // FNINIT, FNSAVE: clears the note image.
                const auto clear_pointers = [&] {
                    body.mem(0xc7, 0, 15, l.fins_off, true); body.imm32(0);
                    body.mem(0xc7, 0, 15, l.fdata_off, true); body.imm32(0);
                };
                // The reserved-bit test of an MXCSR value: #GP.
                const auto mxcsr_valid = [&] {
                    exit_unless([&](auto &&exit_if) {
                        body.bytes({0x41, 0xf7, 0xc1}); body.imm32(~0xffbfu); exit_if(5); // test r9d,~0xffbf
                    });
                };
                if (!memory) {
                    body.bytes({0xdb, c.modrm}); // FNCLEX, FNINIT
                    if (c.modrm == 0xe3) clear_pointers();
                } else if (fx && sub == 2) { // LDMXCSR
                    load9(8, 0, 4); mxcsr_valid();
                    body.bytes({0x41, 0x51, 0x0f, 0xae, 0x14, 0x24, 0x41, 0x59}); // push r9; ldmxcsr [rsp]; pop r9
                } else if (fx && sub == 3) { // STMXCSR
                    body.bytes({0x41, 0x0f, 0xae, 0x18});
                } else if (fx && sub == 0) { // FXSAVE
                    body.bytes({0x41, 0x0f, 0xae, 0x00});
                    load9(15, l.fopc, 2); store9(8, 6, 2);
                    load9(15, l.fins_off, 4); store9(8, 8, 4);
                    load9(15, l.fins_sel, 2); store9(8, 12, 4); // FCS and its reserved word
                    load9(15, l.fdata_off, 4); store9(8, 16, 4);
                    load9(15, l.fdata_sel, 2); store9(8, 20, 4);
                    body.mem(0xc6, 0, 8, 5); body.byte(0);
                    body.mem(0xc7, 0, 8, 28); body.imm32(0xffbf); // MXCSR_MASK: no DAZ
                    for (u32 r = 0; r < 8; ++r) { // each register's bytes 10-15
                        word_at(42 + 16 * r, 0); body.mem(0xc7, 0, 8, 44 + 16 * r); body.imm32(0);
                    }
                    // Bytes 288-463: the host's XMM8-15 and what it leaves alone.
                    body.bytes({0x66, 0x45, 0x0f, 0xef, 0xd2}); // pxor xmm10,xmm10
                    for (u32 k = 0; k < 11; ++k) {
                        body.bytes({0x66, 0x45, 0x0f, 0x7f}); body.memory_operand(10, 8, 288 + 16 * k); // movdqa
                    }
                } else if (fx) { // FXRSTOR
                    load9(8, 24, 4); mxcsr_valid();
                    // It loads the host's XMM8-15 too.
                    body.bytes({0x48, 0x8d, 0x64, 0x24, 0xf0}); // lea rsp,[rsp-16]
                    body.bytes({0x66, 0x44, 0x0f, 0xd6, 0x34, 0x24}); // movq [rsp],xmm14
                    body.bytes({0x66, 0x44, 0x0f, 0xd6, 0x7c, 0x24, 0x08}); // movq [rsp+8],xmm15
                    body.bytes({0x41, 0x0f, 0xae, 0x08}); // fxrstor [r8]
                    body.bytes({0xf3, 0x44, 0x0f, 0x7e, 0x34, 0x24}); // movq xmm14,[rsp]
                    body.bytes({0xf3, 0x44, 0x0f, 0x7e, 0x7c, 0x24, 0x08}); // movq xmm15,[rsp+8]
                    body.bytes({0x48, 0x8d, 0x64, 0x24, 0x10}); // lea rsp,[rsp+16]
                    load_pointers(true);
                } else if (sub == 6) { // FNSTENV, FNSAVE
                    body.bytes({0x41, op, 0x30});
                    environment();
                    if (op == 0xdd) clear_pointers();
                } else { // FLDENV, FRSTOR
                    body.bytes({0x41, op, 0x20});
                    load_pointers(false);
                }
