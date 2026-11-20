// Hardware MM0..7 alias the x87 bank.
                nb->para_reject_reason = 5;
                if (!C::traits::isa_mmx || !c.osize32 || c.rep) return false;
                // An MMX instruction raises a pending unmasked x87 exception, #MF.
                if (!fp_errors && !(nb->snap_mask & C::NSM_FP_MASKED)) return false;
                required |= para_fpu_ok | (fp_errors ? 0 : C::NSM_FP_MASKED);
                const u32 mo = c.opcode2, src = c.modrm & 7;
                const bool memory = !c.ea.is_reg, shift = mo >= 0x71 && mo <= 0x73;
                if (shift && (memory || (sub != 2 && sub != 6 && !(sub == 4 && mo != 0x73)))) return false;
                if ((mo == 0xc5 || mo == 0xd7) && memory) return false;
                if (mo == 0xe7 && !memory) return false;
                if (mo == 0xf7) {
                    if (memory) return false;
                    const u32 seg = c.seg_override >= 0 ? c.seg_override : SEG_DS;
                    if (!admission(seg, true)) return false;
                    if (c.asize32) body.rr(0x89, 7, 8);
                    else body.bytes({0x44, 0x0f, 0xb7, 0xc7}); // movzx r8d,di
                    segment_address(seg, true, 8);
                    const auto site_count = sites.size();
                    fault(true, 8);
                    body.rr(0x89, 7, 10);
                    body.bytes({0x4c, 0x89, 0xc7}); // mov rdi,r8
                    if (sites.size() != site_count) {
                        markers.back().code_offset = body.code.size();
                        markers.back().recipe = saved_edi_recipe;
                        has_saved_edi_recipe = true;
                    }
                    body.bytes({0x0f, 0xf7, c.modrm});
                    body.rr(0x89, 10, 7);
                    if (!mmx_ready) body.store8(l.fmmx_raw_mask, 255);
                    mmx_ready = true;
                } else if (mo == 0x77) {
                    if (fp_errors) record_fault(false, FSK_FP_EXCEPTION);
                    body.bytes({0x0f, 0x77}); mmx_ready = false;
                } else {
                    const bool store = mo == 0x7e || mo == 0x7f || mo == 0xe7;
                    const u32 width = mo == 0xc4 ? 2 : mo == 0x6e || mo == 0x7e || (mo >= 0x60 && mo <= 0x62) ? 4 : 8;
                    if (memory) {
                        const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                        if (!admission(seg, store)) return false;
                        body.effective_address(c.ea); segment_address(seg, store, width);
                        fault(store, width);
                    }
                    const u32 reg = mo == 0xc5 || mo == 0xd7 ? body.pin(sub) : sub;
                    const u32 rm = memory ? 8 : (mo == 0x6e || mo == 0x7e || mo == 0xc4) ? body.pin(src) : src;
                    if (!memory && fp_errors) record_fault(false, FSK_FP_EXCEPTION);
                    const u32 rex = 0x40 | ((reg >> 3) << 2) | (rm >> 3);
                    if (rex != 0x40) body.byte(rex);
                    body.bytes({0x0f, mo, (memory ? 0 : 0xc0) | ((reg & 7) << 3) | (rm & 7)});
                    if (shift || mo == 0x70 || mo == 0xc4 || mo == 0xc5) body.byte(c.immediate0 & 255);
                    if (!mmx_ready) body.store8(l.fmmx_raw_mask, 255);
                    mmx_ready = true;
                }
