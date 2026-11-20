body.flags_written = body.df_written = true;
body.bytes({0x9c, 0x41, 0x5a, 0xfc});
body.export_flags(l, body);
if (st->real_ts) x64::ts_border_enter(body, l.guest_ts);
for (u32 r = 0; r < 8; ++r) body.mem(0x89, body.pin(r), 15, l.reg[r]);
body.store8(l.gpr_pins_live, 0);
emit_x64_x87_ownership(body, st, true);

body.materialize_clock(l);
body.store8(l.d_acpl, 255);
body.mov_imm(8, 0); body.mem(0x89, 8, 15, l.d_reset, true);
body.mem(0x8b, 8, 15, l.cycles, true);
body.mem(0x89, 8, 15, l.fault_cycle_base, true);
body.mem(0x8d, 8, 8, prefix, true); body.mem(0x89, 8, 15, l.cycles, true);
body.mem(0x8b, 8, 15, l.eip);
body.mem(0x8d, 9, 8, offset);
body.mem(0x89, 9, 15, l.sr_eip); body.mem(0x89, 9, 15, l.d_start_ip);
body.mem(0x8d, 8, 8, next); body.mem(0x89, 8, 15, l.eip);
body.mov_imm(8, C::decoded_prefix_cycles(c)); body.mem(0x89, 8, 15, l.d_cyc);
body.store8(l.d_asize32, c.asize32 ? 1 : 0); body.store8(l.restart_eip_only, 1);
body.mov_imm(8, prefix); body.mem(0x89, 8, 15, l.settle_prefix);

body.bytes({0x48, 0x83, 0xec, 32, 0x4c, 0x89, 0xf9}); // shadow space
body.mov_imm(2, static_cast<u8>(c.immediate0));
#if defined(_WIN32)
body.mem(0x8b, 8, 15, l.native_pointer +
    native_pointer_index(reinterpret_cast<const void *>(&h_hypercall)) * sizeof(void *), true);
#else
body.mov64(8, reinterpret_cast<u64>(para_c_entry(&h_para_hypercall)));
#endif
body.bytes({0x41, 0xff, 0xd0});
markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 0, 0});
sites.push_back({offset, prefix, C::decoded_prefix_cycles(c), nb->ci_cell(n),
                 UINT16_MAX, static_cast<u8>(c.asize32), FSK_HELPER_RETURN});
body.bytes({0x48, 0x83, 0xc4, 32});

for (u32 r = 0; r < 8; ++r) body.mem(0x8b, body.pin(r), 15, l.reg[r]);
body.store8(l.gpr_pins_live, 1);
emit_x64_x87_ownership(body, st, false);
#if defined(PC_PARA_VIEWS)
body.mem(0x8b, 8, 15, l.hpara, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0});
if (X86::host_fs_base) body.bytes({0xf3, 0x49, 0x0f, 0xae, 0xd0}); // wrfsbase r8
body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8});
#else
body.mem(0x8b, 8, 15, l.hread, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0});
body.mem(0x8b, 8, 15, l.hwrite, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8});
#endif
body.mem(0x8b, 8, 15, l.ccmc, true); body.mem(0x8b, 13, 8, 0, true);
body.mem(0x2b, 13, 15, l.ccdl, true);
body.mem(0x8b, 8, 15, l.cycles, true);
body.mem(0x8d, 8, 8, -static_cast<i64>(prefix), true); body.mem(0x89, 8, 15, l.cycles, true);
if (st->real_ts) x64::ts_border_leave(body, l.guest_ts);
body.import_flags(l, l.native_pointer + NP_PARITY * sizeof(void *));
