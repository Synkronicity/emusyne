template<variants V>
void x86_native_jit<V>::emit_x64_x87_ownership(x64::pinned_integer_artifact &a, state *st, bool acquire) {
#if X86_JIT_X64_PIN
        if (!st->x64_host_x87) return;
        const auto &l = st->layout;
        a.mem(0x80, 7, 15, l.host_x87_enabled); a.byte(0);
        const auto disabled = a.branch(4);
        a.bytes({0x49, 0x0f, 0xae, 0x87}); a.imm32(l.host_x87_guest); // FXSAVE64
        if (acquire) {
            a.bytes({0xdb, 0xe3}); // FNINIT
            a.bytes({0x41, 0xd9, 0xaf}); a.imm32(l.host_x87_ambient); // FLDCW
            a.bytes({0x41, 0x0f, 0xae, 0x97}); a.imm32(l.host_x87_ambient + 24); // LDMXCSR
        }
        a.bytes({0x48, 0x81, 0xec}); a.imm32(192);
        for (u32 n = 0; n < 8; ++n) {
            a.bytes({0xf3, 0x0f, 0x7f, 0x84 | (n << 3), 0x24}); a.imm32(64 + n * 16);
        }
        a.mem(0x89, 0, 4, 32, true); a.mem(0x89, 1, 4, 40, true); a.mem(0x89, 2, 4, 48, true);
        a.bytes({0x4c, 0x89, 0xf9}); // R13/R14/R15 are callee-saved
        a.mov64(8, reinterpret_cast<u64>(acquire ? para_c_entry(&h_x64_x87_acquire) : para_c_entry(&h_x64_x87_release)));
        a.bytes({0x41, 0xff, 0xd0});
        a.mem(0x8b, 0, 4, 32, true); a.mem(0x8b, 1, 4, 40, true); a.mem(0x8b, 2, 4, 48, true);
        for (u32 n = 0; n < 8; ++n) {
            a.bytes({0xf3, 0x0f, 0x6f, 0x84 | (n << 3), 0x24}); a.imm32(64 + n * 16);
        }
        a.bytes({0x48, 0x81, 0xc4}); a.imm32(192);
        if (!acquire) {
            a.bytes({0x49, 0x0f, 0xae, 0x8f}); a.imm32(l.host_x87_guest);
        }
        a.bind(disabled);
#else
#endif
    }

template<variants V>
void *x86_native_jit<V>::make_x64_flags_entry(MIR_context_t mc, state *st, void *target, bool indirect,
                                      bool native_flags) {
#if X86_JIT_X64_PIN
        x64::pinned_integer_artifact a;
        if (native_flags) {
            a.flags_written = a.df_written = true;
            a.bytes({0x9c, 0x41, 0x5a, 0xfc});
            a.export_flags(st->layout, a);
        }
        a.materialize_clock(st->layout);
#if defined(PC_CHURN_CENSUS)
        a.mem(0xff, 0, 15, st->layout.churn_seam_entry, true);
#endif
#if defined(PC_CHURN_CENSUS) || defined(PC_CODE_WRITE_CENSUS)
        {
            const auto *labels = st->x64_driver_labels.data();
            const auto *slot = static_cast<void *const *>(target);
            u32 kind = 11;
            if (indirect && slot >= labels && slot < labels + st->x64_driver_labels.size()) kind = static_cast<u32>(slot - labels);
            else if (indirect && target == &st->x64_raw_canonical_resume) kind = native_flags ? 10 : 9;
#if defined(PC_CHURN_CENSUS)
            a.mem(0xff, 0, 15, st->layout.churn_seam_kind + static_cast<i64>(kind) * 8, true);
#endif
#if defined(PC_CODE_WRITE_CENSUS)
            if (kind == 0 && test_env("PC_CODE_WRITE_CENSUS")) {
                if (!census_resolver_hist) census_resolver_hist = new u64[1u << 20]();
                if (!census_resolver_tag) census_resolver_tag = new u32[1u << 20]();
                a.bytes({0x45, 0x89, 0xd8}); // mov r8d,r11d
                a.bytes({0x41, 0x81, 0xe0, 0xff, 0xff, 0x0f, 0x00}); // and r8d,0fffffh
                a.mov64(9, reinterpret_cast<u64>(census_resolver_hist));
                a.bytes({0x4b, 0xff, 0x04, 0xc1}); // inc qword [r9+r8*8]
                a.mov64(10, reinterpret_cast<u64>(census_resolver_tag));
                a.bytes({0x47, 0x89, 0x1c, 0x82}); // mov [r10+r8*4],r11d
            }
#endif
        }
#endif
        if (st->real_ts) x64::ts_border_enter(a, st->layout.guest_ts);
        emit_x64_x87_ownership(a, st, true);
        for (u32 n = 0; n < 8; ++n) {
            const auto r = a.pin(n);
            a.byte(0x48 | ((r >> 3) << 2) | (r >> 3)); a.byte(0x63); a.byte(0xc0 | ((r & 7) << 3) | (r & 7));
        }
        a.mov64(8, reinterpret_cast<u64>(target));
        if (indirect) a.bytes({0x41, 0xff, 0x20}); // jmp [r8]
        else a.bytes({0x41, 0xff, 0xe0}); // jmp r8
        void *entry = _MIR_publish_thunk(mc, a.code.data(), a.code.size());
        if (!entry) abort();
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_driver(st, entry, a.code.size(), {{0, PM_NATIVE_C_SEAM, 0}});
#endif
        return entry;
#else
        return target;
#endif
    }

template<variants V>
void x86_native_jit<V>::build_x64_flags_release(MIR_context_t mc, state *st) {
#if X86_JIT_X64_PIN
        if (st->para_enabled) {
#if defined(PC_PARA_VIEWS)
            if (console_diagnostics) fprintf(stderr, "[x86-para] guest memory operands: %s\n", X86::host_zero_base
                ? "copied as they are (para's view at address 0)" : X86::host_fs_base
                ? "copied as they are, FS-prefixed (the view's base in FS)" : "on [R14+base+disp]");
#endif
            x64::pinned_integer_artifact release;
            if (st->real_ts) x64::ts_border_enter(release, st->layout.guest_ts);
            emit_x64_x87_ownership(release, st, false);
#if defined(PC_PARA_VIEWS)
            release.mem(0x8b, 8, 15, st->layout.hpara, true);
            if (X86::host_fs_base) release.bytes({0xf3, 0x49, 0x0f, 0xae, 0xd0}); // wrfsbase r8
            release.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0}); // movq xmm14,r8
            release.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8}); // movq xmm15,r8
            for (u32 n = 0; n < 8; ++n) {
                const u32 r = release.pin(n);
                release.byte(0x40 | ((r >> 3) << 2) | (r >> 3)); release.byte(0x89); release.byte(0xc0 | ((r & 7) << 3) | (r & 7));
            }
#else
            release.mem(0x8b, 8, 15, st->layout.hread, true);
            release.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0}); // movq xmm14,r8
            release.mem(0x8b, 8, 15, st->layout.hwrite, true);
            release.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8}); // movq xmm15,r8
#endif
            const auto &l = st->layout;
#if defined(PC_CHURN_CENSUS)
            release.mem(0xff, 0, 15, l.churn_seam_release, true);
#endif
            release.store8(l.d_acpl, 255);
            release.mov_imm(8, 0); release.mem(0x89, 8, 15, l.d_reset, true);
            if (st->real_ts) x64::ts_border_leave(release, st->layout.guest_ts);
            release.import_flags(st->layout, st->layout.native_pointer + NP_PARITY * sizeof(void *));
            release.mem(0x8b, 11, 15, st->layout.eip);
            release.bytes({0x41, 0xff, 0xe6});
            st->x64_flags_release = _MIR_publish_code(mc, release.code.data(), release.code.size());
            if (!st->x64_flags_release) abort();
            note_code(st, st->x64_flags_release, 0, release.code.size());
#if defined(PC_CI_RUNTIME_PROFILES)
            record_profile_driver(st, st->x64_flags_release, release.code.size(), {{0, PM_NATIVE_X87_PUBLISH, 0}});
#endif
        }
#else
#endif
}
