// Joined FP32/provenance-wide ST0 must execute ordinary memory arithmetic
// natively, not merely reach an equivalent result through an indexed CI bail.
static void run_native_cfg_memory_arithmetic_contract() {
#if defined(__APPLE__) && defined(__aarch64__)
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    x86_test::execution.native_diagnostics.checked_writes = false;
#endif
    unsigned reported = 0;
    const auto exercise = [&](u8 op, u8 sub, u32 top, u32 rc, u32 condition,
                              u8 mask, u32 mode, u64 source, bool ordinary) {
        // The two predecessors push different widths into the SAME logical
        // slot. Both incoming carriers must survive the join and any raw fault.
        std::vector<u8> code{0x85,0xD2,0x74,0x04,0xDD,0x06,0xEB,0x02,0xD9,0x06,
            op,static_cast<u8>(0x07 | (sub << 3)),0xDD,0x1B,0xDD,0x53,0x08,0xEB,0xFE};
        p2_mmx_bench ci,jit;
        ci.prime(code.data(),code.size()); jit.prime(code.data(),code.size());
        const u32 host_page = getpagesize();
        const u32 data = 0x100000 + (mode == 1 ? host_page - 4 : mode == 2 ? 4094 : 0);
        for (auto *m : {&ci,&jit}) {
            m->cpu.set_x87_native_precision(X87::core::NATIVE_FP32);
            m->cpu.set_x87_note_publication(X87::core::NOTE_NONE);
            m->cpu.fpu.set_cw(0x037f | (rc << 10));
            m->cpu.fpu.top = top; m->cpu.fpu.sw = 0x4300;
            m->cpu.fpu.mmx_raw_mask = 0;
            m->cpu.fpu.native_wide_mask = static_cast<u8>((mask << top) | (mask >> (8-top)));
            m->cpu.fpu.ins_off = 0x12345678; m->cpu.fpu.data_off = 0xabcdef01;
            m->cpu.regs.EDX = condition; m->cpu.regs.EDI = data;
            m->cpu.regs.ESI = 0x140000; m->cpu.regs.EBX = 0x160000;
            for (u32 n = 0; n < 8; ++n) {
                const u32 p = (top+n)&7;
                m->cpu.fpu.st_f[p] = n + 1.25f;
                m->cpu.fpu.st_d[p] = n + 1.2500000000000004;
                m->cpu.fpu.tag[p] = n < 3 ? X87::TAG_valid : X87::TAG_empty;
                m->cpu.fpu.mmx[p] = UINT64_C(0x123456789abcdef0) ^ n;
            }
            // Low dword is 1.25f; the entire qword is a distinct finite double.
            const u64 pushed = UINT64_C(0x3ff400003fa00000);
            memcpy(m->mem + 0x140000,&pushed,8);
            memcpy(m->mem + data,&source,8);
            memset(m->mem + 0x160000,0xa5,32);
            m->cpu.native_mask_refresh();
        }
        std::array<region::snapshot_page,1> pages{};
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        const u32 tier = mode >= 3 ? 2 : 0;
        const bool warm = mode == 4;
        if (warm) for (auto *m : {&ci,&jit}) {
            // execute_cfg's generic warm shortcut assumes EDI-based operands.
            // This graph also loads through ESI and stores through EBX.
            access::warm_checked_range(m->cpu,0x140000,4096);
            access::warm_checked_range(m->cpu,0x160000,4096);
            access::warm_checked_range(m->cpu,data & ~4095u,4096);
        }
        const auto control = access::execute_cfg(ci.cpu,region::snapshot(pages),1,false,
            false,0,false,tier,warm);
        std::unique_ptr<cfg_shared_ram<p2_mmx_bench>> raw;
        if (mode == 1) {
            raw = std::make_unique<cfg_shared_ram<p2_mmx_bench>>(jit,0x1000000);
            // Only the second dword faults for DC. D8/DA stay on the first page.
            if (el1_test_memory::mprotect(raw->window+0x100000+host_page,host_page,PROT_NONE)) abort();
        }
        const auto native = access::execute_cfg(jit.cpu,region::snapshot(pages),1,true,
            false,mode == 1 ? 1 : 0,false,tier,warm);
        const auto gprs = [](const auto &r) {
            return std::array<u32,8>{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
        };
        ++checks;
        bool ok = native.compiled && native.returned && control.returned && native.recovery_ok &&
            native.master == control.master && native.cycles == control.cycles &&
            native.retired == control.retired && native.instructions == control.instructions &&
            gprs(jit.cpu.regs) == gprs(ci.cpu.regs) && jit.cpu.regs.EIP == ci.cpu.regs.EIP &&
            jit.cpu.regs.F.pack() == ci.cpu.regs.F.pack() &&
            jit.cpu.fpu.top == ci.cpu.fpu.top && jit.cpu.fpu.sw == ci.cpu.fpu.sw &&
            jit.cpu.fpu.cw == ci.cpu.fpu.cw &&
            jit.cpu.fpu.native_wide_mask == ci.cpu.fpu.native_wide_mask &&
            jit.cpu.fpu.mmx_raw_mask == ci.cpu.fpu.mmx_raw_mask &&
            jit.cpu.fpu.ins_off == ci.cpu.fpu.ins_off && jit.cpu.fpu.data_off == ci.cpu.fpu.data_off &&
            !memcmp(jit.cpu.fpu.tag,ci.cpu.fpu.tag,sizeof ci.cpu.fpu.tag) &&
            !memcmp(jit.cpu.fpu.st_f,ci.cpu.fpu.st_f,sizeof ci.cpu.fpu.st_f) &&
            !memcmp(jit.cpu.fpu.st_d,ci.cpu.fpu.st_d,sizeof ci.cpu.fpu.st_d) &&
            !memcmp(jit.cpu.fpu.mmx,ci.cpu.fpu.mmx,sizeof ci.cpu.fpu.mmx) &&
            !memcmp(jit.mem+0x160000,ci.mem+0x160000,32) &&
            !memcmp(jit.mem+data,ci.mem+data,8);
        // Ordinary raw reads remain native across contiguous 4 KiB aliases.
        // Checked cold misses and exceptional FP values keep their own fallback.
        if (ordinary && mode != 3) ok &= native.resume_cell == UINT32_MAX;
        if (mode == 1 && ordinary && op == 0xDC) ok &= native.faults == 1;
        if (!ok) {
            if (reported++ < 20)
                printf("FAIL cfg-memory-arith op=%02x/%u top=%u rc=%u cond=%u mask=%x mode=%u "
                    "source=%016llx compiled=%u resume=%u faults=%u recovery=%u cycles=%llu/%llu "
                    "sw=%x/%x wide=%x/%x banks=%d/%d output=%d\n",
                    op,sub,top,rc,condition,mask,mode,(unsigned long long)source,native.compiled,
                    native.resume_cell,native.faults,native.recovery_ok,
                    (unsigned long long)native.master,(unsigned long long)control.master,
                    jit.cpu.fpu.sw,ci.cpu.fpu.sw,jit.cpu.fpu.native_wide_mask,ci.cpu.fpu.native_wide_mask,
                    memcmp(jit.cpu.fpu.st_f,ci.cpu.fpu.st_f,sizeof ci.cpu.fpu.st_f),
                    memcmp(jit.cpu.fpu.st_d,ci.cpu.fpu.st_d,sizeof ci.cpu.fpu.st_d),
                    memcmp(jit.mem+0x160000,ci.mem+0x160000,32));
            ++failures;
        }
    };
    for (u8 op : {0xD8,0xDC,0xDA}) for (u8 sub : {0,1,4,5,6,7})
    for (u32 top = 0; top < 8; ++top) for (u32 rc = 0; rc < 4; ++rc)
    for (u32 condition : {0u,1u}) for (u8 mask : {0,1,128}) {
        const u64 source = op == 0xDC ? std::bit_cast<u64>(2.5000000000000004) :
            op == 0xD8 ? std::bit_cast<u32>(0.10000000149011612f) : u32(-16777217);
        exercise(op,sub,top,rc,condition,mask,0,source,true);
    }
    // Raw high-dword map repair, guest-page straddles and checked cold/warm.
    for (u8 op : {0xD8,0xDC,0xDA}) for (u8 sub : {0,1,4,5,6,7})
    for (u32 mode = 1; mode < 5; ++mode) for (u32 condition : {0u,1u}) {
        const u64 source = op == 0xDC ? std::bit_cast<u64>(2.5) :
            op == 0xD8 ? std::bit_cast<u32>(2.5f) : 3;
        exercise(op,sub,7,3,condition,129,mode,source,true);
    }
    // Special sources/results still reach exact CI with unchanged operands;
    // denormal status, signed zero and retained inactive banks must agree too.
    for (u8 op : {0xD8,0xDC}) for (u8 sub : {0,1,4,5,6,7})
    for (u32 condition : {0u,1u})
    for (u64 source : {UINT64_C(0), UINT64_C(1), UINT64_C(0x8000000000000000),
                       UINT64_C(0x7ff0000000000000), UINT64_C(0x7ff8000000000042)}) {
        if (op == 0xD8) source = source == 1 ? 1 : source == 0 ? 0 :
            source == UINT64_C(0x8000000000000000) ? 0x80000000 :
            source == UINT64_C(0x7ff0000000000000) ? 0x7f800000 : 0x7fc00042;
        exercise(op,sub,5,0,condition,1,0,source,false);
    }
    // Preserve the low bits used by legacy add-a-binary64-magic-constant idioms.
    for (u32 rc = 0; rc < 4; ++rc) for (u32 condition : {0u,1u})
    for (u8 sub : {0,4})
        exercise(0xDC,sub,3,rc,condition,1,0,UINT64_C(0x4338000000000000),true);
    x86_test::execution = saved_execution;
#else
    ++skipped;
#endif
}
