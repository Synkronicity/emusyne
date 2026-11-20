// The P2-only part of the same CFG expansion: every native MMX memory family
// and all CMOV conditions/widths, with joins, repeated edges and exact recovery.
static void run_native_cfg_repeated_compare_contract() {
#if defined(__APPLE__) && defined(__aarch64__) || defined(EMUSYNE_X64_PARA)
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false;
    x86_test::execution.hot_threshold = 0u; x86_test::execution.shared_cfg = true;
    // The graph at 7800348B compares the same locale word before and inside
    // its digit loop. No intervening instruction writes it. The replay JIT
    // unexpectedly took the second JG while CI stayed in the graph.
    std::vector<u8> code;
    auto put=[&](std::initializer_list<u8> b) { code.insert(code.end(),b); };
    auto imm=[&](u32 v) { for (u32 n=0;n<4;++n) code.push_back(u8(v>>(n*8))); };
    auto external=[&](u8 cc) { put({0x0F,cc}); imm(0x3000-(0x100+code.size()+4)); };
    put({0x53,0x55,0x56,0x57,0x8B,0x7C,0x24,0x14});
    put({0x83,0x3D}); imm(0x110000); put({1}); external(0x8F);
    put({0x0F,0xB6,0x07,0x8B,0x0D}); imm(0x110004);
    put({0x8A,0x04,0x41,0x83,0xE0,8,0x85,0xC0}); external(0x85);
    put({0x0F,0xB6,0x37,0x47,0x83,0xFE,0x2D,0x8B,0xEE}); external(0x84);
    put({0x90,0x83,0xFE,0x2B}); external(0x84);
    put({0x33,0xDB,0x83,0x3D}); imm(0x110000); put({1}); external(0x8F);
    put({0xA1}); imm(0x110004);
    put({0x8A,0x04,0x70,0x83,0xE0,4,0x85,0xC0,0x74,0x0D,
         0x8D,0x04,0x9B,0x8D,0x5C,0x46,0xD0,0x0F,0xB6,0x37,0x47,0xEB,0xD7,
         0x83,0xFD,0x2D,0x8B,0xC3}); external(0x84);
    put({0x5F,0x5E,0x5D,0x5B,0xC3});
    assert(code.size()==128);
    for (u32 locale : {0u,1u,2u,0xffffffffu})
    for (const char *digits : {"60","123456","-60","+60","x",""})
    for (u32 upper : {0u,0x12340000u,0x80000000u}) {
        p2_mmx_bench ci,jit;
        ci.prime(code.data(),code.size()); jit.prime(code.data(),code.size());
        for (auto *m : {&ci,&jit}) {
            const u32 table=0x120000, text=0x130000, target=0x3000;
            memcpy(m->mem+0x110000,&locale,4); memcpy(m->mem+0x110004,&table,4);
            memset(m->mem+table,0,512);
            for (u32 ch='0';ch<='9';++ch) m->mem[table+ch*2]=4;
            memcpy(m->mem+text,digits,strlen(digits)+1);
            memcpy(m->mem+m->cpu.regs.ESP,&target,4);
            memcpy(m->mem+m->cpu.regs.ESP+4,&text,4);
            m->cpu.regs.EAX=upper|0x7c;
            m->cpu.regs.ECX=0x7ffffff0;
        }
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear=pages[0].physical=0;
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        // Numeric strings reach their first backedge at cycle40. Let the next
        // iteration reuse the comparison before stopping at its checkpoint.
        // Other inputs stop at the first checkpoint, before unmodelled code.
        const u64 deadline=(locale!=2 && digits[0]>='0' && digits[0]<='9') ? 41 : 1;
        const auto a=access::execute_cfg(ci.cpu,region::snapshot(pages),deadline,false);
        const auto b=access::execute_cfg(jit.cpu,region::snapshot(pages),deadline,true);
        auto regs=[](const auto &r) { return std::array<u32,10>{r.EAX,r.ECX,r.EDX,r.EBX,
            r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack()}; };
        ++checks;
        if (!a.returned || !b.compiled || !b.returned || !b.recovery_ok ||
            a.master!=b.master || a.cycles!=b.cycles || regs(ci.cpu.regs)!=regs(jit.cpu.regs) ||
            memcmp(ci.mem,jit.mem,0x01000000)) {
            printf("FAIL CFG repeated memory compare locale=%x digits=%s upper=%x "
                "compiled=%u cycles=%llu/%llu pc=%x/%x eax=%x/%x ecx=%x/%x flags=%x/%x\n",
                locale,digits,upper,b.compiled,(unsigned long long)b.master,
                (unsigned long long)a.master,jit.cpu.regs.EIP,ci.cpu.regs.EIP,
                jit.cpu.regs.EAX,ci.cpu.regs.EAX,jit.cpu.regs.ECX,ci.cpu.regs.ECX,
                jit.cpu.regs.F.pack(),ci.cpu.regs.F.pack());
            ++failures;
        }
    }
    x86_test::execution = saved_execution;
#endif
}

static void run_rep_cold_native_entry_contract() {
    const auto saved_execution = x86_test::execution;

    x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u; x86_test::execution.duration_divisor = 2200u;
    for (bool cfg : {false,true}) for (u32 prefix : {0u,18u,36u,72u})
    for (u32 target_prefix : {0u,18u,36u}) for (bool warm_target : {false,true}) {
        x86_test::execution.shared_cfg = cfg;
        std::array<u64,13> expected{};
        std::vector<u8> memory;
        for (bool native : {false,true}) {
            x86_test::execution.native = native;
            p2_mmx_bench m;
            std::vector<u8> code(0x304+target_prefix,0x90);
            // AAM is a native one-cell prefix with a nonzero modeled cost before an
            // aperture transition to a cold CI owner.
            const u8 leader[]{0xD4,10,0xFF,0xE2};
            memcpy(code.data()+prefix,leader,sizeof leader);
            const u8 target[]{0xF3,0xAB,0xEB,0xFE};
            memcpy(code.data()+0x300+target_prefix,target,sizeof target);
            m.prime(code.data(),code.size());
            const bool configured=m.cpu.configure_cached_block_clock(300'000'000);
            auto enter=[&](u32 pc,u32 count,u32 destination,u64 budget) {
                m.cpu.regs.EIP=pc; m.cpu.regs.EDX=destination;
                m.cpu.regs.ECX=count; m.cpu.regs.EAX=0;
                m.cpu.regs.EDI=0x50000; m.cpu.native_mask_refresh();
                u64 clock=0; const i64 deadline=budget;
                m.cpu.run(&clock,&deadline,deadline);
            };
            for (u32 n=0;n<3;++n) enter(0x100,0,0x100,1);
            if (warm_target) for (u32 n=0;n<2;++n) enter(0x400,0,0x400,1);
            memset(m.mem+0x50000,0xA5,0x4000);
            m.cpu.regs.EIP=0x100; m.cpu.regs.EDX=0x400;
            m.cpu.regs.ECX=1000; m.cpu.regs.EAX=0; m.cpu.regs.EDI=0x50000;
            m.cpu.cycles=0; m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=3279767001; const i64 deadline=master+300;
            m.cpu.run(&master,&deadline,deadline);
            const auto &r=m.cpu.regs;
            const std::array<u64,13> actual{master,m.cpu.cycles,r.EIP,r.EAX,r.ECX,
                r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.F.pack(),m.cpu.fpu.top};
            if (!native) { expected=actual; memory.assign(m.mem+0x50000,m.mem+0x54000); }
            ++checks;
            if (!configured || actual!=expected || memcmp(memory.data(),m.mem+0x50000,memory.size()) ||
                (native && m.cpu.native_debug().entries_native==before.entries_native)) {
                printf("FAIL REP cold-native-entry cfg=%u prefix=%u target=%u warm=%u native=%u "
                    "cycles=%llu/%llu cx=%u/%llu di=%x/%llx entries=%llu/%llu calls=%llu\n",
                    cfg,prefix,target_prefix,warm_target,native,
                    (unsigned long long)master,(unsigned long long)expected[0],r.ECX,
                    (unsigned long long)expected[4],r.EDI,(unsigned long long)expected[10],
                    (unsigned long long)m.cpu.native_debug().entries_native,
                    (unsigned long long)before.entries_native,
                    (unsigned long long)m.cpu.native_debug().ccall_cells);
                ++failures;
            }
        }
    }
    x86_test::execution = saved_execution;
}

// Crossing an ordinary page remains native. Retain the complete partial-REP
// clock/register/RAM oracle, and require no indexed CI handoff at the crossing.
// Genuine cold CI-entry clock behavior is covered immediately above.
static void run_rep_partial_ci_clock_contract() {
    struct bench : p2_mmx_bench {
        i64 deadline{};
        static void stop(void *opaque, u16, u8) {
            auto *m = static_cast<bench *>(opaque);
            m->deadline = 0;
            m->cpu.refresh_scheduler_deadline();
        }
    };
    const auto saved_execution = x86_test::execution;

    x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u; x86_test::execution.duration_divisor = 2200u;
    for (bool cfg : {false,true}) for (u32 width : {2u,4u})
    for (u8 op : {0xA5,0xA7,0xAB,0xAD,0xAF}) for (bool backward : {false,true})
    for (bool source_split : {false,true})
    for (bool prior_rep : {false,true})
    for (u32 prefix : {2u,72u})
    for (u32 budget : {288u,291u,300u,325u,327u,330u,335u,579u,583u,616u,620u,650u,100000u}) {
        const bool reads_source = op == 0xA5 || op == 0xA7 || op == 0xAD;
        const bool uses_dest = op != 0xAD;
        if (source_split ? !reads_source : !uses_dest) continue;
        x86_test::execution.shared_cfg = cfg;
        u64 expected_master = 0, expected_cpu = 0;
        std::array<u32,10> expected_regs{};
        std::vector<u8> expected_mem;
        for (bool native : {false,true}) {
            x86_test::execution.native = native;
            bench m;
            std::vector<u8> code(prefix,0x90);
            if (prior_rep) {
                // A completed earlier REP has rebased native vcyc and charged
                // its dynamic master cost. Preserve the tested REP's inputs.
                const u8 undo = backward ? u8(-7) : u8(7);
                const u8 first[]{0x8B,0xD1,0xB9,7,0,0,0,0xF3,0xA4,
                    0x83,0xEE,undo,0x83,0xEF,undo,0x8B,0xCA};
                code.insert(code.end(),std::begin(first),std::end(first));
            }
            if (width == 2) code.push_back(0x66);
            // The final test port makes the scheduler deadline due AFTER REP.
            // Unlike an entry-time IRQ this cannot force the whole owner to CI.
            code.insert(code.end(),{0xF3,op,0xE6,0x80,0xEB,0xFE});
            m.prime(code.data(),code.size());
            m.cpu.out8 = &bench::stop;
            m.cpu.bus_access[0].out8 = &bench::stop;
            m.cpu.set_cached_chain_enabled(true);
            m.cpu.set_native_enabled(native);
            const bool configured = m.cpu.configure_cached_block_clock(300'000'000);
            // The first cold CI entry compiles/adopts its native artifact. Warm
            // it with ECX=0, then measure the SAME owner with a nonzero REP.
            const auto initial_regs = m.cpu.regs;
            for (u32 warm = 0; warm < 2; ++warm) {
                m.cpu.regs = initial_regs;
                m.cpu.regs.F.IOPL = 3;
                m.cpu.regs.F.DF = backward;
                m.cpu.regs.ESI = 0x44800;
                m.cpu.regs.EDI = 0x46800;
                m.cpu.native_mask_refresh();
                u64 clock = 0;
                m.deadline = 100000;
                m.cpu.run(&clock,&m.deadline,m.deadline);
            }
            m.cpu.regs = initial_regs;
            m.cpu.cycles = 0;
            memset(m.mem+0x40000,0x5A,0x10000);
            const u32 split = backward ? 0x41000 + 290*width - 1
                                       : 0x41000 - 290*width - (width-1);
            m.cpu.regs.ESI = source_split ? split : 0x44800;
            m.cpu.regs.EDI = source_split ? 0x46800 : split;
            m.cpu.regs.ECX = 320;
            m.cpu.regs.EAX = 0x5A5A5A5A;
            m.cpu.regs.F.DF = backward;
            m.cpu.regs.F.IOPL = 3;
            m.cpu.native_mask_refresh();
            const auto debug_before = m.cpu.native_debug();
            u64 master = UINT64_C(3279767001);
            m.deadline = master + budget;
            const int reason = X86_FAULT_SETJMP(m.cpu.fault_context());
            if (!reason) {
                m.cpu.run(&master,&m.deadline,m.deadline);
            }
            m.cpu.end_virtual_block();
            const auto &r = m.cpu.regs;
            const std::array<u32,10> regs{r.EIP,r.ECX,r.ESI,r.EDI,r.F.pack(),
                r.EAX,r.EDX,r.EBX,r.ESP,r.EBP};
            if (!native) {
                expected_master = master; expected_cpu = m.cpu.cycles; expected_regs = regs;
                expected_mem.assign(m.mem+0x40000,m.mem+0x50000);
            }
            ++checks;
            const auto debug_after = m.cpu.native_debug();
            if (!configured || reason || (native &&
                (debug_after.entries_native == debug_before.entries_native ||
                 (expected_regs[1] < 30 &&
                  debug_after.indexed_ci_resumes != debug_before.indexed_ci_resumes))) ||
                master != expected_master ||
                m.cpu.cycles != expected_cpu || regs != expected_regs ||
                memcmp(m.mem+0x40000,expected_mem.data(),expected_mem.size())) {
                printf("FAIL REP native page-crossing clock cfg=%u width=%u op=%x back=%u src=%u native=%u "
                       "prior=%u prefix=%u budget=%u fault=%d master=%llu/%llu cpu=%llu/%llu cx=%u/%u pc=%x entries=%llu compiles=%llu\n",
                       cfg,width,op,backward,source_split,native,prior_rep,prefix,budget,reason,
                       (unsigned long long)master,(unsigned long long)expected_master,
                       (unsigned long long)m.cpu.cycles,(unsigned long long)expected_cpu,r.ECX,expected_regs[1],r.EIP,
                       (unsigned long long)m.cpu.native_debug().entries_native,
                       (unsigned long long)m.cpu.native_debug().compiles);
                ++failures;
            }
        }
    }
    x86_test::execution = saved_execution;
}

static void run_native_cfg_loop_checkpoint_contract() {
#if defined(__APPLE__) && defined(__aarch64__)
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u;
    x86_test::execution.duration_divisor = 2200u; x86_test::execution.shared_cfg = true;
    // Exact eight-cell routine captured at BFF2D6CD in the frame-756 mismatch.
    // All deadlines precede its RET for these inputs: the loop edge must yield.
    const u8 code[]{0x33,0xC0,0xF6,0xC1,1,0x75,8,0xD1,0xE9,0x40,0xF6,0xC1,1,0x74,0xF8,0xC3};
    for (u32 input : {0u,0x08100000u,0x80000000u}) for (u32 deadline = 1; deadline <= 100; ++deadline) {
        p2_mmx_bench ci,jit;
        ci.prime(code,sizeof code); jit.prime(code,sizeof code);
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = 0;
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        for (auto *m : {&ci,&jit}) {
            m->cpu.regs.ECX = input;
            const u32 target = 0x3000;
            memcpy(m->mem+m->cpu.regs.ESP,&target,4);
            m->mem[target] = 0xEB; m->mem[target+1] = 0xFE;
        }
        const auto a = access::execute_cfg(ci.cpu,region::snapshot(pages),deadline,false);
        const auto b = access::execute_cfg(jit.cpu,region::snapshot(pages),deadline,true);
        ++checks;
        if (!a.returned || !b.compiled || !b.returned || !b.recovery_ok ||
            a.master != b.master || a.cycles != b.cycles || a.retired != b.retired ||
            ci.cpu.regs.EIP != jit.cpu.regs.EIP || ci.cpu.regs.EAX != jit.cpu.regs.EAX ||
            ci.cpu.regs.ECX != jit.cpu.regs.ECX || ci.cpu.regs.ESP != jit.cpu.regs.ESP ||
            ci.cpu.regs.F.pack() != jit.cpu.regs.F.pack()) {
            printf("FAIL CFG loop checkpoint input=%x deadline=%u cycles=%llu/%llu pc=%x/%x "
                   "eax=%x/%x ecx=%x/%x flags=%x/%x\n",input,deadline,
                   (unsigned long long)b.master,(unsigned long long)a.master,
                   jit.cpu.regs.EIP,ci.cpu.regs.EIP,jit.cpu.regs.EAX,ci.cpu.regs.EAX,
                   jit.cpu.regs.ECX,ci.cpu.regs.ECX,jit.cpu.regs.F.pack(),ci.cpu.regs.F.pack());
            ++failures;
        }
    }
    // RET can fault after many completed loop iterations. Its static recipe
    // must recover the live accumulated cost and the exact retained CI cell,
    // whether the mapping is filled/retried or the read is reflected to CI.
    for (u32 input : {1u,0x10u,0x08100000u,0x80000000u}) for (u32 fault : {1u,2u})
    for (u32 clock_case : {0u,1u,2u}) {
        p2_mmx_bench ci,jit;
        ci.prime(code,sizeof code); jit.prime(code,sizeof code);
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = 0;
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        for (auto *m : {&ci,&jit}) {
            m->cpu.regs.ECX = input;
            m->cpu.regs.ESP = 0x100010;
            const u32 target = 0x3000;
            memcpy(m->mem+m->cpu.regs.ESP,&target,4);
            m->mem[target] = 0xEB; m->mem[target+1] = 0xFE;
        }
        cfg_shared_ram ca(ci,0x01000000), ja(jit,0x01000000);
        if (el1_test_memory::mprotect(ja.window+0x100000,getpagesize(),PROT_NONE)) abort();
        const u64 initial = clock_case ? UINT64_C(3279767001) : 0;
        const u64 cpu_initial = clock_case == 2 ? 123456 : initial;
        const u64 deadline = initial + 5 + 5 * std::countr_zero(input);
        const auto a = access::execute_cfg(ci.cpu,region::snapshot(pages),deadline,false,
                                          false,0,false,0,false,initial,cpu_initial);
        const auto b = access::execute_cfg(jit.cpu,region::snapshot(pages),deadline,true,
                                          false,fault,false,0,false,initial,cpu_initial);
        ++checks;
        if (!a.returned || !b.compiled || !b.returned || !b.recovery_ok || !b.faults ||
            a.master != b.master || a.cycles != b.cycles || a.retired != b.retired ||
            ci.cpu.regs.EIP != jit.cpu.regs.EIP || ci.cpu.regs.EAX != jit.cpu.regs.EAX ||
            ci.cpu.regs.ECX != jit.cpu.regs.ECX || ci.cpu.regs.ESP != jit.cpu.regs.ESP ||
            ci.cpu.regs.F.pack() != jit.cpu.regs.F.pack()) {
            printf("FAIL CFG loop RET fault input=%x fault=%u clock=%u cycles=%llu/%llu "
                   "pc=%x/%x faults=%u resume=%u\n",input,fault,clock_case,
                   (unsigned long long)b.master,(unsigned long long)a.master,
                   jit.cpu.regs.EIP,ci.cpu.regs.EIP,b.faults,b.resume_cell);
            ++failures;
        }
    }
    // Exercise the production aperture, not just the graph in isolation: a
    // caller resets ECX, CALL enters the graph, RET leaves it and a backedge
    // repeats it. Sweep deadlines across both the loop and the returning tail,
    // then resume consecutive scheduler slices at a large absolute clock.
    struct state {
        u64 master{}, cycles{};
        std::array<u32,10> regs{};
        u32 stack{};
        bool operator==(const state &) const = default;
    };
    for (u32 input : {0u,1u,0x08100000u,0x80000000u})
    for (u32 quantum : {1u,4u,5u,9u,10u,13u,20u,64u,100u,101u,102u,104u,
                        105u,106u,108u,111u,112u,113u,117u,128u,160u,200u}) {
        std::array<state,4> reference{};
        for (bool native : {false,true}) {
            x86_test::execution.native = native;
            p2_mmx_bench m;
            std::vector<u8> program(0x20 + sizeof code,0x90);
            const u8 caller[]{0xB9,0,0,0,0,0xE8,0x16,0,0,0,0x42,0xEB,0xF3};
            memcpy(program.data(),caller,sizeof caller);
            memcpy(program.data()+1,&input,sizeof input);
            memcpy(program.data()+0x20,code,sizeof code);
            m.prime(program.data(),program.size());
            m.cpu.set_cached_chain_enabled(true);
            m.cpu.set_native_enabled(native);
            const bool configured = m.cpu.configure_cached_block_clock(300'000'000);
            const auto initial_regs = m.cpu.regs;
            u64 warm_clock = 0;
            const i64 warm_deadline = 1024;
            m.cpu.run(&warm_clock,&warm_deadline,warm_deadline);
            m.cpu.regs = initial_regs;
            m.cpu.cycles = 0;
            m.cpu.native_mask_refresh();
            u64 master = UINT64_C(3279767001);
            for (u32 pass = 0; pass < reference.size(); ++pass) {
                const i64 deadline = master + quantum;
                const int reason = X86_FAULT_SETJMP(m.cpu.fault_context());
                if (!reason) {
                    m.cpu.run(&master,&deadline,deadline);
                }
                const auto &r = m.cpu.regs;
                state actual{master,m.cpu.cycles,
                    {r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack()}};
                memcpy(&actual.stack,m.mem+0x1FFC,4);
                if (!native) reference[pass] = actual;
                ++checks;
                if (!configured || reason || actual != reference[pass] ||
                    (native && !m.cpu.native_debug().entries_native)) {
                    printf("FAIL production CFG loop input=%x quantum=%u pass=%u native=%u "
                           "fault=%d cycles=%llu/%llu pc=%x/%x eax=%x/%x ecx=%x/%x sp=%x/%x\n",
                           input,quantum,pass,native,reason,
                           (unsigned long long)master,(unsigned long long)reference[pass].master,
                           r.EIP,reference[pass].regs[8],r.EAX,reference[pass].regs[0],
                           r.ECX,reference[pass].regs[1],r.ESP,reference[pass].regs[4]);
                    ++failures;
                }
            }
        }
    }
    x86_test::execution = saved_execution;
#endif
}

static void run_native_cfg_p2_memory_contract() {
#if defined(__APPLE__) && defined(__aarch64__)
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false;
    x86_test::execution.hot_threshold = 0u;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    x86_test::execution.native_diagnostics.checked_writes = false;
#endif
    struct operation { std::vector<u8> bytes; bool write{}, cmov{}; };
    std::vector<operation> ops;
    for (u8 op : {0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6A,0x6B,
                 0x74,0x75,0x76,0xD5,0xD8,0xD9,0xDB,0xDC,0xDD,0xDF,0xE5,
                 0xE8,0xE9,0xEB,0xEC,0xED,0xEF,0xF5,0xF8,0xF9,0xFA,0xFC,0xFD,0xFE,
                 0xD1,0xD2,0xD3,0xE1,0xE2,0xF1,0xF2,0xF3,0x6E,0x6F,0x7E,0x7F})
        ops.push_back({{0x0F,op,0x07},op == 0x7E || op == 0x7F});
    for (u8 cc = 0; cc < 16; ++cc) for (bool word : {false,true}) {
        std::vector<u8> bytes;
        if (word) bytes.push_back(0x66);
        bytes.insert(bytes.end(), {0x0F,static_cast<u8>(0x40 + cc),0x07});
        ops.push_back({bytes,false,true});
    }
    // execute_cfg's shared signal fixture owns the two host pages at 1 MiB.
    constexpr u32 data = 0x100000, size = 0x01000000;
    for (u32 kind = 0; kind < ops.size(); ++kind)
    for (u32 shape : {0u,1u,2u}) for (u8 raw : {0u,0xA5u,0xFFu})
    for (u32 policy : {0u,1u,2u,3u,4u,5u}) {
        const auto &op = ops[kind];
        if (op.cmov && raw != 0xFF) continue;
        // Both branch arms converge before the faultable instruction. MMX paths
        // have different ownership (already entered versus untouched or EMMS).
        std::vector<u8> program{0x83,0xFA,1,0x74,0};
        if (!op.cmov) program.insert(program.end(),{0x0F,0xFE,0xC1});
        else program.push_back(0x43);
        program.insert(program.end(),{0xEB,0});
        const u32 join = program.size()-1;
        program[4] = static_cast<u8>(program.size()-5);
        if (shape == 1 && !op.cmov) program.insert(program.end(),{0x0F,0x77});
        else program.push_back(0x4B);
        program[join] = static_cast<u8>(program.size()-join-1);
        program.insert(program.end(),op.bytes.begin(),op.bytes.end());
        program.insert(program.end(),{0x75,1,0x46}); // consume flags after the join
        program.insert(program.end(),{0x83,0xF2,1,0xEB,0}); // alternate incoming arm
        program.back() = static_cast<u8>(-static_cast<int>(program.size()));
        p2_mmx_bench ci,jit;
        ci.prime(program.data(),program.size()); jit.prime(program.data(),program.size());
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = 0;
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        for (auto *m : {&ci,&jit}) {
            memset(m->mem+data,0x81,32768);
            m->cpu.regs.EDI = data + (policy == 5 ? 4093 : 16);
            m->cpu.regs.EDX = shape & 1;
            m->cpu.regs.EAX = 0x92345678;
            m->cpu.fpu.top = 5; m->cpu.fpu.mmx_raw_mask = raw;
            for (u32 n = 0; n < 8; ++n) {
                m->cpu.fpu.mmx[n] = UINT64_C(0xFEDCBA9876543210) ^ (UINT64_C(0x0102040810204080)*n);
                m->cpu.fpu.st_f[n] = m->cpu.fpu.st_d[n] = n + 1.25;
                m->cpu.fpu.tag[n] = n & 3;
            }
            m->cpu.native_mask_refresh();
        }
        cfg_shared_ram ca(ci,size), ja(jit,size);
        const u32 tier = policy == 1 || policy == 2 ? 2 : 0;
        const u32 fault = policy == 3 ? 1 : policy == 4 ? 2 : 0;
        if (policy == 2) {
            access::warm_checked_range(ci.cpu,data,32768);
            access::warm_checked_range(jit.cpu,data,32768);
        }
        if (fault && el1_test_memory::mprotect(ja.window+data,getpagesize(),PROT_NONE)) abort();
        const auto a = access::execute_cfg(ci.cpu,region::snapshot(pages),100,false,false,0,op.write,tier);
        const auto b = access::execute_cfg(jit.cpu,region::snapshot(pages),100,true,false,fault,op.write,tier);
        const auto regs = [](const auto &r) {
            return std::array<u32,8>{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
        };
        const auto &af = ci.cpu.fpu; const auto &bf = jit.cpu.fpu;
        ++checks;
        if (!b.compiled || !b.returned || !a.returned || !b.recovery_ok ||
            a.master != b.master || a.cycles != b.cycles || a.retired != b.retired ||
            a.guest_fault != b.guest_fault || ci.cpu.regs.EIP != jit.cpu.regs.EIP ||
            regs(ci.cpu.regs) != regs(jit.cpu.regs) || ci.cpu.regs.F.pack() != jit.cpu.regs.F.pack() ||
            af.top != bf.top || af.sw != bf.sw || af.cw != bf.cw ||
            af.mmx_raw_mask != bf.mmx_raw_mask || af.native_wide_mask != bf.native_wide_mask ||
            memcmp(af.mmx,bf.mmx,sizeof af.mmx) || memcmp(af.tag,bf.tag,sizeof af.tag) ||
            memcmp(af.st_f,bf.st_f,sizeof af.st_f) || memcmp(af.st_d,bf.st_d,sizeof af.st_d) ||
            (fault && !b.faults) || memcmp(ci.mem+data,jit.mem+data,32768)) {
            printf("FAIL CFG P2 memory kind=%u shape=%u raw=%x policy=%u compile=%u return=%u/%u "
                   "cycles=%llu/%llu pc=%x/%x faults=%u resume=%u\n",kind,shape,raw,policy,
                   b.compiled,b.returned,a.returned,(unsigned long long)b.master,
                   (unsigned long long)a.master,jit.cpu.regs.EIP,ci.cpu.regs.EIP,b.faults,b.resume_cell);
            ++failures;
        }
    }
    x86_test::execution = saved_execution;
#endif
}
