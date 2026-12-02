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
                        // RSQRT and RCP return an estimate from a table that differs between CPU makers, so a
                        // host's differs from the Pentium III's. The guest gets 1/sqrt(x) and 1/x rounded to
                        // nearest, a denormal input or result taken as zero and MXCSR unchanged, as the CI does.
                        u32 source = rm;
                        if (memory) {
                            // The load faults as the instruction would, before MXCSR changes.
                            if (scalar) body.bytes({0xf3, 0x45, 0x0f, 0x10, 0x08}); // movss xmm9,[r8]
                            else body.bytes({0x45, 0x0f, 0x28, 0x08}); // movaps xmm9,[r8]
                            source = 9;
                        }
                        const auto xmm_op = [&](u8 op, u32 to, u32 from) { // op xmm(to),xmm(from)
                            if (scalar) body.byte(0xf3);
                            const u32 prefix_rex = 0x40 | ((to >> 3) << 2) | (from >> 3);
                            if (prefix_rex != 0x40) body.byte(prefix_rex);
                            body.bytes({0x0f, op, static_cast<u8>(0xc0 | ((to & 7) << 3) | (from & 7))});
                        };
                        body.bytes({0x41, 0x0f, 0xae, 0x9f}); body.imm32(static_cast<u32>(l.estimate_saved_mxcsr)); // stmxcsr
                        body.bytes({0x41, 0x0f, 0xae, 0x97}); body.imm32(static_cast<u32>(l.estimate_mxcsr)); // ldmxcsr
                        u32 divisor = source;
                        if (so == 0x52) { xmm_op(0x51, 8, source); divisor = 8; } // sqrtss/sqrtps xmm8,source
                        const u32 result = so == 0x52 ? 9 : 8;
                        if (scalar) body.byte(0xf3);
                        body.bytes({0x45, 0x0f, 0x10, static_cast<u8>(0x87 | ((result & 7) << 3))}); // movss/movups xmm,[r15+one]
                        body.imm32(static_cast<u32>(l.estimate_one));
                        xmm_op(0x5e, result, divisor); // divss/divps
                        xmm_op(scalar ? 0x10 : 0x28, reg, result); // movss/movaps
                        body.bytes({0x41, 0x0f, 0xae, 0x97}); body.imm32(static_cast<u32>(l.estimate_saved_mxcsr)); // ldmxcsr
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
