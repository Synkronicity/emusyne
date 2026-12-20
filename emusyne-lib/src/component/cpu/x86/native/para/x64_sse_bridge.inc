                nb->para_reject_reason = 5;
                const auto reject_sse = [&](const char *cause) {
#if defined(PC_CI_RUNTIME_PROFILES)
                    if (st->admission_census)
                        fprintf(stderr, "[x86-para-sse-reject] block=%08x cell=%u eip=%08x opcode=%02x modrm=%02x "
                            "cause=%s snapshot=%016llx fp-mode=%u host-bank=%u osize32=%u asize32=%u rep=%02x\n",
                            nb->dbg_eip, n, nb->dbg_eip + offset, c.opcode2, c.modrm, cause,
                            (unsigned long long)nb->snap_mask, (u32)nb->snap_x87mode,
                            (u32)st->x64_host_x87, (u32)c.osize32, (u32)c.asize32, c.rep);
#else
#endif
                    return false;
                };
                if (!st->x64_host_x87) return reject_sse("fp-bank-policy");
                if (!c.osize32) return reject_sse("operand-size");
                const u32 so = c.opcode2, src = c.modrm & 7;
                const bool scalar = c.rep == 0xf3, memory = !c.ea.is_reg;
                if (so == 0x18) {
                    if (scalar || !memory || sub > 3) return reject_sse("prefetch-encoding");
                    // PREFETCH is a non-faulting hint; no guest architectural effect.
                } else {
                    const u64 sse_mask = para_fpu_ok | C::NSM_SSE_NATIVE;
                    if (!(nb->snap_mask & C::NSM_SSE_NATIVE)) return reject_sse("execution-capability");
                    required |= sse_mask;
                    if (scalar && !(so == 0x10 || so == 0x11 || so == 0x2a || so == 0x2c || so == 0x2d ||
                        (so >= 0x51 && so <= 0x53) || so == 0x58 || so == 0x59 ||
                        (so >= 0x5c && so <= 0x5f) || so == 0xc2)) return reject_sse("scalar-encoding");
                    if ((so == 0x13 || so == 0x17 || so == 0x2b) && !memory) return reject_sse("memory-only-encoding");
                    if (so == 0x50 && memory) return reject_sse("register-only-encoding");
                    // An MMX operand raises a pending unmasked x87 exception, #MF.
                    if (!scalar && ((so == 0x2a && !memory) || so == 0x2c || so == 0x2d) && !fp_errors) {
                        if (!(nb->snap_mask & C::NSM_FP_MASKED)) return reject_sse("x87-unmasked");
                        required |= C::NSM_FP_MASKED;
                    }
                    const bool store = so == 0x11 || so == 0x13 || so == 0x17 || so == 0x29 || so == 0x2b;
                    const u32 width = scalar || so == 0x2e || so == 0x2f ? 4 :
                        so == 0x12 || so == 0x13 || so == 0x16 || so == 0x17 ||
                        so == 0x2a || so == 0x2c || so == 0x2d ? 8 : 16;
                    if (memory) {
                        const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                        if (!admission(seg, store)) return reject_sse("memory-capability");
                        body.effective_address(c.ea); segment_address(seg, store, width);
                        const bool aligned = width == 16 && so != 0x10 && so != 0x11;
                        const bool hardware_alignment = aligned &&
                            native_recovery::alignment_error_ready;
                        if (aligned && !hardware_alignment) {
                            // #GP-before-#PF ordering.
                            ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                            slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                            const bool save = (flags_live[n] & status_flags) != 0;
                            slow.on_stack = save;
                            if (save) body.byte(0x9c);
                            body.bytes({0x41, 0xf7, 0xc0}); body.imm32(15);
                            slow.patches.push_back(body.branch(5));
                            if (save) body.byte(0x9d);
                            ci_exits.push_back(std::move(slow));
                        }
                        fault(store, width, hardware_alignment ? FSK_ALIGNED_ACCESS : FSK_RAW_ACCESS);
                    }
                    const bool gp_source = scalar && so == 0x2a;
                    const bool gp_dest = so == 0x50 || (scalar && (so == 0x2c || so == 0x2d));
                    const u32 reg = gp_dest ? body.pin(sub) : sub;
                    const u32 rm = memory ? 8 : gp_source ? body.pin(src) : src;
                    if (!memory && fp_errors) record_fault(false, FSK_FP_EXCEPTION);
                    if (so == 0x52 || so == 0x53) {
                        // RSQRT and RCP: the Pentium III's estimates (x86_sse_estimates.h), the host's being another
                        // maker's. Twelve fraction bits from the core's table by the operand's top fraction bits (and
                        // RSQRT's exponent's lowest), with the exponent from the operand's; the specials by mask. SSE2
                        // on XMM8/XMM9 and R8/R9 alone: the guest's flags and MXCSR are left as they are.
                        u32 source = rm;
                        if (memory) {
                            // The load faults as the instruction would, before anything changes.
                            if (scalar) body.bytes({0xf3, 0x45, 0x0f, 0x10, 0x08}); // movss xmm9,[r8]
                            else body.bytes({0x45, 0x0f, 0x28, 0x08}); // movaps xmm9,[r8]
                            source = 9;
                        }
                        const bool root = so == 0x52;
                        enum : u32 { k_index, k_rcp, k_exponent, k_normal, k_sign, k_quiet, k_magnitude, k_below,
                                     k_root, k_root_exponent, k_negative, k_zero };
                        enum : u32 { t_x, t_normal, t_blend, t_value, t_magnitude };
                        const auto k = [&](u32 i) { return static_cast<u32>(l.estimate_k + 16 * i); };
                        const auto t = [&](u32 i) { return static_cast<u32>(l.estimate_t + 16 * i); };
                        const auto xm = [&](u8 op, u32 x, u32 at) { // op xmm(x),[r15+at] (66 0F op)
                            body.byte(0x66); body.byte(static_cast<u8>(0x41 | ((x >> 3) << 2)));
                            body.bytes({0x0f, op, static_cast<u8>(0x87 | ((x & 7) << 3))}); body.imm32(at);
                        };
                        const auto xx = [&](u8 op, u32 a, u32 b) { // op xmm(a),xmm(b) (66 0F op)
                            body.byte(0x66);
                            const u32 rex = 0x40 | ((a >> 3) << 2) | (b >> 3);
                            if (rex != 0x40) body.byte(static_cast<u8>(rex));
                            body.bytes({0x0f, op, static_cast<u8>(0xc0 | ((a & 7) << 3) | (b & 7))});
                        };
                        const auto shift = [&](u32 kind, u32 x, u8 by) { // psrld 2, psrad 4, pslld 6: xmm(x),by
                            body.byte(0x66); if (x >> 3) body.byte(0x41);
                            body.bytes({0x0f, 0x72, static_cast<u8>(0xc0 | (kind << 3) | (x & 7)), by});
                        };
                        // XMM9 takes the value in t_value where XMM8's mask is set (t_blend is spent).
                        const auto blend = [&] {
                            xm(0x7f, 8, t(t_blend)); xx(0xdf, 8, 9); xm(0x6f, 9, t(t_blend)); xm(0xdb, 9, t(t_value));
                            xx(0xeb, 9, 8);
                        };
                        xm(0x7f, source, t(t_x)); // movdqa [x],source
                        xm(0x6f, 8, t(t_x)); shift(2, 8, root ? 13 : 12); xm(0xdb, 8, k(k_index)); // the indices
                        xx(0xef, 9, 9);
                        const u32 table = static_cast<u32>(l.estimates + (root ? 4096 : 0));
                        for (u32 lane = 0; lane < (scalar ? 1u : 4u); ++lane) {
                            body.bytes({0x66, 0x45, 0x0f, 0xc5, 0xc0, static_cast<u8>(2 * lane)}); // pextrw r8d,xmm8
                            body.bytes({0x47, 0x0f, 0xb7, 0x8c, 0x47}); body.imm32(table); // movzx r9d,word [r15+r8*2+table]
                            body.bytes({0x66, 0x45, 0x0f, 0xc4, 0xc9, static_cast<u8>(2 * lane)}); // pinsrw xmm9,r9d
                        }
                        shift(6, 9, 11);
                        xm(0xfe, 9, k(root ? k_root : k_rcp));
                        xm(0x6f, 8, t(t_x));
                        if (root) { xm(0xfa, 8, k(k_normal)); shift(2, 8, 1); xm(0xdb, 8, k(k_root_exponent)); }
                        else xm(0xdb, 8, k(k_exponent));
                        xx(0xfa, 9, 8);
                        if (!root) { // below the smallest normal: zero, then the operand's sign
                            xm(0x6f, 8, k(k_normal)); xx(0x66, 8, 9); xx(0xdf, 8, 9);
                            xm(0x6f, 9, t(t_x)); xm(0xdb, 9, k(k_sign)); xx(0xeb, 9, 8);
                        }
                        xm(0x7f, 9, t(t_normal));
                        // The special operands' results: RCP's infinity gives its sign, RSQRT's other ones a signed zero
                        // or FFC00000; zero and denormals a signed infinity; a NaN, quieted.
                        xm(0x6f, 9, t(t_x));
                        if (root) { shift(4, 9, 31); xm(0xdb, 9, k(k_negative)); }
                        else xm(0xdb, 9, k(k_sign));
                        xm(0x6f, 8, t(t_x)); xm(0xdb, 8, k(k_magnitude)); xm(0x7f, 8, t(t_magnitude));
                        xm(0x6f, 8, t(t_x)); xm(0xdb, 8, k(k_sign)); xm(0xeb, 8, k(k_exponent)); xm(0x7f, 8, t(t_value));
                        xm(0x6f, 8, k(k_normal)); xm(0x66, 8, t(t_magnitude)); blend();
                        xm(0x6f, 8, t(t_x)); xm(0xeb, 8, k(k_quiet)); xm(0x7f, 8, t(t_value));
                        xm(0x6f, 8, t(t_magnitude)); xm(0x66, 8, k(k_exponent)); blend();
                        xm(0x7f, 9, t(t_value));
                        // Which lanes are special: RCP's exponent all zeros or all ones; RSQRT's not a positive normal.
                        if (root) {
                            xm(0x6f, 8, t(t_x)); xm(0x66, 8, k(k_below));
                            xm(0x6f, 9, k(k_exponent)); xm(0x66, 9, t(t_x)); xx(0xdb, 8, 9);
                            xx(0x76, 9, 9); xx(0xef, 8, 9);
                        } else {
                            xm(0x6f, 8, t(t_x)); xm(0xdb, 8, k(k_exponent)); xx(0x6f, 9, 8);
                            xm(0x76, 8, k(k_zero)); xm(0x76, 9, k(k_exponent)); xx(0xeb, 8, 9);
                        }
                        xm(0x6f, 9, t(t_normal));
                        blend();
                        if (scalar) body.bytes({0xf3, static_cast<u8>(0x41 | ((reg >> 3) << 2)), 0x0f, 0x10,
                                                static_cast<u8>(0xc1 | ((reg & 7) << 3))}); // movss reg,xmm9
                        else body.bytes({static_cast<u8>(0x41 | ((reg >> 3) << 2)), 0x0f, 0x28,
                                         static_cast<u8>(0xc1 | ((reg & 7) << 3))}); // movaps reg,xmm9
                    } else {
                        if (scalar) body.byte(0xf3);
                        const u32 rex = 0x40 | ((reg >> 3) << 2) | (rm >> 3);
                        if (rex != 0x40) body.byte(rex);
                        body.bytes({0x0f, so, (memory ? 0 : 0xc0) | ((reg & 7) << 3) | (rm & 7)});
                    }
                    if (so == 0xc2 || so == 0xc6) body.byte(c.immediate0 & 255);
                    if (so == 0x2e || so == 0x2f) { body.flags_written = true; }
                    if (!scalar && ((so == 0x2a && !memory) || so == 0x2c || so == 0x2d)) {
                        body.store8(l.fmmx_raw_mask, 255); mmx_ready = true;
                    }
                }
