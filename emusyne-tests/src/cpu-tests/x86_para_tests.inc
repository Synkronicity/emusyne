#if defined(EMUSYNE_X64_PARA)
// Para refuses a rotate's block (compile filter). It is the only native tier: CI keeps that block.
struct scoped_rotate_ci_fixture {
    X86::x64::compile_filter_t previous;
    scoped_rotate_ci_fixture():previous(X86::x64::compile_filter.exchange(
        +[](uint32_t,unsigned op,unsigned modrm) {
            return !((op==0xd1 || op==0xd3 || op==0xc1) && ((modrm>>3)&7)<4);
        },std::memory_order_relaxed)) {}
    ~scoped_rotate_ci_fixture() {X86::x64::compile_filter.store(previous,std::memory_order_relaxed);}
};
#endif

// Scalar library plans must stay inside direct blocks and preserve the resident bank.
static void run_para_scalar_call_contract() {
#if defined(EMUSYNE_X64_PARA)
    using CPU=core<v80686_p3>;
    static constexpr u32 table[]{11,12,21,22,31,32,41,42};
    const auto planner=+[](u8 fn,native_hypercall_plan &p) {
        p={};if(fn<0x50 || fn>0x53)return false;
        p.terminal=(fn&2)!=0;
        if(!(fn&1)) {
            p.stores=3;
            p.store[0]={32,0,native_hypercall_store_kind::u32_value};
            p.store[1]={36,1,native_hypercall_store_kind::bool_value};
            p.store[2]={37,2,native_hypercall_store_kind::u8_value};
            p.lookup={table,40,3,2,4,3,3};p.eax_value=0xabc123;
        } else p.eax_area_offset=offsetof(native_hypercall_header,driver_word);
        return true;
    };
    struct context {simd_core_bench<v80686_p3> *m;x86_native_hypercall_plan_t planner;u32 callbacks;};
    for(u8 fn:{u8(0x50),u8(0x51),u8(0x52),u8(0x53)})
    for(u32 value:{0u,1u,2u,3u,0xffffffffu})for(bool prefixed:{false,true}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            simd_core_bench<v80686_p3> m;
            std::vector<u8> code{0xd9,0xe8}; // keep an x87 value live across the scalar opcode
            if(prefixed)code.push_back(0x66);
            code.insert(code.end(),{0x0f,0xff,fn,0x43,0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
            m.cpu.set_native_enabled(backend!=0);m.cpu.set_native_hypercall_planner(planner);
            context ctx{&m,planner,0};m.cpu.hyper_ctx=&ctx;
            m.cpu.hypercall=+[](void *opaque,u8 fn) {
                auto &ctx=*static_cast<context *>(opaque);auto &m=*ctx.m;auto &cpu=m.cpu;
                auto *area=cpu.hypercall_acceleration.bytes.data();
                auto &h=*reinterpret_cast<native_hypercall_header *>(area);
                ++ctx.callbacks;native_hypercall_plan p{};
                if(!ctx.planner(fn,p) || !h.registered)return false;
                ++h.calls;h.last_call=fn;
                const auto argument=[&](u8 n){u32 v;std::memcpy(&v,m.mem+cpu.regs.ESP+4+4*n,4);return v;};
                for(u32 n=0;n<p.stores;++n) {
                    const auto &s=p.store[n];u32 v=argument(s.argument);
                    if(s.kind==native_hypercall_store_kind::bool_value)v=v!=0;
                    std::memcpy(area+s.area_offset,&v,s.kind==native_hypercall_store_kind::u32_value?4:1);
                }
                if(p.lookup.values) {
                    auto row=argument(p.lookup.argument);if(row>=p.lookup.valid_rows)row=p.lookup.default_row;
                    std::memcpy(area+p.lookup.area_offset,p.lookup.values+row*p.lookup.fields,p.lookup.fields*4);
                }
                cpu.regs.EAX=p.eax_value;
                if(p.eax_area_offset!=UINT16_MAX)std::memcpy(&cpu.regs.EAX,area+p.eax_area_offset,4);
                return true;
            };
            const auto reset=[&] {
                auto &r=m.cpu.regs;r.EIP=0x100;r.ESP=0x2000;r.EAX=7;r.EBX=11;
                r.F.unpack(prefixed?0xcd7:0x2);m.cpu.fpu.init();m.cpu.cycles=0;
                auto *area=m.cpu.hypercall_acceleration.bytes.data();std::memset(area,0,256);
                auto &h=*reinterpret_cast<native_hypercall_header *>(area);
                h.registered=true;h.image_base=0x102+(prefixed?1:0);h.image_size=0x100;h.driver_word=value;
                for(u32 i=0;i<4;++i)std::memcpy(m.mem+0x2004+i*4,&value,4);
                ctx.callbacks=0;m.cpu.native_mask_refresh();
            };
            const auto execute=[&] {
                u64 master=0;const i64 deadline=128;
                while(master<128) {const auto prev=master;m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();if(prev==master)break;}
                return master;
            };
            for(unsigned warm=0;warm<3;++warm){reset();execute();}
            reset();const auto before=m.cpu.native_debug();const auto master=execute();
            std::vector<u64> actual{m.cpu.regs.EAX,m.cpu.regs.EBX,m.cpu.regs.ESP,m.cpu.regs.EIP,
                m.cpu.regs.F.pack(),master,m.cpu.cycles,m.cpu.fpu.top};
            const auto fp=m.cpu.fpu.raw_physical(m.cpu.fpu.top);actual.push_back(fp.low);actual.push_back(fp.high);
            for(auto byte:m.cpu.hypercall_acceleration.bytes)actual.push_back(byte);
            if(!backend)oracle=actual;
            else {++checks;if(actual!=oracle){++failures;printf("FAIL scalar call backend=%u fn=%x value=%x prefix=%u\n",backend,fn,value,prefixed);}}
            if(backend==2) {
                const auto after=m.cpu.native_debug();++checks;
                if(after.para_entries==before.para_entries || after.compiles!=after.para_compiles || ctx.callbacks) {
                    ++failures;printf("FAIL scalar direct coverage fn=%x all=%llu para=%llu callbacks=%u\n",fn,
                        (unsigned long long)after.compiles,(unsigned long long)after.para_compiles,ctx.callbacks);
                }
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Regression (Win98 boot, VMM memcpy at c004af00): a helper cell inside a self-looping direct
// block leaves CPU::EIP after itself. The loop's deadline exit must still resume at the loop
// head. Tiny scheduler slices end bursts at the back edge; an a16 REP MOVSD has no direct
// encoding, so it runs as a helper cell. EBX counts loop-head executions.
static void run_para_helper_self_loop_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb8,0x40,0x00,0x00,0x00,  // 100 mov eax,64
        0x43,                      // 105 inc ebx          (loop head)
        0xbe,0x00,0x30,0x00,0x00,  // 106 mov esi,3000h
        0xbf,0x00,0x34,0x00,0x00,  // 10b mov edi,3400h
        0xb9,0x04,0x00,0x00,0x00,  // 110 mov ecx,4
        0x67,0xf3,0xa5,            // 115 a16 rep movsd    (helper cell)
        0x48,                      // 118 dec eax
        0x75,0xea,                 // 119 jnz 105h         (self edge)
        0xeb,0xfe};                // 11b jmp $
    std::vector<u64> oracle;
    for(unsigned backend=0;backend<3;backend+=2) {
        x86_test::execution.native=backend!=0;
        x86_test::execution.hot_threshold=1u;
        x86_test::execution.asynchronous=false;
        setenv("PC_CI_PARA",backend==2?"1":"0",1);
        simd_core_bench<v80686_p3> m;
        x86_test::execution.native=false;
        x86_test::execution.hot_threshold=256;
        x86_test::execution.asynchronous=true;
        m.prime(code,sizeof code);
        m.cpu.set_native_enabled(backend!=0);
        for(u32 n=0;n<16;++n)m.mem[0x3000+n]=static_cast<u8>(0x40+n);
        auto &r=m.cpu.regs;r.EIP=0x100;r.ESP=0x2000;r.EBX=0;r.F.unpack(0x2);m.cpu.cycles=0;
        m.cpu.native_mask_refresh();
        const auto before=m.cpu.native_debug();
        u64 master=0;
        for(u32 slice=0;slice<100000 && r.EIP!=0x11b;++slice) {
            const i64 deadline=static_cast<i64>(master+23);
            m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,master+23,10000);
            m.cpu.end_virtual_block();
        }
        // Architectural state only: forward edges skip the deadline, so tiers end slices apart.
        std::vector<u64> actual{r.EAX,r.EBX,r.ECX,r.ESI,r.EDI,r.EIP,r.F.pack()&0x8d5,master,m.cpu.cycles};
        for(u32 n=0;n<16;++n)actual.push_back(m.mem[0x3400+n]);
        checks++;
        if(!backend)oracle=actual;
        else if(!std::equal(actual.begin(),actual.begin()+7,oracle.begin()) ||
                !std::equal(actual.begin()+9,actual.end(),oracle.begin()+9)) {
            failures++;
            printf("FAIL para helper self-loop: ebx=%llu (CI %llu) eip=%llx eax=%llu cycles=%llu/%llu\n",
                   (unsigned long long)actual[1],(unsigned long long)oracle[1],(unsigned long long)actual[5],
                   (unsigned long long)actual[0],(unsigned long long)actual[7],(unsigned long long)oracle[7]);
        }
        if(backend==2) {
            const auto after=m.cpu.native_debug();checks++;
            if(after.para_entries==before.para_entries) {
                failures++;printf("FAIL para helper self-loop: loop never ran as a direct block\n");
            }
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Terminal segment loads and POPF end a decoded block only because later cells may be
// specialized on the old state. Para dispatches their successor through the aperture the helper
// leaves selected (its guard re-proves the capability word) instead of returning through C.
static void run_para_state_terminal_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb8,0x40,0x00,0x00,0x00,  // 100 mov eax,64
        0x43,                      // 105 inc ebx          (loop head)
        0x8c,0xda,                 // 106 mov edx,ds
        0x8e,0xda,                 // 108 mov ds,dx        (terminal helper)
        0x46,                      // 10a inc esi
        0x06,                      // 10b push es
        0x07,                      // 10c pop es           (terminal helper)
        0x47,                      // 10d inc edi
        0x9c,                      // 10e pushfd
        0x9d,                      // 10f popfd            (terminal helper)
        0x01,0xd9,                 // 110 add ecx,ebx
        0x48,                      // 112 dec eax
        0x75,0xf0,                 // 113 jnz 105h
        0xeb,0xfe};                // 115 jmp $
    // Flat ring-3 descriptors for the fixture's CS=1Bh and DS/ES/SS=23h.
    const u8 gdt[40]{0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
                     0xff,0xff,0,0,0,0xfa,0xcf,0, 0xff,0xff,0,0,0,0xf2,0xcf,0};
    std::vector<u64> oracle;
    for(unsigned backend=0;backend<3;backend+=2) {
        x86_test::execution.native=backend!=0;
        x86_test::execution.hot_threshold=1u;
        x86_test::execution.asynchronous=false;
        setenv("PC_CI_PARA",backend==2?"1":"0",1);
        simd_core_bench<v80686_p3> m;
        x86_test::execution.native=false;
        x86_test::execution.hot_threshold=256;
        x86_test::execution.asynchronous=true;
        m.prime(code,sizeof code);
        memcpy(m.mem+0x12000,gdt,sizeof gdt);
        m.cpu.set_native_enabled(backend!=0);
        auto &r=m.cpu.regs;r.EIP=0x100;r.ESP=0x2000;r.EBX=r.ECX=r.ESI=r.EDI=0;r.F.unpack(0x2);
        r.GDTR.base=0x12000;r.GDTR.limit=sizeof gdt-1;m.cpu.cycles=0;
        m.cpu.native_mask_refresh();
        const auto before=m.cpu.native_debug();
        u64 master=0;
        // Threshold 1 compiles each block on its first entry: only those first entries (and the
        // final JMP $) may come from C. Stop at the JMP $ rather than spinning on it.
#if defined(PC_CHURN_CENSUS)
        const u64 begins=m.cpu.churn.begin_block;
#endif
        for(u32 slice=0;slice<1000 && r.EIP!=0x115;++slice) {
            const i64 deadline=static_cast<i64>(master+1000000);
            m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,master+1000000,64*12+4);
            m.cpu.end_virtual_block();
        }
#if defined(PC_CHURN_CENSUS)
        const u64 c_entries=m.cpu.churn.begin_block-begins;
#endif
        std::vector<u64> actual{r.EAX,r.EBX,r.ECX,r.ESI,r.EDI,r.EIP,r.F.pack()&0x8d5,r.DS,r.ES};
        checks++;
        if(!backend)oracle=actual;
        else if(actual!=oracle) {
            failures++;
            printf("FAIL para state terminal: eax=%llx ebx=%llx ecx=%llx esi=%llx edi=%llx eip=%llx (CI ebx=%llx ecx=%llx eip=%llx)\n",
                   (unsigned long long)actual[0],(unsigned long long)actual[1],(unsigned long long)actual[2],
                   (unsigned long long)actual[3],(unsigned long long)actual[4],(unsigned long long)actual[5],
                   (unsigned long long)oracle[1],(unsigned long long)oracle[2],(unsigned long long)oracle[5]);
        }
        if(backend==2) {
            const auto after=m.cpu.native_debug();checks+=2;
            if(after.para_entries==before.para_entries) {
                failures++;printf("FAIL para state terminal: loop never ran as a direct block\n");
            }
            if(r.EAX!=0) {
                failures++;printf("FAIL para state terminal: eax=%llx after the loop\n",(unsigned long long)r.EAX);
            }
#if defined(PC_CHURN_CENSUS)
            // Three terminal helpers per iteration used to cost three C re-entries each.
            if(c_entries>16) {
                failures++;printf("FAIL para state terminal: %llu C block entries for 64 iterations\n",
                                  (unsigned long long)c_entries);
            }
#endif
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// FS/GS shape is volatile capability state: it does not select a HOT bank, so a block which
// reads through FS must prove the FS shape it was compiled under at entry. One shared block
// runs alternately with a flat FS and an FS based at 3000h.
static void run_para_fs_volatile_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb8,0x40,0x00,0x00,0x00,  // 100 mov eax,64
        0xba,0x23,0x00,0x00,0x00,  // 105 mov edx,23h       (flat)
        0x8e,0xe2,                 // 10a mov fs,dx
        0xe8,0x2f,0x00,0x00,0x00,  // 10c call 140h
        0x01,0xde,                 // 111 add esi,ebx
        0xba,0x2b,0x00,0x00,0x00,  // 113 mov edx,2bh       (base 3000h)
        0x8e,0xe2,                 // 118 mov fs,dx
        0xe8,0x21,0x00,0x00,0x00,  // 11a call 140h
        0x01,0xdf,                 // 11f add edi,ebx
        0x48,                      // 121 dec eax
        0x75,0xe1,                 // 122 jnz 105h
        0xeb,0xfe};                // 124 jmp $
    const u8 callee[]{0x64,0x8b,0x1d,0x10,0x00,0x00,0x00,  // 140 mov ebx,fs:[10h]
                      0xc3};                               // 147 ret
    const u8 gdt[48]{0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
                     0xff,0xff,0,0,0,0xfa,0xcf,0,       // 18h: flat ring-3 code
                     0xff,0xff,0,0,0,0xf2,0xcf,0,       // 20h: flat ring-3 data
                     0xff,0xff,0x00,0x30,0,0xf2,0x40,0}; // 28h: data, base 3000h, 64 KiB
    std::vector<u64> oracle;
    for(unsigned backend=0;backend<3;backend+=2) {
        x86_test::execution.native=backend!=0;
        x86_test::execution.hot_threshold=1u;
        x86_test::execution.asynchronous=false;
        setenv("PC_CI_PARA",backend==2?"1":"0",1);
        simd_core_bench<v80686_p3> m;
        x86_test::execution.native=false;
        x86_test::execution.hot_threshold=256;
        x86_test::execution.asynchronous=true;
        m.prime(code,sizeof code);
        memcpy(m.mem+0x140,callee,sizeof callee);
        memcpy(m.mem+0x12000,gdt,sizeof gdt);
        const u32 flat=1,based=0x100;
        memcpy(m.mem+0x10,&flat,4);memcpy(m.mem+0x3010,&based,4);
        m.cpu.set_native_enabled(backend!=0);
        auto &r=m.cpu.regs;r.EIP=0x100;r.ESP=0x2000;r.EBX=r.ESI=r.EDI=0;r.F.unpack(0x2);
        r.GDTR.base=0x12000;r.GDTR.limit=sizeof gdt-1;m.cpu.cycles=0;
        m.cpu.native_mask_refresh();
        const auto before=m.cpu.native_debug();
        u64 master=0;
        for(u32 slice=0;slice<1000 && r.EIP!=0x124;++slice) {
            const i64 deadline=static_cast<i64>(master+1000000);
            m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,master+1000000,64*16+8);
            m.cpu.end_virtual_block();
        }
        std::vector<u64> actual{r.EAX,r.ESI,r.EDI,r.EIP,r.F.pack()&0x8d5,r.FS};
        checks++;
        if(!backend) {
            oracle=actual;
            if(r.ESI!=64 || r.EDI!=64*0x100) {
                failures++;printf("FAIL para FS volatile: CI oracle esi=%llx edi=%llx\n",
                                  (unsigned long long)r.ESI,(unsigned long long)r.EDI);
            }
        } else if(actual!=oracle) {
            failures++;
            printf("FAIL para FS volatile: esi=%llx edi=%llx eip=%llx (CI esi=%llx edi=%llx)\n",
                   (unsigned long long)actual[1],(unsigned long long)actual[2],(unsigned long long)actual[3],
                   (unsigned long long)oracle[1],(unsigned long long)oracle[2]);
        }
        if(backend==2) {
            checks++;
            if(m.cpu.native_debug().para_entries==before.para_entries) {
                failures++;printf("FAIL para FS volatile: nothing ran as a direct block\n");
            }
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// A tiny self-loop branches back inside its own para artifact and tests the deadline on every
// back edge. Sliced at several deadlines, it must retire exactly like CI: a flags-dead head with
// a memory read (fast ADD/JGE check), a CF-live DEC/JNZ loop (flags-neutral check), and a bare
// LOOP (counted edge, every flag live).
static void run_para_self_loop_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb8,0x25,0x00,0x00,0x00,       // 100 mov eax,37
        0x8b,0x1d,0x00,0x30,0x00,0x00,  // 105 mov ebx,[3000h]
        0x01,0xde,                      // 10b add esi,ebx
        0x48,                           // 10d dec eax
        0x75,0xf5,                      // 10e jnz 105h
        0xb9,0x1d,0x00,0x00,0x00,       // 110 mov ecx,29
        0x47,                           // 115 inc edi
        0x49,                           // 116 dec ecx
        0x75,0xfc,                      // 117 jnz 115h
        0xb9,0x2d,0x00,0x00,0x00,       // 119 mov ecx,45
        0xe2,0xfe,                      // 11e loop 11eh
        0xeb,0xfe};                     // 120 jmp $
    for(const u64 slice:{7ull,23ull,1000ull}) {
        std::vector<u64> oracle;
        // Every tier must reach the identical final state for each scheduler slice size, and CI
        // and the JIT must leave every slice at the same guest point.
        std::vector<std::pair<u32,u64>> exits[3];
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            x86_test::execution.hot_threshold=1u;
            x86_test::execution.asynchronous=false;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            simd_core_bench<v80686_p3> m;
            x86_test::execution.native=false;
            x86_test::execution.hot_threshold=256;
            x86_test::execution.asynchronous=true;
            m.prime(code,sizeof code);
            const u32 three=3;memcpy(m.mem+0x3000,&three,4);
            m.cpu.set_native_enabled(backend!=0);
            auto &r=m.cpu.regs;r.EIP=0x100;r.ESP=0x2000;r.EBX=r.ECX=r.ESI=r.EDI=0;r.F.unpack(0x3); // CF set
            m.cpu.cycles=0;
            m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=0;
            for(u32 n=0;n<100000 && r.EIP!=0x120;++n) {
                const i64 deadline=static_cast<i64>(master+slice);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&deadline,master+slice,10000);
                m.cpu.end_virtual_block();
                exits[backend].push_back({r.EIP,master});
            }
            std::vector<u64> actual{r.EAX,r.EBX,r.ECX,r.ESI,r.EDI,r.EIP,r.F.pack()&0x8d5};
            checks++;
            if(!backend) {
                oracle=actual;
                if(r.ESI!=111 || r.EDI!=29 || r.ECX!=0 || r.EIP!=0x120) {
                    failures++;printf("FAIL para self loop: CI oracle slice=%llu esi=%llu edi=%llu ecx=%llu\n",
                        (unsigned long long)slice,(unsigned long long)r.ESI,(unsigned long long)r.EDI,
                        (unsigned long long)r.ECX);
                }
            } else if(actual!=oracle) {
                failures++;
                printf("FAIL para self loop: slice=%llu eax=%llx esi=%llx edi=%llx ecx=%llx eip=%llx fl=%llx (CI esi=%llx edi=%llx ecx=%llx fl=%llx)\n",
                    (unsigned long long)slice,(unsigned long long)actual[0],(unsigned long long)actual[3],
                    (unsigned long long)actual[4],(unsigned long long)actual[2],(unsigned long long)actual[5],
                    (unsigned long long)actual[6],(unsigned long long)oracle[3],(unsigned long long)oracle[4],
                    (unsigned long long)oracle[2],(unsigned long long)oracle[6]);
            }
            if(backend==1) {
                checks++;
                if(!m.cpu.native_compile_debug().compiles) {
                    failures++;printf("FAIL para self loop: slice=%llu the MIR JIT compiled nothing\n",
                                      (unsigned long long)slice);
                }
            }
            if(backend==2) {
                checks++;
                if(m.cpu.native_debug().para_entries==before.para_entries) {
                    failures++;printf("FAIL para self loop: slice=%llu nothing ran direct\n",
                                      (unsigned long long)slice);
                }
            }
        }
        checks++;
        if(exits[0]!=exits[1]) {
            failures++;
            size_t n=0;
            while(n<exits[0].size() && n<exits[1].size() && exits[0][n]==exits[1][n])++n;
            printf("FAIL para self loop: slice=%llu CI/JIT burst exits diverge at #%zu of %zu/%zu",
                   (unsigned long long)slice,n,exits[0].size(),exits[1].size());
            if(n<exits[0].size() && n<exits[1].size())
                printf(" (CI %x@%llu JIT %x@%llu)",exits[0][n].first,(unsigned long long)exits[0][n].second,
                       exits[1][n].first,(unsigned long long)exits[1][n].second);
            printf("\n");
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Wait loops as idle time (core::wait_loops_idle) in para: the MIR tier's contract
// (x86_native_tests.cpp, run_wait_loop_idle_contract) on para's self-loop tail. Direct3D's GPU
// semaphore wait and a byte poll idle; an AH counter beside the poll carries its count and does not.
// Sliced at deadlines from the loop's cost, para with idle wait loops leaves every slice exactly as CI
// does (master, cycles, EIP, EAX, ECX, EDI, flags), the iterations it spends in one step counted as
// idle. Under dynamic timing it parks at its head after one iteration, its registers and flags CI's
// after one. Released, the loop falls through to CI's store. A loop that does not idle charges its
// clock with ADD (para_loop_fast_deadline): its head writes every status flag before reading one, so
// at its deadline they are dead and CI's are not compared.
static void run_para_wait_loop_idle_contract() {
#if defined(EMUSYNE_X64_PARA)
    struct loop {const char *name;std::vector<u8> code;bool waits;}; // at 100h, then mov [7000h],eax; jmp $
    const loop loops[]{
        {"d3d",{0x8b,0x0a,0x8b,0xfe,0x2b,0xf9,0x3b,0xc7,0x72,0xf6},true},
        {"byte-poll",{0x8a,0x02,0x84,0xc0,0x74,0xfa},true},
        // LOTR: The Third Age's timer wait: mov ecx,[edx]; sub ecx,eax; cvtsi2ss xmm1,ecx;
        // comiss xmm0,xmm1; ja (XMM0 = 50.0: waiting at a count of 0, released at 98).
        {"sse-timer",{0x8b,0x0a,0x2b,0xc8,0xf3,0x0f,0x2a,0xc9,0x0f,0x2f,0xc1,0x77,0xf3},true},
        {"ah-counter",{0x8a,0x02,0x80,0xc4,0x01,0x84,0xc0,0x74,0xf7},false}};
    enum {CI,PARA,PARA_IDLE};
    static const char *const tier_name[]{"ci","para","para-idle"};
    struct result {u64 master,cycles;u32 eip,eax,ecx,edi,flags;};
    for(const auto &l:loops)
    for(const u32 scale:{1u,117u}) {
        if(!l.waits && scale!=1)continue;
        std::vector<u8> code=l.code;
        code.insert(code.end(),{0xa3,0x00,0x70,0x00,0x00,0xeb,0xfe});
        const u32 after=0x100+static_cast<u32>(l.code.size())+5;
        u32 released_oracle=0;
        std::vector<u64> slices;
        std::vector<result> oracle;
        u64 cost=0;
        for(const u32 tier:{CI,PARA,PARA_IDLE}) {
            x86_test::execution.native=tier!=CI;
            x86_test::execution.hot_threshold=1u;
            x86_test::execution.asynchronous=false;
            setenv("PC_CI_PARA",tier!=CI?"1":"0",1);
            simd_core_bench<v80686_p3> m;
            x86_test::execution.native=false;
            x86_test::execution.hot_threshold=256;
            x86_test::execution.asynchronous=true;
            m.cpu.instruction_tick_scale=scale;
            m.prime(code.data(),code.size());
            m.cpu.regs.CR4|=(1u<<9)|(1u<<10); // OSFXSR, OSXMMEXCPT: the SSE timer's CVTSI2SS and COMISS
            m.cpu.set_native_enabled(tier!=CI);
            m.cpu.set_wait_loops_idle(tier==PARA_IDLE);
            m.cpu.native_mask_refresh();
            auto &r=m.cpu.regs;
            r.EDX=0x6000;r.ESI=100;r.EAX=5;r.ESP=0x2000;
            m.cpu.xmm[0].lane[0]=std::bit_cast<u32>(50.0f); // the SSE timer's threshold
            memset(m.mem+0x6000,0,4); // the GPU's count: 100 - 0 > 5, still waiting
            u64 master=1000;
            const auto state=[&]{return result{master,m.cpu.cycles,r.EIP,r.EAX,r.ECX,r.EDI,r.F.pack()&0xcd5u};};
            const auto run_slice=[&](u64 slice) {
                r.EIP=0x100;
                const i64 event=static_cast<i64>(master+slice);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&event,master-1,10000);
                m.cpu.end_virtual_block();
            };
            // Warm up (para compiles at first entry), and measure one iteration's cost on CI.
            for(u32 n=0;n<2;++n)run_slice(1);
            if(tier==CI) {
                const u64 before=m.cpu.cycles;
                run_slice(1);
                cost=m.cpu.cycles-before;
                slices={1,cost,cost+1,2*cost,2*cost+1,3*cost-1,100*cost,100*cost+cost/2,20577*cost+3,7};
            } else run_slice(1);
            const auto entries_before=m.cpu.native_debug().para_entries;
            for(u32 pass=0;pass<slices.size();++pass) {
                const u64 idle_before=m.cpu.wait_idle_ticks,idles_before=m.cpu.wait_idles,cycles_before=m.cpu.cycles;
                run_slice(slices[pass]);
                const result got=state();
                if(tier==CI)oracle.push_back(got);
                const result &want=oracle[pass];
                // CI ran ceil(slice / cost) iterations; the idle tier ran the first and spent the rest.
                const u64 iterations=(got.cycles-cycles_before)/(cost?cost:1);
                const u64 idle_want=tier==PARA_IDLE && l.waits && iterations>1?(iterations-1)*cost:0;
                const u64 idles_want=idle_want?1:0;
                const bool flags_dead=tier==PARA || (tier==PARA_IDLE && !l.waits);
                checks++;
                if(got.master!=want.master || got.cycles!=want.cycles || got.eip!=want.eip || got.eax!=want.eax ||
                   got.ecx!=want.ecx || got.edi!=want.edi || (!flags_dead && got.flags!=want.flags) || m.cpu.wait_parked ||
                   m.cpu.wait_idle_ticks-idle_before!=idle_want || m.cpu.wait_idles-idles_before!=idles_want) {
                    failures++;
                    printf("FAIL para wait-loop-idle %s %s scale=%u slice=%llu master=%llu/%llu cycles=%llu/%llu "
                           "eip=%x/%x eax=%x/%x ecx=%x/%x edi=%x/%x flags=%x/%x parked=%u idle=%llu/%llu idles=%llu/%llu\n",
                           l.name,tier_name[tier],scale,(unsigned long long)slices[pass],
                           (unsigned long long)got.master,(unsigned long long)want.master,
                           (unsigned long long)got.cycles,(unsigned long long)want.cycles,got.eip,want.eip,
                           got.eax,want.eax,got.ecx,want.ecx,got.edi,want.edi,got.flags,want.flags,m.cpu.wait_parked,
                           (unsigned long long)(m.cpu.wait_idle_ticks-idle_before),(unsigned long long)idle_want,
                           (unsigned long long)(m.cpu.wait_idles-idles_before),(unsigned long long)idles_want);
                }
            }
            if(tier!=CI) {
                checks++;
                if(m.cpu.native_debug().para_entries==entries_before) {
                    failures++;printf("FAIL para wait-loop-idle %s %s scale=%u: nothing ran direct\n",l.name,tier_name[tier],scale);
                }
            }
            // Dynamic timing: no deadline at block ends. A waiting loop parks at its head after one
            // iteration, charged once, its registers and flags CI's after one iteration.
            if(l.waits && l.code.size()==10 && tier==PARA_IDLE && scale==1 && m.cpu.wait_idles) {
                memset(m.mem+0x6000,0,4);
                m.cpu.set_dynamic_timing(true,false);
                for(u32 pass=0;pass<3;++pass) {
                    m.cpu.wait_parked=false;
                    const u64 cycles=m.cpu.cycles;
                    const i64 event=static_cast<i64>(master+100'000'000);
                    r.EIP=0x100;
                    const auto entries=m.cpu.native_debug().para_entries;
                    m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&event,master-1,10000);
                    m.cpu.end_virtual_block();
                    // The first pass recompiles for dynamic timing on CI, which iterates to the deadline.
                    if(m.cpu.native_debug().para_entries==entries)continue;
                    const result &one=oracle[0]; // CI after one iteration (slice 1)
                    checks++;
                    if(!m.cpu.wait_parked || r.EIP!=0x100 || m.cpu.cycles-cycles!=cost || r.ECX!=one.ecx ||
                       r.EDI!=one.edi || (r.F.pack()&0xcd5u)!=one.flags) {
                        failures++;
                        printf("FAIL para wait-loop-idle dynamic pass=%u parked=%u eip=%x cycles+%llu/%llu ecx=%x/%x "
                               "edi=%x/%x flags=%x/%x\n",pass,m.cpu.wait_parked,r.EIP,
                               (unsigned long long)(m.cpu.cycles-cycles),(unsigned long long)cost,r.ECX,one.ecx,
                               r.EDI,one.edi,r.F.pack()&0xcd5u,one.flags);
                    }
                }
                m.cpu.set_dynamic_timing(false,false);
            }
            // Released (100 - 98 <= 5; AL = 98, not zero), the loop falls through to the store. What it
            // stores (EAX, the AH counter's count with it) is CI's.
            const u32 count=98;
            memcpy(m.mem+0x6000,&count,4);
            memset(m.mem+0x7000,0,4);
            run_slice(1000);
            u32 stored{};
            memcpy(&stored,m.mem+0x7000,4);
            if(tier==CI)released_oracle=stored;
            checks++;
            if(stored!=released_oracle || r.EIP!=after) {
                failures++;
                printf("FAIL para wait-loop-idle %s %s scale=%u released stored=%x/%x eip=%x\n",l.name,
                       tier_name[tier],scale,stored,released_oracle,r.EIP);
            }
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// (para: the MIR tier's run_wait_cycle_idle_contract on para's taken edges, x64_integer_bridge.inc.)
// The Xbox kernel's idle loop as a two-block wait cycle (x86_native_jit::wait_cycle_shape): A opens an
// interrupt window and looks at the DPC queue (sti; nop; nop; cli; cmp ebp,[ebp]; je B), B at the next
// thread (cmp dword [ebx+2Ch],0; je A). With wait loops idle, MIR spends the whole cycles that end before
// a fixed clock's deadline in one step once a cycle has gone round (each block's taken edge marks it,
// core::wait_cycle_from): master, the CPU clock, EIP, registers and flags must be the CI's at every
// deadline, at two instruction scales. Under dynamic timing it parks at A's head after a cycle, as a
// cycle with a window (wait_parked 2). A queued DPC or a ready thread leaves it as before.
static void run_para_wait_cycle_idle_contract() {
#if defined(EMUSYNE_X64_PARA)
    const auto saved_execution = x86_test::execution;
    // The exits count (inc ecx) until the deadline, so the time they began shows in ECX.
    const u8 code[] = {
        0xfb, 0x90, 0x90, 0xfa, 0x3b, 0x6d, 0x00, 0x74, 0x08, // 100: A: sti; nop; nop; cli; cmp ebp,[ebp]; je B
        0xa3, 0x00, 0x70, 0x00, 0x00, 0x41, 0xeb, 0xfd,       // 109: a DPC: mov [7000h],eax; count
        0x83, 0x7b, 0x2c, 0x00, 0x74, 0xe9,                   // 111: B: cmp dword [ebx+2Ch],0; je A
        0xa3, 0x04, 0x70, 0x00, 0x00,                         // 117: a thread: mov [7004h],eax
        0x83, 0x3d, 0x08, 0x70, 0x00, 0x00, 0x00, 0x75, 0x03, //      cmp dword [7008h],0; jne 128h
        0x41, 0xeb, 0xfd,                                     // 125: count
        0xc7, 0x43, 0x2c, 0x00, 0x00, 0x00, 0x00,             // 128: no next thread after all,
        0xc7, 0x45, 0x00, 0x00, 0x70, 0x00, 0x00,             //      a DPC queued,
        0xeb, 0xd9,                                           //      and back into B: jmp 111h
        0xeb, 0xd7};                                          // 138: jmp B, into the cycle from elsewhere
    const std::vector<u8> bytes(code, code + sizeof code);
    enum { CI, PARA, PARA_IDLE };
    static const char *const tier_name[] = {"ci", "para", "para-idle"};
    struct result { u64 master, cycles; u32 eip, eax, ebx, ebp, flags, ifl; };
    const auto failures_before = failures;
    for (const u32 scale : {1u, 117u}) {
        std::vector<u64> slices;
        std::vector<result> oracle;
        u64 cost = 0; // one cycle, A and B
        struct exit_result { u64 master, cycles; u32 eip, count, flags, ifl; }; // master, clock: advances
        exit_result exit_oracle[4]{};
        for (const u32 tier : {CI, PARA, PARA_IDLE}) {
            x86_test::execution = saved_execution;
            x86_test::execution.native = tier != CI;
            x86_test::execution.asynchronous = false;
            x86_test::execution.tiered_compilation = false;
            x86_test::execution.mir_upgrades = false;
            x86_test::execution.hot_threshold = 2; // compiled hot, once the loop has gone round
            setenv("PC_CI_PARA", tier != CI ? "1" : "0", 1);
            simd_core_bench<v80686_p3> m;
            m.cpu.instruction_tick_scale = scale;
            m.prime(bytes.data(), bytes.size());
            m.cpu.set_native_enabled(tier != CI);
            x86_test::execution = saved_execution;
            m.cpu.set_wait_loops_idle(tier == PARA_IDLE);
            m.cpu.regs.EAX = 5;
            m.cpu.regs.EBP = 0x6000;
            m.cpu.regs.EBX = 0x6100;
            const u32 empty = 0x6000;
            memcpy(m.mem + 0x6000, &empty, 4);  // the DPC queue's head points at itself: empty
            memset(m.mem + 0x612c, 0, 4);        // no next thread
            m.cpu.regs.F.IF = 0;
            m.cpu.regs.F.IOPL = 3;               // STI and CLI at the harness's CPL, as the kernel's at 0
            m.cpu.native_mask_refresh();
            u64 master = 1000;
            const auto state = [&]() {
                return result{master, m.cpu.cycles, m.cpu.regs.EIP, m.cpu.regs.EAX, m.cpu.regs.EBX, m.cpu.regs.EBP,
                              m.cpu.regs.F.pack() & 0xcd5u, u32(m.cpu.regs.F.IF)};
            };
            const auto run_slice = [&](u64 slice) {
                m.cpu.regs.EIP = 0x100;
                const i64 event = static_cast<i64>(master + slice);
                const int reason = X86_FAULT_SETJMP(m.cpu.fault_context());
                if (!reason) {
                    m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master, &event, master - 1, 10000);
                    m.cpu.end_virtual_block();
                }
                return reason;
            };
            for (u32 n = 0; n < 4; ++n) run_slice(40 * scale); // round the loop: both blocks decoded, then hot
            if (tier == CI) {
                // One cycle: A to B (the deadline after A), then B back to A.
                const u64 before = m.cpu.cycles;
                run_slice(1);
                const i64 event = static_cast<i64>(master + 1);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master, &event, master - 1, 10000);
                m.cpu.end_virtual_block();
                cost = m.cpu.cycles - before;
                slices = {1, cost, cost + 1, 2 * cost, 2 * cost + 1, 3 * cost - 1, 50 * cost, 50 * cost + cost / 2,
                          20577 * cost + 3, 7};
            } else {
                run_slice(1);
                const i64 event = static_cast<i64>(master + 1);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master, &event, master - 1, 10000);
                m.cpu.end_virtual_block();
            }
            const u64 idle_before = m.cpu.wait_idle_ticks;
            for (u32 pass = 0; pass < slices.size(); ++pass) {
                const auto native = m.cpu.native_debug().para_entries;
                const int reason = run_slice(slices[pass]);
                const result got = state();
                if (tier == CI) oracle.push_back(got);
                const result &want = oracle[pass];
                const bool ran_native = tier == CI || m.cpu.native_debug().para_entries > native;
                ++checks;
                if (reason || !ran_native || got.master != want.master || got.cycles != want.cycles ||
                    got.eip != want.eip || got.eax != want.eax || got.ebx != want.ebx || got.ebp != want.ebp ||
                    got.flags != want.flags || got.ifl != want.ifl || m.cpu.wait_parked) {
                    ++failures;
                    printf("FAIL para wait-cycle-idle %s scale=%u slice=%llu reason=%d native=%u master=%llu/%llu "
                           "cycles=%llu/%llu eip=%x/%x flags=%x/%x if=%u/%u parked=%u\n", tier_name[tier], scale,
                           (unsigned long long)slices[pass], reason, ran_native, (unsigned long long)got.master,
                           (unsigned long long)want.master, (unsigned long long)got.cycles,
                           (unsigned long long)want.cycles, got.eip, want.eip, got.flags, want.flags, got.ifl,
                           want.ifl, unsigned(m.cpu.wait_parked));
                }
            }
            // Only the idle tier leaves cycles unrun, and it must have (the far deadlines).
            ++checks;
            if ((m.cpu.wait_idle_ticks != idle_before) != (tier == PARA_IDLE)) {
                ++failures;
                printf("FAIL para wait-cycle-idle %s scale=%u idle ticks %llu -> %llu\n", tier_name[tier], scale,
                       (unsigned long long)idle_before, (unsigned long long)m.cpu.wait_idle_ticks);
            }
            // Dynamic timing: after one cycle it parks at A's head, a cycle with a window (2).
            if (tier == PARA_IDLE && scale == 1 && m.cpu.wait_idle_ticks != idle_before &&
                failures == failures_before) {
                m.cpu.set_dynamic_timing(true, false);
                for (u32 pass = 0; pass < 3; ++pass) {
                    m.cpu.wait_parked = 0;
                    const u64 cycles = m.cpu.cycles;
                    const i64 event = static_cast<i64>(master + 100'000'000);
                    m.cpu.regs.EIP = 0x100;
                    const auto native = m.cpu.native_debug().para_entries;
                    const int reason = X86_FAULT_SETJMP(m.cpu.fault_context());
                    if (!reason) {
                        m.cpu.begin_virtual_block();
                        m.cpu.run_virtual_block(&master, &event, master - 1, 10000);
                        m.cpu.end_virtual_block();
                    }
                    // The first pass rebuilds both blocks for dynamic timing, going round on the CI meanwhile.
                    if (pass == 0 || m.cpu.native_debug().para_entries == native) continue;
                    ++checks;
                    if (reason || m.cpu.wait_parked != 2 || m.cpu.regs.EIP != 0x100 || m.cpu.cycles - cycles != cost ||
                        m.cpu.regs.F.IF) {
                        ++failures;
                        printf("FAIL para wait-cycle-idle dynamic pass=%u reason=%d parked=%u eip=%x cycles+%llu/%llu if=%u\n",
                               pass, reason, unsigned(m.cpu.wait_parked), m.cpu.regs.EIP,
                               (unsigned long long)(m.cpu.cycles - cycles), (unsigned long long)cost,
                               unsigned(m.cpu.regs.F.IF));
                    }
                }
                m.cpu.set_dynamic_timing(false, false);
            }
            // Each exit as the CI takes it, its count (when it left) and clock: 0, a queued DPC leaves
            // through A; 1, a ready thread through B. 2, entered at B from elsewhere with a DPC queued:
            // B's taken edge must not take the cycle as going round (A has not taken its branch).
            // 3, A's taken edge, then B leaves for a thread that changes its mind, queues a DPC and
            // comes back into B: A's mark predates that, so B's taken edge must not idle on it.
            for (const u32 exit : {0u, 1u, 2u, 3u}) {
                const u32 full = 0x7000, none = 0, thread = 1, again = exit == 3;
                const auto arm = [&]() {
                    memcpy(m.mem + 0x6000, exit == 0 || exit == 2 ? &full : &empty, 4);
                    memcpy(m.mem + 0x612c, exit == 1 || exit == 3 ? &thread : &none, 4);
                    memset(m.mem + 0x7000, 0, 8);
                    memcpy(m.mem + 0x7008, &again, 4);
                    m.cpu.regs.ECX = 0;
                };
                const u32 entry = exit == 2 ? 0x138 : 0x100;
                const auto enter = [&](u64 slice) {
                    m.cpu.regs.EIP = entry;
                    const i64 event = static_cast<i64>(master + slice);
                    const int reason = X86_FAULT_SETJMP(m.cpu.fault_context());
                    if (!reason) {
                        m.cpu.begin_virtual_block();
                        m.cpu.run_virtual_block(&master, &event, master - 1, 10000);
                        m.cpu.end_virtual_block();
                    }
                    return reason;
                };
                memcpy(m.mem + 0x6000, &empty, 4);
                memset(m.mem + 0x612c, 0, 4);
                for (u32 n = 0; n < 2; ++n) run_slice(1); // published again after any timing switch
                // The exit's own code run first, decoded and hot (a fresh decode ends the run), so the
                // measured entry flows through it in one run.
                for (u32 n = 0; n < 3; ++n) {
                    arm();
                    enter(200 * scale);
                }
                arm();
                const u64 entry_master = master, entry_cycles = m.cpu.cycles;
                const int reason = enter(1000 * scale);
                u32 stored[2]{};
                memcpy(stored, m.mem + 0x7000, 8);
                const exit_result got{master - entry_master, m.cpu.cycles - entry_cycles, m.cpu.regs.EIP,
                                      m.cpu.regs.ECX, m.cpu.regs.F.pack() & 0xcd5u, u32(m.cpu.regs.F.IF)};
                if (tier == CI) exit_oracle[exit] = got;
                const exit_result &want = exit_oracle[exit];
                const bool stores_ok = (exit == 1 || stored[0] == 5) && (exit == 0 || exit == 2 || stored[1] == 5);
                ++checks;
                if (reason || !stores_ok || !got.count || got.master != want.master || got.cycles != want.cycles ||
                    got.eip != want.eip || got.count != want.count || got.flags != want.flags || got.ifl != want.ifl) {
                    ++failures;
                    printf("FAIL para wait-cycle-idle %s scale=%u exit=%u reason=%d stored=%x,%x eip=%x/%x count=%u/%u "
                           "master=+%llu/+%llu cycles=+%llu/+%llu\n",
                           tier_name[tier], scale, exit, reason, stored[0], stored[1], got.eip, want.eip, got.count,
                           want.count, (unsigned long long)got.master, (unsigned long long)want.master,
                           (unsigned long long)got.cycles, (unsigned long long)want.cycles);
                }
                memcpy(m.mem + 0x6000, &empty, 4);
                memset(m.mem + 0x612c, 0, 4);
                memset(m.mem + 0x7008, 0, 4);
            }
        }
    }
    x86_test::execution = saved_execution;
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Real mode runs as para: 16-bit code on non-flat segments with paging off, a 16-bit stack
// (SS.B=0), near CALL/RET and a Jcc loop wrapping IP at 64K, dispatched by linear address.
static void run_para_real_mode_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb8,0x40,0x00,            // 0000 mov ax,64
        0x50,                      // 0003 push ax          (loop head)
        0xe8,0x0a,0x00,            // 0004 call 0011h
        0x58,                      // 0007 pop ax
        0x01,0xde,                 // 0008 add si,bx
        0x48,                      // 000a dec ax
        0x75,0xf6,                 // 000b jnz 0003h
        0xeb,0xfe,                 // 000d jmp $
        0x90,0x90,                 // 000f
        0x8b,0x1e,0x00,0x02,       // 0011 mov bx,[0200h]   (DS:0200 = linear 3200h)
        0x47,                      // 0015 inc di
        0xc3};                     // 0016 ret
    std::vector<u64> oracle;
    for(unsigned backend=0;backend<3;backend+=2) {
        x86_test::execution.native=backend!=0;
        x86_test::execution.hot_threshold=1u;
        x86_test::execution.asynchronous=false;
        setenv("PC_CI_PARA",backend==2?"1":"0",1);
        simd_core_bench<v80686_p3> m;
        x86_test::execution.native=false;
        x86_test::execution.hot_threshold=256;
        x86_test::execution.asynchronous=true;
        m.prime(code,sizeof code); // code lands at linear 100h = CS 0010h:0000h
        m.use_supervisor_windows(); // real mode is CPL0: raw windows need the projections
        const u16 five=5;memcpy(m.mem+0x3200,&five,2);
        m.cpu.set_native_enabled(backend!=0);
        auto &r=m.cpu.regs;
        r.CR0=0x10;                // real mode, paging off
        for(auto &seg:m.cpu.segd)seg={};
        r.CS=0x0010;m.cpu.segd[SEG_CS].base=0x100;
        r.DS=r.ES=0x0300;m.cpu.segd[SEG_DS].base=m.cpu.segd[SEG_ES].base=0x3000;
        r.SS=0x0100;m.cpu.segd[SEG_SS].base=0x1000;
        r.EIP=0;r.ESP=0x800;r.EAX=r.EBX=r.ESI=r.EDI=0;r.F.unpack(0x2);m.cpu.cycles=0;
        m.cpu.native_mask_refresh();
        const auto before=m.cpu.native_debug();
        u64 master=0;
        for(u32 slice=0;slice<100000 && r.EIP!=0x000d;++slice) {
            const i64 deadline=static_cast<i64>(master+50);
            m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,master+50,10000);
            m.cpu.end_virtual_block();
        }
        std::vector<u64> actual{r.EAX,r.EBX,r.ESI,r.EDI,r.ESP,r.EIP,r.F.pack()&0x8d5};
        for(u32 n=0;n<8;n++)actual.push_back(m.mem[0x1000+0x7f8+n]);
        checks++;
        if(!backend) {
            oracle=actual;
            if(r.ESI!=320 || r.EDI!=64 || r.ESP!=0x800 || r.EIP!=0x000d) {
                failures++;printf("FAIL para real mode: CI oracle si=%llu di=%llu sp=%llx ip=%llx\n",
                    (unsigned long long)r.ESI,(unsigned long long)r.EDI,(unsigned long long)r.ESP,
                    (unsigned long long)r.EIP);
            }
        } else if(actual!=oracle) {
            failures++;
            printf("FAIL para real mode: ax=%llx bx=%llx si=%llx di=%llx sp=%llx ip=%llx fl=%llx (CI si=%llx di=%llx sp=%llx ip=%llx)\n",
                (unsigned long long)actual[0],(unsigned long long)actual[1],(unsigned long long)actual[2],
                (unsigned long long)actual[3],(unsigned long long)actual[4],(unsigned long long)actual[5],
                (unsigned long long)actual[6],(unsigned long long)oracle[2],(unsigned long long)oracle[3],
                (unsigned long long)oracle[4],(unsigned long long)oracle[5]);
        }
        if(backend==2) {
            checks++;
            const auto after=m.cpu.native_debug();
            if(after.para_entries==before.para_entries) {
                failures++;printf("FAIL para real mode: no real-mode block ran as para\n");
            }
        }
    }
    unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Real-mode segment/flag cells run natively in para (no helper cells): PUSH Sreg, MOV r/m,Sreg,
// PUSHF, CLI, STI with its shadow successor, and a terminal POPF, compared with CI.
static void run_para_real_flags_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb9,0x20,0x00,            // 0000 mov cx,32
        0x1e,                      // 0003 push ds          (loop head)
        0x5b,                      // 0004 pop bx
        0x8c,0xc0,                 // 0005 mov ax,es
        0x8c,0x1e,0x10,0x02,       // 0007 mov [0210h],ds
        0x9c,                      // 000b pushf
        0x5a,                      // 000c pop dx
        0xfa,                      // 000d cli
        0x01,0xde,                 // 000e add si,bx
        0xfb,                      // 0010 sti
        0x47,                      // 0011 inc di           (shadow successor)
        0x52,                      // 0012 push dx
        0x9d,                      // 0013 popf             (block terminal)
        0x49,                      // 0014 dec cx
        0x75,0xec,                 // 0015 jnz 0003h
        0xeb,0xfe};                // 0017 jmp $
    for(const char *helpers:{"1","0"}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;backend+=2) {
            x86_test::execution.native=backend!=0;
            x86_test::execution.hot_threshold=1u;
            x86_test::execution.asynchronous=false;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            setenv("PC_CI_PARA_HELPER",helpers,1); // 0: a non-native cell rejects its whole block
            simd_core_bench<v80686_p3> m;
            x86_test::execution.native=false;
            x86_test::execution.hot_threshold=256;
            x86_test::execution.asynchronous=true;
            m.prime(code,sizeof code); // code lands at linear 100h = CS 0010h:0000h
            m.use_supervisor_windows(); // real mode is CPL0: raw windows need the projections
            m.cpu.set_native_enabled(backend!=0);
            auto &r=m.cpu.regs;
            r.CR0=0x10;                // real mode, paging off
            for(auto &seg:m.cpu.segd)seg={};
            r.CS=0x0010;m.cpu.segd[SEG_CS].base=0x100;
            r.DS=0x0300;m.cpu.segd[SEG_DS].base=0x3000;
            r.ES=0x0340;m.cpu.segd[SEG_ES].base=0x3400;
            r.SS=0x0100;m.cpu.segd[SEG_SS].base=0x1000;
            for(u32 s=0;s<6;s++){m.cpu.segd[s].limit=0xFFFF;m.cpu.segd[s].valid=m.cpu.segd[s].wr=true;}
            r.EIP=0;r.ESP=0x800;r.EAX=r.EBX=r.ECX=r.EDX=r.ESI=r.EDI=0;r.F.unpack(0x0a93);m.cpu.cycles=0;
            m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=0;
            for(u32 slice=0;slice<100000 && r.EIP!=0x0017;++slice) {
                const i64 deadline=static_cast<i64>(master+50);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&deadline,master+50,10000);
                m.cpu.end_virtual_block();
            }
            std::vector<u64> actual{r.EAX,r.EBX,r.ECX,r.EDX,r.ESI,r.EDI,r.ESP,r.EIP,r.F.pack(),
                                    m.cpu.interrupt_inhibit?1u:0u,master};
            u16 stored=0;memcpy(&stored,m.mem+0x3210,2);actual.push_back(stored);
            checks++;
            if(!backend) {
                oracle=actual;
                if(r.ESI!=0x300*32 || r.EDI!=32 || r.EAX!=0x340 || stored!=0x300 || r.ESP!=0x800 ||
                   r.EIP!=0x0017 || !r.F.IF) {
                    failures++;printf("FAIL para real flags: CI oracle si=%llx di=%llx ax=%llx mem=%x fl=%x\n",
                        (unsigned long long)r.ESI,(unsigned long long)r.EDI,(unsigned long long)r.EAX,
                        stored,r.F.pack());
                }
            } else if(actual!=oracle) {
                failures++;
                printf("FAIL para real flags: helpers=%s",helpers);
                for(size_t k=0;k<actual.size();k++)
                    if(actual[k]!=oracle[k])printf(" [%zu para=%llx CI=%llx]",k,
                        (unsigned long long)actual[k],(unsigned long long)oracle[k]);
                printf("\n");
            }
            if(backend==2) {
                checks++;
                const u64 entries=m.cpu.native_debug().para_entries-before.para_entries;
                if(!entries || (helpers[0]=='0' && entries<2*32)) {
                    failures++;printf("FAIL para real flags: helpers=%s para entries=%llu, too few\n",helpers,(unsigned long long)entries);
                }
            }
        }
    }
    unsetenv("PC_CI_PARA");unsetenv("PC_CI_PARA_HELPER");
#else
    ++skipped;
#endif
}

// Real-mode segment loads run natively in para (no helper cells): MOV Sreg from a register and
// from memory, POP Sreg, LES, MOV SS with its shadow successor, and an unreal (4G-limit) FS load
// that becomes flat, compared with CI.
static void run_para_real_seg_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb9,0x10,0x00,               // 0000 mov cx,16
        0xb8,0x40,0x03,               // 0003 mov ax,0340h      (loop head)
        0x8e,0xc0,                    // 0006 mov es,ax
        0x26,0x8b,0x1e,0x00,0x00,     // 0008 mov bx,es:[0000h]
        0x1e,                         // 000d push ds
        0x07,                         // 000e pop es
        0xc4,0x3e,0x10,0x02,          // 000f les di,[0210h]
        0x26,0x03,0x36,0x00,0x00,     // 0013 add si,es:[0000h]
        0x8e,0x1e,0x20,0x02,          // 0018 mov ds,[0220h]
        0x8c,0xd2,                    // 001c mov dx,ss
        0x8e,0xd2,                    // 001e mov ss,dx
        0x90,                         // 0020 nop               (shadow successor)
        0x49,                         // 0021 dec cx
        0x75,0xdf,                    // 0022 jnz 0003h
        0xeb,0xfe,                    // 0024 jmp $             (end of the timed phase)
        0x31,0xc0,                    // 0026 xor ax,ax
        0x8e,0xe0,                    // 0028 mov fs,ax         (unreal FS becomes flat)
        0xeb,0xfe};                   // 002a jmp $
    for(const char *helpers:{"1","0"}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;backend+=2) {
            x86_test::execution.native=backend!=0;
            x86_test::execution.hot_threshold=1u;
            x86_test::execution.asynchronous=false;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            setenv("PC_CI_PARA_HELPER",helpers,1); // 0: a non-native cell rejects its whole block
            simd_core_bench<v80686_p3> m;
            x86_test::execution.native=false;
            x86_test::execution.hot_threshold=256;
            x86_test::execution.asynchronous=true;
            m.prime(code,sizeof code); // code lands at linear 100h = CS 0010h:0000h
            m.use_supervisor_windows(); // real mode is CPL0: raw windows need the projections
            const u8 far_pointer[]{0x34,0x12,0x80,0x03},ds_word[]{0x00,0x03};
            memcpy(m.mem+0x3210,far_pointer,sizeof far_pointer);memcpy(m.mem+0x3220,ds_word,2);
            const u16 five=5,seven=7;memcpy(m.mem+0x3400,&five,2);memcpy(m.mem+0x3800,&seven,2);
            m.cpu.set_native_enabled(backend!=0);
            auto &r=m.cpu.regs;
            r.CR0=0x10;                // real mode, paging off
            for(auto &seg:m.cpu.segd)seg={};
            r.CS=0x0010;m.cpu.segd[SEG_CS].base=0x100;
            r.DS=0x0300;m.cpu.segd[SEG_DS].base=0x3000;
            r.ES=0x0340;m.cpu.segd[SEG_ES].base=0x3400;
            r.SS=0x0100;m.cpu.segd[SEG_SS].base=0x1000;
            r.FS=0x0500;m.cpu.segd[SEG_FS].base=0x5000;
            for(u32 s=0;s<6;s++){m.cpu.segd[s].limit=0xFFFF;m.cpu.segd[s].valid=m.cpu.segd[s].wr=true;}
            m.cpu.segd[SEG_FS].limit=0xFFFFFFFFu; // unreal FS: base 5000h, so not yet flat
            r.EIP=0;r.ESP=0x800;r.EAX=r.EBX=r.ECX=r.EDX=r.ESI=r.EDI=0;r.F.unpack(0x0202);m.cpu.cycles=0;
            m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=0;
            const auto run_to=[&](u32 eip) {
                for(u32 slice=0;slice<100000 && r.EIP!=eip;++slice) {
                    const i64 deadline=static_cast<i64>(master+50);
                    m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&deadline,master+50,10000);
                    m.cpu.end_virtual_block();
                }
            };
            // A warm-up pass first: cold CI returns after each newly decoded owner, while
            // para resolves a cold successor inside its burst. The warm pass is timed.
            run_to(0x0024);
            r.EIP=0;r.EAX=r.EBX=r.ESI=r.EDI=0;r.ES=0x0340;m.cpu.segd[SEG_ES].base=0x3400;
            const u64 warm_start=master;
            run_to(0x0024);
            const u64 timed_master=master-warm_start;
            // Checked pass: every owner becomes checked-memory; the loads, LES and the ES:
            // reads take the real-mode checked path. Architectural state only.
            if(backend==2 && !X86::x86_region_test_access<v80686_p3>::promote_all_checked(m.cpu)) {
                failures++;printf("FAIL para real seg: helpers=%s nothing to promote\n",helpers);
            }
            r.EIP=0;r.EAX=r.EBX=r.ESI=r.EDI=0;r.ES=0x0340;m.cpu.segd[SEG_ES].base=0x3400;
            run_to(0x0024);
            const u64 checked_si=r.ESI,checked_bx=r.EBX,checked_di=r.EDI,checked_es=r.ES;
            // The unreal load leaves the burst for a capability refresh; this harness restarts
            // its relative slice there, so only the loop phase compares the clock.
            r.EIP=0x0026;run_to(0x002a);
            const auto &sd=m.cpu.segd;
            std::vector<u64> actual{r.EAX,r.EBX,r.ECX,r.EDX,r.ESI,r.EDI,r.ESP,r.EIP,r.F.pack(),
                                    r.DS,r.ES,r.FS,r.SS,sd[SEG_DS].base,sd[SEG_ES].base,sd[SEG_FS].base,
                                    sd[SEG_SS].base,sd[SEG_FS].flat?1u:0u,sd[SEG_FS].flat_write?1u:0u,
                                    m.cpu.interrupt_inhibit?1u:0u,timed_master,
                                    checked_si,checked_bx,checked_di,checked_es};
            checks++;
            if(!backend) {
                oracle=actual;
                if(r.EBX!=5 || r.ESI!=7*16 || r.EDI!=0x1234 || r.ES!=0x0380 || r.DS!=0x0300 ||
                   r.EDX!=0x0100 || r.ECX!=0 || r.FS!=0 || sd[SEG_FS].base!=0 || !sd[SEG_FS].flat ||
                   r.EIP!=0x002a) {
                    failures++;printf("FAIL para real seg: CI oracle bx=%llx si=%llx di=%llx es=%x fs=%x flat=%d\n",
                        (unsigned long long)r.EBX,(unsigned long long)r.ESI,(unsigned long long)r.EDI,
                        r.ES,r.FS,sd[SEG_FS].flat?1:0);
                }
            } else if(actual!=oracle) {
                failures++;
                printf("FAIL para real seg: helpers=%s",helpers);
                for(size_t k=0;k<actual.size();k++)
                    if(actual[k]!=oracle[k])printf(" [%zu para=%llx CI=%llx]",k,
                        (unsigned long long)actual[k],(unsigned long long)oracle[k]);
                printf("\n");
            }
            if(backend==2) {
                checks++;
                const u64 entries=m.cpu.native_debug().para_entries-before.para_entries;
                if(!entries || (helpers[0]=='0' && entries<5*16)) {
                    failures++;printf("FAIL para real seg: helpers=%s para entries=%llu, too few\n",helpers,
                                      (unsigned long long)entries);
                }
            }
        }
    }
    unsetenv("PC_CI_PARA");unsetenv("PC_CI_PARA_HELPER");
#else
    ++skipped;
#endif
}

// A repaired host fault inside a CI instruction must not clear that instruction's decode state.
// A cleared string_op dropped a REP's iteration cycles from the master clock (a CI REP MOVS
// whose destination alias was mapped on demand ran 3102 iterations for 18 cycles).
static void run_ci_fault_resume_state_contract() {
#if defined(EMUSYNE_X64_PARA)
    simd_core_bench<v80686_p3> m;
    unsigned bad=0;
    checks++;
    X86::x86_region_test_access<v80686_p3>::ci_fault_resume_keeps_decode(m.cpu,bad);
    if(bad) {
        failures++;printf("FAIL ci fault resume state: %u decode fields lost\n",bad);
    }
#else
    ++skipped;
#endif
}

// Real-mode INT n / IRET / far CALL / RETF / far JMP run natively in para (no helper cells):
// the CS load is the selector and its base, the successor dispatch is linear, compared with CI.
static void run_para_real_far_contract() {
#if defined(EMUSYNE_X64_PARA)
    const u8 code[]{
        0xb9,0x10,0x00,            // 0000 mov cx,16
        0xcd,0x21,                 // 0003 int 21h          (loop head)
        0x9a,0x00,0x00,0x20,0x00,  // 0005 call 0020:0000
        0xea,0x10,0x00,0x10,0x00,  // 000a jmp 0010:0010
        0x90,                      // 000f
        0x49,                      // 0010 dec cx
        0x75,0xf0,                 // 0011 jnz 0003h
        0xeb,0xfe};                // 0013 jmp $
    const u8 far_proc[]{0x47,0xcb};     // 0020:0000 inc di; retf
    const u8 handler[]{0x46,0x9c,0x58,0xcf}; // 0030:0000 inc si; pushf; pop ax; iret
    for(const char *helpers:{"1","0"}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;backend+=2) {
            x86_test::execution.native=backend!=0;
            x86_test::execution.hot_threshold=1u;
            x86_test::execution.asynchronous=false;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            setenv("PC_CI_PARA_HELPER",helpers,1); // 0: a non-native cell rejects its whole block
            simd_core_bench<v80686_p3> m;
            x86_test::execution.native=false;
            x86_test::execution.hot_threshold=256;
            x86_test::execution.asynchronous=true;
            m.prime(code,sizeof code); // code lands at linear 100h = CS 0010h:0000h
            m.use_supervisor_windows(); // real mode is CPL0: raw windows need the projections
            memcpy(m.mem+0x200,far_proc,sizeof far_proc);
            memcpy(m.mem+0x300,handler,sizeof handler);
            const u8 ivt21[]{0x00,0x00,0x30,0x00}; // 0030:0000
            memcpy(m.mem+0x21*4,ivt21,sizeof ivt21);
            m.cpu.set_native_enabled(backend!=0);
            auto &r=m.cpu.regs;
            r.CR0=0x10;                // real mode, paging off
            r.IDTR.base=0;r.IDTR.limit=0x3ff;
            for(auto &seg:m.cpu.segd)seg={};
            r.CS=0x0010;m.cpu.segd[SEG_CS].base=0x100;
            r.DS=r.ES=0x0300;m.cpu.segd[SEG_DS].base=m.cpu.segd[SEG_ES].base=0x3000;
            r.SS=0x0100;m.cpu.segd[SEG_SS].base=0x1000;
            for(u32 s=0;s<6;s++){m.cpu.segd[s].limit=0xFFFF;m.cpu.segd[s].valid=m.cpu.segd[s].wr=true;}
            r.EIP=0;r.ESP=0x800;r.EAX=r.EBX=r.ECX=r.EDX=r.ESI=r.EDI=0;r.F.unpack(0x0202);m.cpu.cycles=0;
            m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=0;
            for(u32 slice=0;slice<100000 && !(r.CS==0x10 && r.EIP==0x0013);++slice) {
                const i64 deadline=static_cast<i64>(master+50);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&deadline,master+50,10000);
                m.cpu.end_virtual_block();
            }
            std::vector<u64> actual{r.EAX,r.ECX,r.ESI,r.EDI,r.ESP,r.EIP,r.CS,m.cpu.segd[SEG_CS].base,
                                    r.F.pack(),master};
            for(u32 n=0;n<8;n++)actual.push_back(m.mem[0x1000+0x7f8+n]);
            // Checked pass: every owner becomes checked-memory (as a DOS data write on a code
            // page makes it), so the frames of INT/CALL and the IRET/RETF pops take the
            // real-mode checked path. Architectural state only: recompilation moves the clock.
            if(backend==2 && !X86::x86_region_test_access<v80686_p3>::promote_all_checked(m.cpu)) {
                failures++;printf("FAIL para real far: helpers=%s nothing to promote\n",helpers);
            }
            r.CS=0x0010;m.cpu.segd[SEG_CS].base=0x100;r.EIP=0;r.ESP=0x800;r.ESI=r.EDI=0;
            for(u32 slice=0;slice<100000 && !(r.CS==0x10 && r.EIP==0x0013);++slice) {
                const i64 deadline=static_cast<i64>(master+50);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&deadline,master+50,10000);
                m.cpu.end_virtual_block();
            }
            for(const u64 v:{u64{r.EAX},u64{r.ECX},u64{r.ESI},u64{r.EDI},u64{r.ESP},u64{r.EIP},u64{r.CS},
                             u64{r.F.pack()}})actual.push_back(v);
            for(u32 n=0;n<8;n++)actual.push_back(m.mem[0x1000+0x7f8+n]);
            checks++;
            if(!backend) {
                oracle=actual;
                if(r.ESI!=16 || r.EDI!=16 || r.ECX!=0 || r.ESP!=0x800 || r.EIP!=0x0013 || r.CS!=0x10 ||
                   !r.F.IF || (r.EAX&0x0200)) {
                    failures++;printf("FAIL para real far: CI oracle si=%llx di=%llx cx=%llx sp=%llx cs:ip=%x:%llx ax=%llx\n",
                        (unsigned long long)r.ESI,(unsigned long long)r.EDI,(unsigned long long)r.ECX,
                        (unsigned long long)r.ESP,r.CS,(unsigned long long)r.EIP,(unsigned long long)r.EAX);
                }
            } else if(actual!=oracle) {
                failures++;
                printf("FAIL para real far: helpers=%s",helpers);
                for(size_t k=0;k<actual.size();k++)
                    if(actual[k]!=oracle[k])printf(" [%zu para=%llx CI=%llx]",k,
                        (unsigned long long)actual[k],(unsigned long long)oracle[k]);
                printf("\n");
            }
            if(backend==2) {
                checks++;
                const u64 entries=m.cpu.native_debug().para_entries-before.para_entries;
                if(!entries || (helpers[0]=='0' && entries<5*16)) {
                    failures++;printf("FAIL para real far: helpers=%s para entries=%llu, too few\n",helpers,(unsigned long long)entries);
                }
            }
        }
    }
    unsetenv("PC_CI_PARA");unsetenv("PC_CI_PARA_HELPER");
#else
    ++skipped;
#endif
}

// Differential production dispatch: direct integer bodies and the owners para refuses
// share flags/GPRs, scheduler slices and invalidation through the same aperture.
static void run_para_device_bank_contract(u8 mode=1) {
#if defined(EMUSYNE_X64_PARA)
    using CPU=core<v80686_p3>;
    struct context {CPU *cpu;i64 *deadline;bool shorten;std::vector<u64> seen;u32 calls;};
    for(bool shorten:{false,true})for(bool df:{false,true}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            simd_core_bench<v80686_p3> m;
            const u8 code[]={0x43,0xd9,0xe8,0xf3,0x0f,0x58,0xc1,0x0f,0xff,0x5a,
                             0xde,0xc1,0x0f,0x58,0xc7,0xeb,0,0xeb,0xfe};
            m.prime(code,sizeof(code));m.cpu.set_x87_mode(backend==2 && mode==1?X87::core::DIRECT_HARDWARE:mode);
            m.cpu.set_native_enabled(backend!=0);
            i64 deadline=128;context ctx{&m.cpu,&deadline,shorten,{},0};
            m.cpu.set_native_hypercall_planner(+[](u8 fn,native_hypercall_plan &p) {
                p={};p.host_service=true;return fn==0x5a;
            });
            m.cpu.hyper_ctx=&ctx;
            m.cpu.hypercall=+[](void *opaque,u8 fn) {
                auto &c=*static_cast<context *>(opaque);auto &cpu=*c.cpu;auto &r=cpu.regs;
                ++c.calls;c.seen={fn,r.EIP,r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.F.pack()};
                for(unsigned n=0;n<8;++n)for(auto v:cpu.xmm[n].lane)c.seen.push_back(v);
                const auto fp=cpu.fpu.raw_physical(cpu.fpu.top);
                c.seen.push_back(fp.low);c.seen.push_back(fp.high);
                r.EAX=0x12345678;r.ECX=0x87654321;r.EDX=0xdeadbeef;r.EBX+=17;
                r.ESP+=16;r.EBP^=0x80000000;r.ESI+=19;r.EDI+=23;
                r.F.unpack(r.F.pack()^0x401);
                cpu.fpu.set(0,X87::core::xv(X87::core::from_dbl(3.5)));
                for(unsigned n=0;n<8;++n)for(unsigned lane=0;lane<4;++lane)
                    cpu.xmm[n].lane[lane]=0x3f800000+n*0x10000+lane*0x8000;
                cpu.mxcsr=0x3f80;
                if(c.shorten) {*c.deadline=48;cpu.refresh_scheduler_deadline();}
                // A real Win64 call is free to destroy its volatile SIMD bank.
                asm volatile("pxor %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; pxor %%xmm2,%%xmm2;"
                             "pxor %%xmm3,%%xmm3; pxor %%xmm4,%%xmm4; pxor %%xmm5,%%xmm5"
                             :::"xmm0","xmm1","xmm2","xmm3","xmm4","xmm5");
                return true;
            };
            const auto reset=[&] {
                auto &r=m.cpu.regs;r.EIP=0x100;r.EAX=1;r.ECX=2;r.EDX=3;r.EBX=4;
                r.ESP=0x2000;r.EBP=6;r.ESI=7;r.EDI=8;r.F.unpack(0x8d7|(df?0x400:0));
                r.CR4|=(1u<<9)|(1u<<10);m.cpu.mxcsr=0x1f80;
                auto &f=m.cpu.fpu;f.init();f.set(0,X87::core::xv(X87::core::from_dbl(2.0)));
                for(unsigned n=0;n<8;++n)for(auto &lane:m.cpu.xmm[n].lane)lane=0x3f800000+n*0x10000;
                auto *h=reinterpret_cast<native_hypercall_header *>(m.cpu.hypercall_acceleration.bytes.data());
                h->registered=true;h->image_base=0x100;h->image_size=0x100;
                deadline=128;ctx.calls=0;ctx.seen.clear();m.cpu.cycles=0;m.cpu.native_mask_refresh();
            };
            const auto execute=[&] {
                u64 master=0;
                while(master<static_cast<u64>(deadline)) {
                    const auto prev=master;m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
                    if(master==prev)break;
                }
                return master;
            };
            for(unsigned warm=0;warm<3;++warm) {reset();execute();}
            if (mode == X87::core::DIRECT_HARDWARE && backend == 2) {
                // Reuse warm native state across representations, with the legacy switch off.
                for (u8 selected : {u8(1), u8(3), u8(2), u8(3)}) {
                    const auto previous = m.cpu.native_debug();
                    m.cpu.set_x87_mode(selected);
                    // This callback consumes the 80-bit image; test mode 2 conversion only.
                    if (selected == 2) continue;
                    reset();execute();
                    ++checks;
                    const auto after = m.cpu.native_debug();
                    if (after.compiles <= previous.compiles ||
                        (selected == 3 && after.compiles - previous.compiles !=
                         after.para_compiles - previous.para_compiles)) {
                        ++failures;printf("FAIL direct hardware live mode=%u did not recompile\n", selected);
                    }
                }
            }
            reset();const auto before=m.cpu.native_debug();const auto master=execute();
            const auto &r=m.cpu.regs;const auto &f=m.cpu.fpu;
            std::vector<u64> actual=ctx.seen;
            for(u64 v:{u64(ctx.calls),u64(r.EAX),u64(r.ECX),u64(r.EDX),u64(r.EBX),u64(r.ESP),
                       u64(r.EBP),u64(r.ESI),u64(r.EDI),u64(r.EIP),u64(r.F.pack()),master,m.cpu.cycles,
                       u64(m.cpu.mxcsr),u64(f.top),u64(f.sw)})actual.push_back(v);
            for(unsigned n=0;n<8;++n) {
                for(auto lane:m.cpu.xmm[n].lane)actual.push_back(lane);
                if(f.tag[n]!=X87::TAG_empty) {
                    const auto value=f.raw_physical(n);actual.push_back(value.low);actual.push_back(value.high);
                }
                actual.push_back(f.tag[n]);
            }
            if(!backend)oracle=actual;
            else {
                ++checks;if(actual!=oracle) {
                    ++failures;printf("FAIL device bank backend=%u shorten=%u df=%u\n",backend,shorten,df);
                    for(unsigned n=0;n<std::min(actual.size(),oracle.size());++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[n],(unsigned long long)actual[n]);
                }
            }
            if(backend==2) {
                ++checks;const auto after=m.cpu.native_debug();
                if(after.para_entries==before.para_entries ||
                   (mode != X87::core::DIRECT_HARDWARE && after.compiles!=after.para_compiles)) {
                    ++failures;printf("FAIL device bank native coverage para=%llu all=%llu\n",
                        (unsigned long long)after.para_compiles,(unsigned long long)after.compiles);
                }
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_string_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    const bool comparing=std::getenv("PC_PARA_TEST_COMPARE")!=nullptr;
    const bool large_count=std::getenv("PC_PARA_TEST_LARGE_COUNT")!=nullptr;
    const std::vector<unsigned> counts=large_count?std::vector<unsigned>{0x80000001u,0xffffffffu}:
        std::vector<unsigned>{0u,1u,3u,8u,65u};
    const std::vector<unsigned> operations=comparing ?
        std::vector<unsigned>{0xa6u,0xa7u,0xaeu,0xafu} :
        std::vector<unsigned>{0xa4u,0xa5u,0xaau,0xabu,0xacu,0xadu};
    for(unsigned op:operations)for(bool word:{false,true}) {
        if(word && !(op&1))continue;
        for(unsigned repeat:{0u,0xf2u,0xf3u})for(bool backward:{false,true})
        for(unsigned count:counts)for(unsigned budget:{1u,3u,8u,19u,128u})
        for(unsigned pattern=0;pattern<(comparing?3u:1u);++pattern) {
            std::vector<std::vector<u64>> oracle;
            for(unsigned backend=0;backend<3;++backend) {
                x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
                x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
                x86_test::execution.tiered_compilation=false;
                p2_mmx_bench m;
                std::vector<u8> code{0x8d,0x5b,1}; // nonzero static prefix; preserve incoming flags
                if(repeat)code.push_back(repeat);
                if(word)code.push_back(0x66);
                code.push_back(op);
                code.insert(code.end(),{0x8d,0x6d,1,0xe9,0,0,0,0}); // must continue in the same block
                code.insert(code.end(),{0xd1,0xc2,0xeb,0}); // consume through a CI seam
                code.insert(code.end(),{0x11,0xc0,0xeb,0,0xeb,0xfe}); // return to native, consume CF
                m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
                const auto reset=[&] {
                    for(unsigned n=0;n<0x3000;++n)m.mem[0x2000+n]=u8(n*17+31);
                    auto &r=m.cpu.regs;r.EIP=0x100;r.EAX=0xa15ac37e;r.ECX=count;r.EDX=0x813579bd;
                    r.EBX=11;r.ESP=0x7000;r.EBP=17;r.ESI=0x3001;r.EDI=0x4003;
                    r.F.unpack((comparing && !pattern?0x893:0x8d7)|(backward?0x400:0));
                    if(comparing) {
                        const unsigned width=!(op&1)?1:word?2:4;
                        const bool cmps=(op&0xfe)==0xa6;
                        for(unsigned i=0;i<66;++i) {
                            const i32 delta=(backward?-1:1)*i32(i*width);
                            const u32 lhs=cmps?0x8234567e:r.EAX;
                            // Continue indefinitely, stop after four elements,
                            // or stop on the first; exercise both REP conditions.
                            // Large ECX exercises upper-half pin handling without
                            // walking beyond the fixture before reaching the CI seam.
                            const bool stop=(large_count && i==65) ||
                                (pattern==1 && i==3) || (pattern==2 && i==0);
                            const bool equal=repeat==0xf2?stop:!stop;
                            const u32 rhs=equal?lhs:lhs^1;
                            if(cmps)std::memcpy(m.mem+r.ESI+delta,&lhs,width);
                            std::memcpy(m.mem+r.EDI+delta,&rhs,width);
                        }
                    }
                    m.cpu.cycles=0;m.cpu.native_mask_refresh();
                };
                // Decode/compile before comparing exact scheduler boundaries.
                for(unsigned warm=0;warm<2;++warm) {
                    reset();u64 master=0;const i64 deadline=256;
                    while(master<256) {
                        auto before=master;m.cpu.begin_virtual_block();
                        m.cpu.run_virtual_block(&master,&deadline,256,10000);m.cpu.end_virtual_block();
                        if(master==before)break;
                    }
                }
                reset();u64 master=0;
                for(unsigned slice=1;slice<=3;++slice) {
                    const i64 deadline=budget*slice;
                    while(master<static_cast<u64>(deadline)) {
                        const auto before=master;m.cpu.begin_virtual_block();
                        m.cpu.run_virtual_block(&master,&deadline,256,10000);m.cpu.end_virtual_block();
                        if(master==before)break;
                    }
                    const auto &r=m.cpu.regs;
                    std::vector<u64> sample{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                        r.EIP,r.F.pack(),master,m.cpu.cycles};
                    for(unsigned at=0x2e00;at<0x4200;at+=8) {
                        u64 value;std::memcpy(&value,m.mem+at,8);sample.push_back(value);
                    }
                    if(!backend)oracle.push_back(sample);
                    else {
                        ++checks;
                        if(sample!=oracle[slice-1]) {
                            ++failures;printf("FAIL native string op=%02x word=%u rep=%02x df=%u count=%u budget=%u backend=%u slice=%u pattern=%u\n",
                                op,word,repeat,backward,count,budget,backend,slice,pattern);
                            for(unsigned i=0;i<sample.size();++i)if(sample[i]!=oracle[slice-1][i])
                                printf(" field=%u expected=%llx actual=%llx\n",i,(unsigned long long)oracle[slice-1][i],(unsigned long long)sample[i]);
                            goto string_done;
                        }
                    }
                }
                if(backend==2) {
                    ++checks;const auto d=m.cpu.native_debug();
                    if(d.para_compiles<3 || !d.para_entries || d.compiles!=d.para_compiles) {
                        ++failures;printf("FAIL native string coverage op=%02x word=%u rep=%02x native=%llu total=%llu entries=%llu\n",
                            op,word,repeat,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles,(unsigned long long)d.para_entries);
                        goto string_done;
                    }
                }
            }
        }
    }
string_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// A first-use #NM must not permanently keep an ordinary FP owner off para.
static void run_para_lazy_fpu_contract() {
#if defined(EMUSYNE_X64_PARA)
    using CPU=core<v80686_p3>;
#if defined(X86_TEST_WHP)
    constexpr unsigned guard_modes=2;
#else
    constexpr unsigned guard_modes=1;
#endif
    for(unsigned guard=0;guard<guard_modes;++guard)
    for(unsigned operation=0;operation<4;++operation) {
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
        x86_test::execution.tiered_compilation=false;
        simd_core_bench<v80686_p3> m;
        const std::vector<std::vector<u8>> instructions{
            {0xd9,0xe8}, {0x0f,0x6e,0xc0}, {0x0f,0x2d,0x06}, {0xf3,0x0f,0x2a,0xc0}};
        auto program=instructions[operation];
        program.insert(program.end(),{0x43,0xeb,0,0xeb,0xfe});
        m.prime(program.data(),program.size());m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        m.mem[0x80]=0xeb;m.mem[0x81]=0x7e; // native aperture edge into the guarded owner
        m.cpu.fpu.init();m.cpu.set_native_enabled(true);
#if defined(X86_TEST_WHP)
        if(guard) {
            ++checks;
            if(!whp::set_fpu_guard_page(m.fpu_guard) || !m.cpu.configure_fpu_guard(m.fpu_guard,&whp::protect_fpu_guard)) {
                ++failures;printf("FAIL lazy FPU guard page install op=%u\n",operation);goto lazy_fpu_done;
            }
        }
#endif
        auto &r=m.cpu.regs;r.CR4|=(1u<<9)|(1u<<10);m.cpu.mxcsr=0x1f80;
        r.EAX=9;r.EBX=21;r.ESI=0x3000;r.F.unpack(0x8d7);
        const float values[]{2.0f,-3.0f};std::memcpy(m.mem+0x3000,values,sizeof values);
        const u64 cs=0x00cffa000000ffffull;
        std::memcpy(m.mem+0x8018,&cs,8);r.GDTR.base=0x8000;r.GDTR.limit=0x3f;
        const u64 gate=0x0000ee00001b0800ull; // ring-3 #NM -> 0x800, no error code
        std::memcpy(m.mem+0x9000+7*8,&gate,8);r.IDTR.base=0x9000;r.IDTR.limit=0x7ff;
        const u8 handler[]{0xbd,7,0,0,0,0xeb,0xfe};std::memcpy(m.mem+0x800,handler,sizeof handler);
        r.CR0|=8;m.cpu.native_mask_refresh();
        const auto before=m.cpu.native_debug();
        void *owner=x86_region_test_access<v80686_p3>::prepare_para_owner(m.cpu);
        void *artifact=x86_region_test_access<v80686_p3>::para_owner_artifact(owner);
        ++checks;
        if(!artifact || m.cpu.native_debug().para_compiles!=before.para_compiles+1) {
            ++failures;printf("FAIL lazy FPU first-use direct admission op=%u para=%llu total=%llu\n",
                operation,(unsigned long long)m.cpu.native_debug().para_compiles,
                (unsigned long long)m.cpu.native_debug().compiles);break;
        }
        const auto execute=[&] {
            u64 master=0;const i64 deadline=128;m.cpu.cycles=0;
            unsigned faults_seen=0;
            while(master<128) {
                const int reason=X86_FAULT_SETJMP(m.cpu.fault_context());
                if(reason==3) { // real TS: para's #NM gives the cell to the CI, which raises the guest's
                    master+=m.cpu.settle_virtual_block_escape(0,false); // as the Xbox run loop has it
                    x86_region_test_access<v80686_p3>::finish_host_mmu_bail(m.cpu);
                    if(!m.cpu.has_native_code_write_ci_resume())m.cpu.end_virtual_block();
                    continue;
                }
                if(reason) {
                    if(reason!=1 || ++faults_seen>4)return 99u;
                    const u32 elapsed=m.cpu.finish_fault_step();
                    master+=m.cpu.settle_virtual_block_escape(elapsed,true);
                    m.cpu.end_virtual_block();continue;
                }
                m.cpu.run(&master,&deadline,128);
            }
            return faults_seen;
        };
        for(unsigned phase=0;phase<3;++phase) {
            r.EIP=0x80;r.ESP=0x2000;r.EBP=0;r.EBX=21;r.F.unpack(0x8d7);
            if(phase==1)r.CR0&=~8u;else r.CR0|=8u;
            m.cpu.native_mask_refresh();
            const auto entry_count=m.cpu.native_debug().para_entries;
#if defined(X86_TEST_WHP)
            const auto phase_guard=whp::get_fpu_guard_stats();
#endif
            const unsigned fault_count=execute();
#if defined(X86_TEST_WHP)
            if(guard && phase) {
                const auto now=whp::get_fpu_guard_stats();
                const u64 hits=now.hits-phase_guard.hits,late_opens=now.late_opens-phase_guard.late_opens;
                ++checks;
                if(hits!=(phase==2?1u:0u) || late_opens!=(phase==1?1u:0u)) {
                    ++failures;printf("FAIL lazy FPU guard op=%u phase=%u hits=%llu late-opens=%llu\n",operation,phase,
                        (unsigned long long)hits,(unsigned long long)late_opens);
                }
            }
#endif
            bool ok=x86_region_test_access<v80686_p3>::para_owner_artifact(owner)==artifact &&
                fault_count==(phase==1?0u:1u);
            if(phase!=1) {
                u32 saved_pc{},saved_flags{};
                std::memcpy(&saved_pc,m.mem+r.ESP,4);std::memcpy(&saved_flags,m.mem+r.ESP+8,4);
                ok &= r.EBP==7 && r.EBX==21 && saved_pc==0x100 && (saved_flags&0x8d5)==(0x8d7&0x8d5);
            } else {
                ok &= r.EBX==22 && r.EBP==0 && m.cpu.native_debug().para_entries>entry_count;
                if(operation==0)ok &= m.cpu.fpu.top==7 && X87::core::to_dbl(m.cpu.fpu.raw_physical(7))==1.0;
                if(operation==1)ok &= m.cpu.fpu.mmx_peek(0)==9;
                if(operation==2)ok &= m.cpu.fpu.mmx_peek(0)==0xfffffffd00000002ull;
                if(operation==3)ok &= m.cpu.xmm[0].lane[0]==0x41100000;
            }
            ++checks;
            if(!ok) {++failures;printf("FAIL lazy FPU execution op=%u phase=%u guard=%u eip=%x esp=%x ebp=%x ebx=%x\n",
                operation,phase,guard,r.EIP,r.ESP,r.EBP,r.EBX);goto lazy_fpu_done;}
        }
#if defined(X86_TEST_WHP)
        if(guard) {m.cpu.configure_fpu_guard(nullptr,nullptr);whp::set_fpu_guard_page(nullptr);}
#endif
    }
lazy_fpu_done:
#if defined(X86_TEST_WHP)
    whp::set_fpu_guard_page(nullptr);
#endif
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_host_simd_contract(bool edge_values=false, u8 mode=1) {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    struct operation {std::vector<u8> code;unsigned opcode;};
    std::vector<operation> ops;
    for(unsigned op:{0x10u,0x11u,0x12u,0x13u,0x14u,0x15u,0x16u,0x17u,
                     0x28u,0x29u,0x2au,0x2bu,0x2cu,0x2du,0x2eu,0x2fu,
                     0x50u,0x51u,0x52u,0x53u,0x54u,0x55u,0x56u,0x57u,0x58u,0x59u,
                     0x5cu,0x5du,0x5eu,0x5fu,0xc2u,0xc6u})
        for(bool scalar:{false,true})for(bool memory:{false,true}) {
            if(scalar && !(op==0x10 || op==0x11 || op==0x2a || op==0x2c || op==0x2d ||
                (op>=0x51 && op<=0x53) || op==0x58 || op==0x59 || (op>=0x5c && op<=0x5f) || op==0xc2))continue;
            if((op==0x13 || op==0x17 || op==0x2b) && !memory)continue;
            if(op==0x50 && memory)continue;
            std::vector<u8> code;
            if(scalar)code.push_back(0xf3);
            code.insert(code.end(),{0x0f,u8(op),u8(memory?7:0xc1)});
            if(op==0xc2 || op==0xc6)code.push_back(op==0xc2?2:0x1b);
            ops.push_back({code,op});
        }
    for(const auto &code:std::vector<std::vector<u8>>{
            {0xf3,0x0f,0x2a,0xe4},{0xf3,0x0f,0x2d,0xe7},{0x0f,0x50,0xe6},
            {0x0f,0x6e,0xfc},{0x0f,0x7e,0xfc},{0x0f,0xc5,0xe7,2},
            {0x0f,0xd7,0xe7},{0x0f,0xc4,0xfc,2}})
        ops.push_back({code,code[0]==0xf3?code[2]:code[1]});
    for(unsigned op=0;op<256;++op)if(original_mmx_0f(op) || katmai_mmx_0f(op)) {
        if(op==0x77) {ops.push_back({{0x0f,0x77},op});continue;}
        for(bool memory:{false,true}) {
            if((op==0xc5 || op==0xd7 || op==0xf7 || (op>=0x71 && op<=0x73)) && memory)continue;
            if(op==0xe7 && !memory)continue;
            std::vector<u8> code{0x0f,u8(op),u8(memory?7:(op>=0x71 && op<=0x73)?0xd0:0xc1)};
            if((op>=0x71 && op<=0x73) || op==0x70 || op==0xc4 || op==0xc5)code.push_back(2);
            ops.push_back({code,op});
        }
    }
    // MOVNTQ permits all byte offsets when ordinary alignment checking is off.
    // Preserve the aligned EDI used by the subsequent SIMD handoff owners.
    for(unsigned offset=1;offset<8;++offset)
        ops.push_back({{0x0f,0xe7,0x47,u8(offset)},0xe7});
    for(unsigned data=edge_values?1:0;data<(edge_values?5u:1u);++data)
    for(unsigned rc=0;rc<((data==1 || data==4)?1u:4u);++rc)for(unsigned index=0;index<ops.size();++index) {
        if(const char *selected=std::getenv("PC_PARA_SIMD_DATA");selected && data!=std::strtoul(selected,nullptr,0))continue;
        if(const char *selected=std::getenv("PC_PARA_SIMD_CASE");selected && index!=std::strtoul(selected,nullptr,0))continue;
        if(const char *selected=std::getenv("PC_PARA_SIMD_RC");selected && rc!=std::strtoul(selected,nullptr,0))continue;
        const auto &operation=ops[index];
        if(const char *selected=std::getenv("PC_PARA_SIMD_OPCODE");selected &&
            operation.opcode!=std::strtoul(selected,nullptr,0))continue;
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            simd_core_bench<v80686_p3> m;
            std::vector<u8> code=operation.code;
            const auto jump=[&](u32 destination) {
                const u32 relative=destination-static_cast<u32>(code.size())-5;
                code.push_back(0xe9);for(unsigned n=0;n<4;++n)code.push_back(relative>>(n*8));
            };
            jump(0x40);code.resize(0x40,0x90);
            // An owner on CI consumes the native XMM result, modifies
            // it and writes it to RAM before handing back to direct execution.
            code.insert(code.end(),{0xd1,0xc6,0x0f,0x58,0xf8,0x0f,0x11,0x7f,0x20});
            jump(0x80);code.resize(0x80,0x90);
            code.insert(code.end(),{0x0f,0x10,0x77,0x20,0x0f,0x57,0xee});
            jump(0xc0);code.resize(0xc0,0x90);code.insert(code.end(),{0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_x87_mode(backend==2 && mode==1?X87::core::DIRECT_HARDWARE:mode);
            m.cpu.set_native_enabled(backend!=0);
            const auto reset=[&] {
                auto &r=m.cpu.regs;r.EIP=0x100;r.EAX=3;r.ECX=5;r.EDX=7;r.EBX=11;
                r.ESP=0x2000;r.EBP=17;r.ESI=19;r.EDI=0x3000;r.F.unpack(0x8d7);
                r.CR4|=(1u<<9)|(1u<<10);m.cpu.mxcsr=0x1f80|(rc<<13)|(data==3?0x8000:0);
                auto &f=m.cpu.fpu;f.init();if(data!=4)f.begin_mmx();
                const auto input=[&](unsigned reg,unsigned lane) -> u32 {
                    static constexpr u32 exceptional[]{0x7fc12345,0xff812345,0x7f800000,0x80000000};
                    static constexpr u32 tiny[]{1,0x807fffff,0x00800000,0x3effffff};
                    if(data==1)return exceptional[(reg+lane)&3];
                    if(data==2 || data==3)return tiny[(reg+lane)&3];
                    return 0x3fa00000+reg*0x10000+lane*0x8000;
                };
                for(unsigned reg=0;reg<8;++reg) {
                    if(data==4)f.set(reg,X87::core::xv(X87::core::from_dbl(1.25+reg)));
                    else f.mmx_set(reg,0x0001000200030004ull+reg);
                    for(unsigned lane=0;lane<4;++lane)
                        m.cpu.xmm[reg].lane[lane]=input(reg,lane);
                }
                if(data==4)f.top=3; // MMX names physical slots and resets nonzero TOP.
                if(operation.opcode==0xf7 && data!=4) {
                    static constexpr u64 masks[]{0,~u64{0},0x0080008000800080ull,0x8000800080008000ull};
                    f.mmx_set(0,0x8070605040302010ull);f.mmx_set(1,masks[rc]);
                }
                for(unsigned at=0;at<64;at+=4) {const u32 value=data && data!=4?input(1,at/4):0x3fc00000;std::memcpy(m.mem+0x3000+at,&value,4);}
                m.cpu.cycles=0;m.cpu.native_mask_refresh();
            };
            const auto execute=[&] {
                u64 master=0;const i64 deadline=128;
                while(master<128) {
                    const u64 before=master;m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
                    if(master==before)break;
                }
                return master;
            };
            for(unsigned warm=0;warm<3;++warm) {reset();execute();}
            reset();const u64 master=execute();const auto &r=m.cpu.regs;const auto &f=m.cpu.fpu;
            std::vector<u64> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                r.EIP,r.F.pack(),master,m.cpu.cycles,m.cpu.mxcsr,f.top,f.sw,f.mmx_raw_mask};
            for(unsigned reg=0;reg<8;++reg) {
                for(auto lane:m.cpu.xmm[reg].lane)actual.push_back(lane);
                const auto raw=f.raw_physical(reg);actual.push_back(raw.low);actual.push_back(raw.high);actual.push_back(f.tag[reg]);
            }
            for(unsigned at=0;at<64;at+=8) {u64 value;std::memcpy(&value,m.mem+0x3000+at,8);actual.push_back(value);}
            if(!backend)oracle=actual;
            else {
                ++checks;
                if(actual!=oracle) {
                    ++failures;printf("FAIL host SIMD case=%u opcode=%02x rc=%u data=%u backend=%u\n",index,operation.opcode,rc,data,backend);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[n],(unsigned long long)actual[n]);
                    goto host_simd_done;
                }
                if(backend==2) {
                    ++checks;const auto d=m.cpu.native_debug();
                    if(d.para_compiles<3 || !d.para_entries) {
                        ++failures;printf("FAIL host SIMD direct coverage case=%u opcode=%02x para=%llu total=%llu\n",
                            index,operation.opcode,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
                        goto host_simd_done;
                    }
                }
            }
        }
    }
host_simd_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Every entry of RCP's and RSQRT's tables (at a middle exponent and at another), and the special operands, through the
// x86-64 recompiler alone, against x86_sse_estimates.h: packed and scalar, register and memory operands, under an MXCSR
// the estimates must ignore. A loop runs each operand through the instruction and stores the result.
static void run_para_estimates_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    std::vector<u32> inputs[2]; // RCP's, RSQRT's
    static constexpr u32 rcp_exponents[]{1, 64, 126, 200, 252, 253, 254};
    static constexpr u32 root_exponents[]{2, 64, 126, 200, 252};
    for (u32 i = 0; i < 2048; ++i) {
        const u32 low = (i * 2654435761u) >> 20;
        inputs[0].push_back((127u << 23) | (i << 12) | (low & 0xfffu));
        inputs[0].push_back(((i & 1) ? 0x80000000u : 0u) | (rcp_exponents[i % 7] << 23) | (i << 12) | (low & 0xfffu));
        inputs[1].push_back(((126u | (i >> 10)) << 23) | ((i & 1023u) << 13) | (low & 0x1fffu));
        inputs[1].push_back(((root_exponents[i % 5] | (i >> 10)) << 23) | ((i & 1023u) << 13) | (low & 0x1fffu));
    }
    static constexpr u32 specials[]{0, 0x80000000, 1, 0x807fffff, 0x00400000, 0x80000001, 0x7f800000, 0xff800000,
        0x7fc00000, 0xffc12345, 0x7f812345, 0x00800000, 0x80800000, 0x7f7fffff, 0xff7fffff, 0x7e800000, 0x7f000000,
        0x3f800000, 0xbf800000, 0x40000000, 0xc0800000};
    for (auto &list : inputs) list.insert(list.end(), std::begin(specials), std::end(specials));
    constexpr u32 marker = 0x8000, source = 0x20000, results = 0x100000;
    for (unsigned op : {0x53u, 0x52u})
        for (bool scalar : {false, true})
            for (bool memory : {false, true}) {
                const std::vector<u32> &list = inputs[op == 0x52];
                const u32 vectors = scalar ? static_cast<u32>(list.size()) : static_cast<u32>((list.size() + 3) / 4);
                std::vector<u8> code{0xbe}; for (unsigned n = 0; n < 4; ++n) code.push_back(source >> (8 * n)); // mov esi
                code.push_back(0xbf); for (unsigned n = 0; n < 4; ++n) code.push_back(results >> (8 * n));    // mov edi
                code.push_back(0xb9); for (unsigned n = 0; n < 4; ++n) code.push_back(vectors >> (8 * n));    // mov ecx
                code.push_back(0xbb); for (unsigned n = 0; n < 4; ++n) code.push_back(marker >> (8 * n));     // mov ebx
                const size_t loop = code.size();
                code.insert(code.end(), {0x0f, 0x28, 0x03}); // movaps xmm0,[ebx]
                if (!memory) code.insert(code.end(), {0x0f, 0x28, 0x0e}); // movaps xmm1,[esi]
                if (scalar) code.push_back(0xf3);
                code.insert(code.end(), {0x0f, static_cast<u8>(op), static_cast<u8>(memory ? 0x06 : 0xc1)});
                code.insert(code.end(), {0x0f, 0x29, 0x07, 0x83, 0xc6, 0x10, 0x83, 0xc7, 0x10, 0x49, 0x75}); // store; next
                code.push_back(static_cast<u8>(loop - (code.size() + 1)));
                const u32 halt = 0x100 + static_cast<u32>(code.size());
                code.insert(code.end(), {0xeb, 0xfe});
                x86_test::execution.native = true;
                setenv("PC_CI_PARA", "1", 1);
                x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0;
                x86_test::execution.tiered_compilation = false;
                simd_core_bench<v80686_p3> m;
                m.prime(code.data(), code.size()); m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
                m.cpu.set_native_enabled(true);
                static constexpr u32 marks[4]{0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
                std::memcpy(m.mem + marker, marks, sizeof marks);
                for (u32 v = 0; v < vectors; ++v)
                    for (u32 lane = 0; lane < 4; ++lane) {
                        const u32 at = scalar ? (lane ? 0x3f800000u : list[v]) : (4 * v + lane < list.size() ? list[4 * v + lane] : 0x3f800000u);
                        std::memcpy(m.mem + source + 16 * v + 4 * lane, &at, 4);
                    }
                bool reached = false;
                for (unsigned pass = 0; pass < 2; ++pass) {
                    std::memset(m.mem + results, 0, 16 * vectors);
                    auto &r = m.cpu.regs; r.EIP = 0x100; r.ESP = 0x2000; r.CR4 |= (1u << 9) | (1u << 10);
                    m.cpu.mxcsr = 0xff80; // flush to zero, chop, all masked: none of it may matter
                    m.cpu.fpu.init(); m.cpu.cycles = 0; m.cpu.native_mask_refresh();
                    u64 master = 0; const i64 deadline = 1ll << 24;
                    for (unsigned spin = 0; spin < 100000 && m.cpu.regs.EIP != halt; ++spin) {
                        const u64 before = master; m.cpu.begin_virtual_block();
                        m.cpu.run_virtual_block(&master, &deadline, 1u << 24, 4096); m.cpu.end_virtual_block();
                        if (master == before) break;
                    }
                    reached = m.cpu.regs.EIP == halt;
                }
                ++checks;
                const auto d = m.cpu.native_debug();
                if (!reached || d.para_compiles < 1 || !d.para_entries || m.cpu.mxcsr != 0xff80) {
                    ++failures;
                    printf("FAIL para estimates op=%02x scalar=%u memory=%u: reached=%u para=%llu entries=%llu mxcsr=%x\n", op, scalar,
                           memory, reached, (unsigned long long)d.para_compiles, (unsigned long long)d.para_entries, m.cpu.mxcsr);
                    continue;
                }
                unsigned wrong = 0;
                for (u32 v = 0; v < vectors; ++v)
                    for (u32 lane = 0; lane < 4; ++lane) {
                        u32 got, in; std::memcpy(&got, m.mem + results + 16 * v + 4 * lane, 4);
                        std::memcpy(&in, m.mem + source + 16 * v + 4 * lane, 4);
                        const u32 want = scalar && lane ? marks[lane]
                                       : op == 0x53 ? x86_sse_estimates::rcp(in) : x86_sse_estimates::rsqrt(in);
                        ++checks;
                        if (got != want) {
                            ++failures;
                            if (++wrong <= 4) printf("FAIL para estimates op=%02x scalar=%u memory=%u in=%08x lane=%u got=%08x want=%08x\n",
                                                     op, scalar, memory, in, lane, got, want);
                        }
                    }
            }
    x86_test::execution = {}; unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// Exhaust every byte mask and register alias against an independent byte-store
// oracle. Reuse each immutable compiled owner while varying live hardware state.
static void run_para_maskmovq_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    for(unsigned form=0;form<3;++form)for(bool checked_memory:{false,true})
    for(unsigned source=0;source<8;++source)for(unsigned mask_reg=0;mask_reg<8;++mask_reg) {
        std::vector<u8> code;
        if(form==1)code.push_back(0x67);
        if(form==2)code.push_back(0x64);
        code.insert(code.end(),{0x0f,0xf7,u8(0xc0|(source<<3)|mask_reg),0xeb,0,0xeb,0xfe});
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size());
        m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        if(form==2) {m.cpu.segd[SEG_FS].base=0x1000;m.cpu.segd[SEG_FS].flat=false;m.cpu.segd[SEG_FS].flat_write=false;}
        for(unsigned bits=0;bits<256;++bits) {
            if(checked_memory && bits==1) {
                ++checks;
                if(!X86::x86_region_test_access<v80686_p3>::para_checked_site(m.cpu,true)) {
                    ++failures;printf("FAIL MASKMOVQ checked promotion\n");goto maskmovq_done;
                }
            }
            auto &r=m.cpu.regs;u32 *gprs[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
            for(unsigned n=0;n<8;++n)*gprs[n]=0x8bad0100u+n*0x10203u;
            r.EDI=form==1?0xabcd3003:form==2?0x2003:0x3003;
            std::array<u32,8> before_gpr;for(unsigned n=0;n<8;++n)before_gpr[n]=*gprs[n];
            auto &f=m.cpu.fpu;f.init();
            for(unsigned n=0;n<8;++n)f.mmx_set(n,0x8070605040302010ull+0x0101010101010101ull*n);
            u64 mask=0;for(unsigned n=0;n<8;++n)if(bits&(1u<<n))mask|=u64{0x80}<<(n*8);
            f.mmx_set(mask_reg,mask);
            std::array<u64,8> before_mmx;for(unsigned n=0;n<8;++n)before_mmx[n]=f.mmx_peek(n);
            f.top=bits&7;
            for(unsigned n=0;n<8;++n)for(unsigned lane=0;lane<4;++lane)m.cpu.xmm[n].lane[lane]=0x7fc12340+n*4+lane;
            std::array<u8,16> expected;expected.fill(0x55);
            for(unsigned n=0;n<8;++n)if(bits&(1u<<n))expected[n+3]=before_mmx[source]>>(n*8);
            std::memset(m.mem+0x3000,0x55,16);
            r.EIP=0x100;r.F.unpack(0x8d7);m.cpu.cycles=0;m.cpu.native_mask_refresh();
            const auto before=m.cpu.native_debug();
            u64 master=0;const i64 deadline=64;
            while(master<64) { // a cold owner returns after itself
                const u64 ran=master;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                if(master==ran)break;
            }
            bool ok=master==64 && (r.F.pack()&0xcd5)==0x8d5 && f.top==0 &&
                std::memcmp(m.mem+0x3000,expected.data(),16)==0;
            for(unsigned n=0;n<8;++n) {
                ok &= *gprs[n]==before_gpr[n] && f.mmx_peek(n)==before_mmx[n] && f.tag[n]!=X87::TAG_empty;
                for(unsigned lane=0;lane<4;++lane)ok &= m.cpu.xmm[n].lane[lane]==0x7fc12340+n*4+lane;
            }
            const auto after=m.cpu.native_debug();
            if(bits>1)ok &= after.entries_ci==before.entries_ci && after.para_entries>before.para_entries;
            ++checks;
            if(!ok) {
                ++failures;printf("FAIL MASKMOVQ form=%u checked=%u src=%u mask-reg=%u mask=%02x master=%llu flags=%x top=%u CI=%llu/%llu\n",
                    form,checked_memory,source,mask_reg,bits,(unsigned long long)master,r.F.pack(),f.top,
                    (unsigned long long)before.entries_ci,(unsigned long long)after.entries_ci);
                goto maskmovq_done;
            }
        }
        ++checks;const auto d=m.cpu.native_debug();
        if(d.para_compiles!=d.compiles || !d.para_entries) {
            ++failures;printf("FAIL MASKMOVQ direct owner coverage form=%u checked=%u\n",form,checked_memory);goto maskmovq_done;
        }
    }
maskmovq_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_mmx_emms_top_contract() {
    const auto saved_execution=x86_test::execution;
    for(unsigned mode=0;mode<4;++mode)for(unsigned initial_top=0;initial_top<8;++initial_top)
    for(bool push_first:{false,true})for(unsigned backend=0;backend<3;++backend) {
#if !defined(EMUSYNE_X64_PARA)
        if(backend==2)continue;
#endif
        // The execution configuration selects the native tier: compiled synchronously at the
        // first entry, untiered. Windows para keeps its environment switches.
        x86_test::execution.native=backend!=0;
        x86_test::execution.asynchronous=false;
        x86_test::execution.hot_threshold=0;
        x86_test::execution.tiered_compilation=false;
        setenv("PC_CI_PARA",backend==2?"1":"0",1);
        p2_mmx_bench m;
        x86_test::execution=saved_execution;
        std::vector<u8> code;if(push_first)code={0xd9,0xe8}; // FLD1 in the same artifact
        code.insert(code.end(),{0x0f,0x77,0xdf,0xe0,0xeb,0xfe}); // EMMS; FNSTSW AX
        m.prime(code.data(),code.size());m.cpu.set_x87_mode(backend==2 && mode==1?X87::core::DIRECT_HARDWARE:mode);
        m.cpu.set_native_enabled(backend!=0);
        auto &f=m.cpu.fpu;f.init();f.top=initial_top;
        for(unsigned reg=0;reg<8;++reg)f.set(reg,X87::core::xv(X87::core::from_dbl(reg+2.0)));
        f.tag[(initial_top+7)&7]=X87::TAG_empty;
        std::array<floatx80,8> before{};
        for(unsigned p=0;p<8;++p)before[p]=f.raw_physical(p);
        if(push_first)before[(initial_top+7)&7]=X87::core::from_dbl(1.0);
        m.cpu.native_mask_refresh();
        u64 master=0;const i64 deadline=128;
        while(master<128) {
            const auto previous=master;m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
            if(master==previous)break;
        }
        bool ok=master>=128 && f.top==0 && !(m.cpu.regs.AX&0x3800);
        for(unsigned p=0;p<8;++p) {
            const auto value=f.raw_physical(p);
            ok &= f.tag[p]==X87::TAG_empty && value.low==before[p].low && value.high==before[p].high;
        }
        if(backend)ok &= m.cpu.native_debug().compiles>0 && m.cpu.native_debug().entries_native>0;
        ++checks;if(!ok) {
            ++failures;printf("FAIL EMMS TOP mode=%u initial=%u push=%u backend=%u top=%u AX=%04x master=%llu compiles=%llu native-entries=%llu\n",
                mode,initial_top,push_first,backend,f.top,m.cpu.regs.AX,(unsigned long long)master,
                (unsigned long long)m.cpu.native_debug().compiles,
                (unsigned long long)m.cpu.native_debug().entries_native);
        }
    }
    unsetenv("PC_CI_PARA");
}

static void run_para_stats_contract() {
#if defined(EMUSYNE_X64_PARA)
    std::array<u64,5> oracle{};
    for(unsigned enabled=0;enabled<2;++enabled) {
        setenv("PC_CI_PARA_STATS",enabled?"1":"0",1);
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
        x86_test::execution.tiered_compilation=false;
        p2_mmx_bench m;const u8 code[]{0x40,0xeb,0xfd};
        m.prime(code,sizeof code);m.cpu.set_native_enabled(true);
        m.cpu.regs.EAX=0x7fffffff;
        u64 master=0;const i64 deadline=128;
        while(master<128) {
            const auto before=master;m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
            if(master==before)break;
        }
        const auto &r=m.cpu.regs;
        const std::array<u64,5> actual{r.EAX,r.EIP,r.F.pack(),master,m.cpu.cycles};
        if(!enabled)oracle=actual;
        else {++checks;if(actual!=oracle){++failures;printf("FAIL para optional stats changed execution\n");}}
        const auto d=m.cpu.native_debug();++checks;
        if(!d.para_compiles || master<128 ||
           (enabled?(!d.para_entries || d.para_cells<=d.para_entries):(d.para_entries || d.para_cells))) {
            ++failures;printf("FAIL para optional stats enabled=%u compiles=%llu entries=%llu cells=%llu\n",
                enabled,(unsigned long long)d.para_compiles,(unsigned long long)d.para_entries,(unsigned long long)d.para_cells);
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
    setenv("PC_CI_PARA_STATS","1",1);
#else
    ++skipped;
#endif
}

static void run_para_first_execution_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    for(const i64 deadline:{i64(1),i64(4096)})for(unsigned fallback=0;fallback<2;++fallback) {
        std::array<u64,6> oracle{};
        for(unsigned para=0;para<2;++para) {
            x86_test::execution.native=true;
            setenv("PC_CI_PARA",para?"1":"0",1);
            x86_test::execution.asynchronous=true;
            x86_test::execution.hot_threshold=1000000;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            const u8 direct[]{0x40,0xeb,0xfd}; // INC EAX; local backedge
            const u8 slow[]{0xd1,0xc6,0xeb,0xfc}; // ROL ESI: para refuses it, CI keeps it
            m.prime(fallback?slow:direct,fallback?sizeof slow:sizeof direct);
            m.cpu.regs.EAX=0x7fffffff;m.cpu.regs.ESI=0x12345678;
            m.cpu.regs.F.unpack(0x8d7);
            // A large remaining slice must still return after the first cold
            // owner, just like CI, while executing its para body immediately.
            u64 master=0;
            m.cpu.begin_virtual_block();
            m.cpu.run_virtual_block(&master,&deadline,1,10000);
            m.cpu.end_virtual_block();
            const std::array<u64,6> actual{m.cpu.regs.EAX,m.cpu.regs.ESI,
                m.cpu.regs.EIP,m.cpu.regs.F.pack(),master,m.cpu.cycles};
            if(!para)oracle=actual;
            else {
                ++checks;
                if(actual!=oracle) {
                    ++failures;printf("FAIL para first execution semantics fallback=%u deadline=%lld\n",fallback,(long long)deadline);
                }
                const auto d=m.cpu.native_debug();++checks;
                const bool good=fallback ? d.para_compiles==0 && d.compiles==0 && d.submitted==0 && d.para_entries==0
                    : d.para_compiles==1 && d.compiles==1 && d.submitted==0 && d.para_entries==1;
                if(!good) {
                    ++failures;
                    printf("FAIL para first execution ownership fallback=%u para=%llu total=%llu queued=%llu entries=%llu\n",
                        fallback,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles,
                        (unsigned long long)d.submitted,(unsigned long long)d.para_entries);
                }
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_runtime_flags_contract() {
#if defined(EMUSYNE_X64_PARA)
    for(unsigned fallback=0;fallback<2;++fallback)for(unsigned seed=0;seed<32;++seed) {
        std::array<u64,12> oracle{};
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;
            x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            std::vector<u8> code(0x47,0x90);
            const auto jump=[&](u32 from,u32 to) {
                code[from]=0xe9;const u32 rel=to-from-5;
                memcpy(code.data()+from+1,&rel,4);
            };
            code[0]=0xfd;code[1]=0xf9; // STD; STC: live native flags on entry to CI
            jump(2,0x20);
            if(fallback) {code[0x20]=0x9c;code[0x21]=0x58;} // PUSHFD; POP EAX reads CI's acquired image
            else {code[0x20]=0x0f;code[0x21]=0xa2;} // CPUID crosses a C semantic helper
            jump(0x22,0x40);
            code[0x40]=0x11;code[0x41]=0xfe; // ADC ESI,EDI consumes CI's restored carry
            jump(0x42,0);
            p2_mmx_bench m;m.prime(code.data(),code.size());
            auto &r=m.cpu.regs;
            r.EAX=0;r.EDI=0x12345678;r.ESI=0x7fffffff+seed;r.ESP=0x3000;
            r.F.unpack(2|((seed*0x9b)&0xcd5));
            const i64 deadline=64+seed;
            u64 master=0;
            while(master<static_cast<u64>(deadline)) {
                const auto before=master;
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&deadline,deadline,10000);
                m.cpu.end_virtual_block();
                u64 host_flags{};asm volatile("pushfq; popq %0":"=r"(host_flags));
                ++checks;
                if(master==before || (host_flags&0x400)) {
                    ++failures;printf("FAIL para runtime flags progress/host-DF backend=%u\n",backend);
                    goto para_runtime_flags_done;
                }
            }
            const std::array<u64,12> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                r.EIP,r.F.pack(),master,m.cpu.cycles};
            if(!backend)oracle=actual;
            else {
                ++checks;
                if(actual!=oracle) {
                    ++failures;printf("FAIL para runtime flags fallback=%u seed=%u backend=%u\n",fallback,seed,backend);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,
                            (unsigned long long)oracle[n],(unsigned long long)actual[n]);
                    goto para_runtime_flags_done;
                }
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(d.para_compiles<2 || d.compiles!=d.para_compiles || !d.para_entries) {
                    ++failures;printf("FAIL para runtime flags tier coverage\n");
                }
            }
        }
    }
para_runtime_flags_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_shift_flags_contract() {
#if defined(EMUSYNE_X64_PARA)
    // Exercise the real execution boundary, LAHF, zero-count propagation after
    // TEST, and the remapped guest ESP. On this host CI's shift policy agrees
    // with physical SHL/SHR/SAR, including the undefined flag choices.
    constexpr u32 values[]{0,1,0xffffffff,0x80000000,0x7fffffff,0x12345678,0x80000001};
    constexpr u32 counts[]{0,1,2,15,31,32,33,63,255};
    using sample=std::array<u64,7>;
    for(unsigned sub:{4u,5u,7u})for(unsigned dst:{1u,4u,6u})for(bool logical:{false,true}) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            std::vector<u8> code;
            if(logical)code.insert(code.end(),{0x85,0xd2}); // TEST EDX,EDX
            code.insert(code.end(),{0xf9,0xd3,static_cast<u8>(0xc0|(sub<<3)|dst),0x9f,0xeb,0,0xeb,0xfe});
            p2_mmx_bench m;m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            unsigned index=0;
            for(u32 value:values)for(u32 count:counts)for(unsigned pattern=0;pattern<4;++pattern) {
                auto &r=m.cpu.regs;
                r.EAX=0x12345678;r.ECX=count;r.EDX=value;r.ESP=value;r.ESI=value;r.EIP=0x100;
                r.F.unpack(2|(pattern&1?0xd5:0)|(pattern&2?0x800:0));
                m.cpu.cycles=0;u64 master=0;const i64 deadline=64;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                const sample actual{r.EAX,r.ECX,r.ESP,r.ESI,r.F.pack(),master,m.cpu.cycles};
                if(!backend)oracle.push_back(actual);
                else {
                    ++checks;
                    if(actual!=oracle[index]) {
                        ++failures;printf("FAIL para shift flags sub=%u dst=%u logical=%u backend=%u value=%x count=%u pattern=%u\n",
                            sub,dst,logical,backend,value,count,pattern);
                        for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                            printf(" field=%u expected=%llx actual=%llx\n",n,
                                (unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                        goto para_shift_flags_done;
                    }
                }
                ++index;
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(!d.para_entries || d.para_compiles!=d.compiles) {
                    ++failures;printf("FAIL para shift flags direct coverage\n");
                }
            }
        }
    }
para_shift_flags_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_integer_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    const bool async_test = getenv("PC_PARA_TEST_ASYNC") != nullptr;
    const std::vector<std::vector<u8>> operations{
        {0x89,0xc4}, {0x89,0xe0}, {0x8b,0xe3}, {0x87,0xe7}, {0x94},
        {0xbc,0x78,0x56,0x34,0x12}, {0xc7,0xc4,0xff,0xff,0xff,0xff},
        {0x01,0xdc}, {0x03,0xe0}, {0x11,0xc4}, {0x13,0xc4}, {0x19,0xe0},
        {0x2b,0xe2}, {0x09,0xe0}, {0x21,0xe0}, {0x31,0xe0}, {0x39,0xe0},
        {0x05,0xff,0xff,0xff,0x7f}, {0x15,0xff,0xff,0xff,0xff},
        {0x83,0xdc,0xff}, {0x81,0xe4,0x00,0xff,0xff,0xff}, {0x44}, {0x4c},
        {0xff,0xc4}, {0xff,0xcc}, {0x85,0xe4}, {0xa9,0xff,0xff,0xff,0xff},
        {0xf7,0xc4,0xff,0xff,0xff,0xff}, {0xf7,0xd4}, {0xf7,0xdc},
        {0xf8}, {0xf9}, {0xf5}, {0xfc}, {0xfd}, {0x90}
    };
    using sample=std::array<u64,12>;
    for(unsigned test=0;test<operations.size();++test) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=async_test;
            x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            std::vector<u8> code(0x100,0x90);
            const auto jump=[&](u32 offset,u32 destination) {
                code[offset]=0xe9;
                const u32 rel=destination-offset-5;
                memcpy(code.data()+offset+1,&rel,4);
            };
            std::copy(operations[test].begin(),operations[test].end(),code.begin());
            jump(operations[test].size(),0x40);
            // Para refuses this owner: ROL, partial AH write, ordinary memory read, then ADC.
            const u8 fallback[]{0xd1,0xc6,0xb4,0x5a,0x8b,0x3d,0x00,0x30,0x00,0x00,0x11,0xd0};
            memcpy(code.data()+0x40,fallback,sizeof(fallback));jump(0x40+sizeof(fallback),0x80);
            const u8 direct[]{0x11,0xd4,0x31,0xdb,0x4c,0x49};
            memcpy(code.data()+0x80,direct,sizeof(direct));
            code[0x80+sizeof(direct)]=0x0f;code[0x81+sizeof(direct)]=0x85;
            const u32 branch_rel=0u-static_cast<u32>(0x86+sizeof(direct));
            memcpy(code.data()+0x82+sizeof(direct),&branch_rel,4);
            jump(0x86+sizeof(direct),0);
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            const u32 marker=0x3456abcd;memcpy(m.mem+0x3000,&marker,4);
            u64 master=0;
            const auto run=[&](u64 quantum) {
                const i64 event=static_cast<i64>(master+quantum);
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master,&event,master+quantum,10000);
                m.cpu.end_virtual_block();
            };
            for(unsigned warm=0;warm<32;++warm) {
                    run(128);
                    if(async_test && backend)std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            const auto before=m.cpu.native_debug();
            unsigned index=0;
            for(unsigned seed=0;seed<32;++seed) {
                if(seed==16) {
                    // Replace the selected direct instruction in place. The public P
                    // must validate/recompile this owner before observing the new NOPs.
                    memset(m.mem+0x100,0x90,operations[test].size());
                    m.cpu.code_was_written(0x100,operations[test].size());
                    m.cpu.regs.EIP=0x100;
                    for(unsigned warm=0;warm<32;++warm) {
                    run(128);
                    if(async_test && backend)std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                    m.dispatch.invalidate(0);
                }
                m.cpu.regs.EIP=0x100;
                m.cpu.regs.EAX=seed&1?0xffffffff:0x7fffffff;
                m.cpu.regs.ECX=3;m.cpu.regs.EDX=seed*0x11111111;
                m.cpu.regs.EBX=0x80000001;m.cpu.regs.ESP=0x80000000;
                m.cpu.regs.EBP=0xabcdef01;m.cpu.regs.ESI=0x87654321;m.cpu.regs.EDI=0x10203040;
                m.cpu.regs.F.unpack(2|((seed*0x9b)&0xcd5));
                master=0;m.cpu.cycles=0;
                for(u64 quantum:{1ull,2ull,7ull,31ull,127ull}) {
                    run(quantum);
                    auto &r=m.cpu.regs;
                    sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                                  r.EIP,r.F.pack(),master,m.cpu.cycles};
                    if(!backend)oracle.push_back(actual);
                    else {
                        ++checks;
                        if(actual!=oracle[index]) {
                            ++failures;
                            printf("FAIL para mixed test=%u backend=%u seed=%u quantum=%llu sample=%u\n",
                                test,backend,seed,(unsigned long long)quantum,index);
                            for(unsigned n=0;n<actual.size();++n)
                                if(actual[n]!=oracle[index][n])printf(" field=%u expected=%llx actual=%llx\n",n,
                                    (unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                            goto para_done;
                        }
                    }
                    ++index;
                }
            }
            if(backend==2) {
                const auto after=m.cpu.native_debug();++checks;
                // Para is the only native tier: every compile is para (no MIR fallback).
                if(after.para_entries<=before.para_entries || after.para_compiles<2 ||
                   m.cpu.native_entry_layout_errors()) {
                    ++failures;
                    printf("FAIL para production coverage test=%u entries=%llu compiles=%llu total=%llu\n",test,
                        (unsigned long long)after.para_entries,(unsigned long long)after.para_compiles,
                        (unsigned long long)after.compiles);
                }
            }
        }
    }
para_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}


#if defined(EMUSYNE_X64_PARA)
// The para tests' host fault plumbing: the VM's own faults through the test memory's router when
// resident, else a Windows vectored handler, or POSIX signals. The handlers below see one register
// image (x86 encoding order) either way; true retries the faulting instruction, false leaves the
// fault to whoever handled it before (the host MMU's handler, or the crash reporter).
struct para_test_fault {
    u64 gpr[16]; u64 rip; u64 flags; const void *fxsave; uintptr_t address;
    enum : u8 { access, divide } kind;
};
using para_test_fault_handler = bool (*)(para_test_fault &);
static para_test_fault_handler para_test_fault_current;
#if X86_TEST_EL1
static bool para_test_resident(void *,uint64_t address,el1::cpu_fault_context &c) {
    const bool divide=c.error==c.divide_error;
    if(!para_test_fault_current || (!divide && c.error>=0x10000))return false; // #PF and #DE only
    para_test_fault f{{},c.pc,c.flags,c.fxsave.data(),static_cast<uintptr_t>(address),
        divide?para_test_fault::divide:para_test_fault::access};
    memcpy(f.gpr,c.gpr.data(),sizeof f.gpr);
    return para_test_fault_current(f);
}

static void *para_test_fault_install(para_test_fault_handler handler) {
    para_test_fault_current=handler;el1_test_memory::push_handler(&para_test_resident,nullptr);
    return &para_test_fault_current;
}

static void para_test_fault_remove(void *) {
    el1_test_memory::pop_handler(&para_test_resident);para_test_fault_current=nullptr;
}

static u8 *para_test_window_alloc(size_t bytes) {return el1_test_memory::anonymous(bytes,PROT_READ|PROT_WRITE);}
static void para_test_window_free(u8 *window,size_t) {el1_test_memory::release(window);}

static bool para_test_window_protect(void *at,size_t bytes,bool readwrite) {
    return el1_test_memory::protect(at,bytes,readwrite?PROT_READ|PROT_WRITE:PROT_NONE);
}
#elif defined(_WIN32)
static LONG CALLBACK para_test_vectored(EXCEPTION_POINTERS *exception) {
    auto &e=*exception->ExceptionRecord;auto &c=*exception->ContextRecord;
    if(!para_test_fault_current)return EXCEPTION_CONTINUE_SEARCH;
    para_test_fault f{{c.Rax,c.Rcx,c.Rdx,c.Rbx,c.Rsp,c.Rbp,c.Rsi,c.Rdi,c.R8,c.R9,c.R10,c.R11,c.R12,c.R13,c.R14,c.R15},
        c.Rip,c.EFlags,&c.FltSave,e.NumberParameters>=2?static_cast<uintptr_t>(e.ExceptionInformation[1]):0,
        para_test_fault::access};
    if(e.ExceptionCode==EXCEPTION_INT_DIVIDE_BY_ZERO || e.ExceptionCode==EXCEPTION_INT_OVERFLOW)f.kind=para_test_fault::divide;
    else if(e.ExceptionCode!=EXCEPTION_ACCESS_VIOLATION)return EXCEPTION_CONTINUE_SEARCH;
    return para_test_fault_current(f)?EXCEPTION_CONTINUE_EXECUTION:EXCEPTION_CONTINUE_SEARCH;
}

static void *para_test_fault_install(para_test_fault_handler handler) {
    para_test_fault_current=handler;return AddVectoredExceptionHandler(1,para_test_vectored);
}

static void para_test_fault_remove(void *token) {RemoveVectoredExceptionHandler(token);para_test_fault_current=nullptr;}

static u8 *para_test_window_alloc(size_t bytes) {
    return static_cast<u8*>(VirtualAlloc(nullptr,bytes,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE));
}

static void para_test_window_free(u8 *window,size_t) {VirtualFree(window,0,MEM_RELEASE);}

static bool para_test_window_protect(void *at,size_t bytes,bool readwrite) {
    DWORD previous{};return VirtualProtect(at,bytes,readwrite?PAGE_READWRITE:PAGE_NOACCESS,&previous);
}
#else
static struct sigaction para_test_previous[3];
static constexpr int para_test_signals[3]{SIGSEGV,SIGBUS,SIGFPE};
static void para_test_signal(int sig,siginfo_t *info,void *opaque) {
    auto *uc=static_cast<ucontext_t*>(opaque);const auto &g=uc->uc_mcontext.gregs;
    // #DE (a zero divisor or a quotient overflow) arrives as SIGFPE FPE_INTDIV/FPE_INTOVF.
    const bool divide=sig==SIGFPE && (info->si_code==FPE_INTDIV || info->si_code==FPE_INTOVF);
    if(para_test_fault_current && (sig!=SIGFPE || divide)) {
        para_test_fault f{{u64(g[REG_RAX]),u64(g[REG_RCX]),u64(g[REG_RDX]),u64(g[REG_RBX]),u64(g[REG_RSP]),
            u64(g[REG_RBP]),u64(g[REG_RSI]),u64(g[REG_RDI]),u64(g[REG_R8]),u64(g[REG_R9]),u64(g[REG_R10]),
            u64(g[REG_R11]),u64(g[REG_R12]),u64(g[REG_R13]),u64(g[REG_R14]),u64(g[REG_R15])},
            u64(g[REG_RIP]),u64(g[REG_EFL]),uc->uc_mcontext.fpregs,reinterpret_cast<uintptr_t>(info->si_addr),
            divide?para_test_fault::divide:para_test_fault::access};
        if(para_test_fault_current(f))return;
    }
    const int index=sig==SIGSEGV?0:sig==SIGBUS?1:2;
    const struct sigaction &previous=para_test_previous[index];
    if((previous.sa_flags&SA_SIGINFO) && previous.sa_sigaction) {previous.sa_sigaction(sig,info,opaque);return;}
    if(previous.sa_handler==SIG_IGN)return;
    if(previous.sa_handler && previous.sa_handler!=SIG_DFL) {previous.sa_handler(sig);return;}
    signal(sig,SIG_DFL);raise(sig);
}

static void *para_test_fault_install(para_test_fault_handler handler) {
    para_test_fault_current=handler;
    // SA_NODEFER: a handled #DE leaves through the CI's nonlocal escape, not a return, and must not
    // leave SIGFPE blocked behind it.
    struct sigaction action{};
    action.sa_sigaction=para_test_signal;action.sa_flags=SA_SIGINFO|SA_NODEFER;sigemptyset(&action.sa_mask);
    for(int n=0;n<3;++n)sigaction(para_test_signals[n],&action,&para_test_previous[n]);
    return &para_test_previous;
}

static void para_test_fault_remove(void *) {
    for(int n=0;n<3;++n)sigaction(para_test_signals[n],&para_test_previous[n],nullptr);
    para_test_fault_current=nullptr;
}

static u8 *para_test_window_alloc(size_t bytes) {
    void *window=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    return window==reinterpret_cast<void*>(-1)?nullptr:static_cast<u8*>(window); // mmap's MAP_FAILED
}

static void para_test_window_free(u8 *window,size_t bytes) {munmap(window,bytes);}

static bool para_test_window_protect(void *at,size_t bytes,bool readwrite) {
    return mprotect(at,bytes,readwrite?PROT_READ|PROT_WRITE:PROT_NONE)==0;
}
#endif

struct para_memory_fault_probe {
    p2_mmx_bench *machine{};
    u8 *window{};
    unsigned faults{}, bad{};
    bool fp{}, mmx{}, c1{};
};
static para_memory_fault_probe *para_memory_fault_active;
static bool para_memory_exception(para_test_fault &f) {
    auto *p=para_memory_fault_active;
    const auto address=f.address;
    if(!p || f.kind!=para_test_fault::access ||
       address<reinterpret_cast<uintptr_t>(p->window)+0x3000 ||
       address>=reinterpret_cast<uintptr_t>(p->window)+0x5000)return false;
    const u64 *gpr=f.gpr;
    const u64 flags=f.flags;
    auto &cpu=p->machine->cpu;
    const auto entry_cycles=cpu.cycles;
    if(!X86::x86_region_test_access<X86::v80686_p2>::para_fault_publish(
            cpu,f.rip,gpr,flags,p->bad,f.fxsave))return false;
    if(p->fp) {
        p->bad+=cpu.fpu.top!=7 || X87::core::to_dbl(cpu.fpu.st[7])!=(p->faults?3.5:1.0);
        // The hardware x87 path keeps no FIP/FDP notes: FNINIT's zeros remain.
        p->bad+=cpu.fpu.ins_off!=0 || cpu.fpu.data_off!=0;
        p->bad+=(cpu.fpu.sw&X87::SW_C1)!=0; // FLD1 cleared C1 before either fault
    }
    if(p->mmx) {
        p->bad+=cpu.fpu.top!=(p->faults?0:3);
        p->bad+=cpu.fpu.mmx[0]!=(p->faults?0x123456789abcdef0ull:0xa5a5a5a5a5a5a5a5ull);
        for(unsigned i=0;i<8;++i)p->bad+=cpu.fpu.tag[i]!=(p->faults?X87::TAG_valid:X87::TAG_empty);
        p->bad+=cpu.fpu.ins_off!=0xabc || cpu.fpu.data_off!=0xdef;
    }
    // The first fault is in the block's first C1 := 0 cell, which has not happened; the second
    // follows it.
    if(p->c1)p->bad+=((cpu.fpu.sw&X87::SW_C1)!=0)!=(p->faults==0);
    if(!para_test_window_protect(reinterpret_cast<void*>(address&~uintptr_t{4095}),4096,true))return false;
    cpu.host_mmu_fault_resume_native();++p->faults;
    p->bad+=cpu.cycles!=entry_cycles;
    return true;
}
#endif

static void run_para_memory_contract(bool stack_only=false,bool lock_only=false) {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    std::vector<std::vector<u8>> operations{
        {0x8b,0x07}, {0x89,0x07}, {0x8b,0x24,0x37}, {0x89,0x24,0x37},
        {0x8b,0x44,0x75,0x10}, {0x8b,0x44,0x24,0x10},
        {0xa1,0x00,0x30,0x00,0x00}, {0xa3,0x00,0x30,0x00,0x00},
        {0xc7,0x07,0xff,0xff,0xff,0x7f},
        {0x01,0x07}, {0x03,0x07}, {0x11,0x07}, {0x13,0x07},
        {0x19,0x07}, {0x1b,0x07}, {0x21,0x07}, {0x23,0x07},
        {0x09,0x07}, {0x0b,0x07}, {0x29,0x07}, {0x2b,0x07},
        {0x31,0x07}, {0x33,0x07}, {0x39,0x07}, {0x3b,0x07},
        {0x83,0x17,0xff}, {0x83,0x1f,0xff}, {0x81,0x27,0x00,0xff,0xff,0xff},
        {0x85,0x07}, {0xf7,0x07,0x01,0x00,0x00,0x80},
        {0xf7,0x17}, {0xf7,0x1f}, {0xff,0x07}, {0xff,0x0f},
        {0x67,0x8b,0x00}, {0x64,0x8b,0x07}, {0x8d,0x44,0xb7,0xf0},
        {0x50}, {0x54}, {0x55}, {0x57}, {0x58}, {0x5c}, {0x5d}, {0x5f},
        {0x68,0xff,0xff,0xff,0x7f}, {0x6a,0xff}, {0xff,0x37},
        {0xff,0x74,0x24,0x10}, {0x8f,0xc4}, {0x8f,0x07}, {0x8f,0x04,0x24},
        {0x54,0x58,0x50,0x5c},
        {0x88,0x07}, {0x88,0x27}, {0x88,0x3f}, {0x8a,0x07}, {0x8a,0x27}, {0x8a,0x3f},
        {0xa0,0x00,0x30,0x00,0x00}, {0xa2,0x00,0x30,0x00,0x00}, {0xc6,0x07,0x80},
        {0xb4,0xa5}, {0x88,0xe7}, {0x8a,0xe0}, {0xc6,0xc4,0x80},
        {0x66,0x8b,0x27}, {0x66,0x89,0x27}, {0x66,0xa1,0x00,0x30,0x00,0x00},
        {0x66,0xa3,0x00,0x30,0x00,0x00}, {0x66,0xc7,0x07,0x00,0x80},
        {0x66,0xbc,0x00,0x80}, {0x66,0x89,0xe0}, {0x66,0x8b,0xe0}, {0x66,0xc7,0xc4,0x00,0x80},
        {0x0f,0xb6,0x27}, {0x0f,0xbe,0x27}, {0x0f,0xb7,0x27}, {0x0f,0xbf,0x27},
        {0x0f,0xb6,0xe4}, {0x0f,0xbe,0xe4}, {0x0f,0xb7,0xc4}, {0x0f,0xbf,0xc4},
        {0x66,0x0f,0xbe,0xe4}, {0x66,0x0f,0xb6,0x27}, {0x66,0x8d,0x24,0x37}
    };
    for(u8 op:{u8(0x98),u8(0x99),u8(0x9e),u8(0x9f),u8(0xf8),u8(0xf9),u8(0xf5),u8(0xfc),u8(0xfd)}) {
        operations.push_back({op});operations.push_back({0x66,op});
    }
    operations.push_back({0x21,0xc0,0x9f,0x11,0xca});
    for(u8 r=0;r<8;++r) {
        operations.push_back({0x0f,u8(0xc8+r)});
        for(u8 rm:{u8(7),u8(0xc4)}) {
            operations.push_back({0x86,u8((r<<3)|rm)});
            operations.push_back({0x87,u8((r<<3)|rm)});
            operations.push_back({0x66,0x87,u8((r<<3)|rm)});
        }
    }
    for(u8 sub=4;sub<8;++sub)for(u8 reg=0;reg<8;++reg) {
        for(u8 count:{u8(0),u8(1),u8(2),u8(7),u8(8),u8(16),u8(31),u8(32),u8(33),u8(255)})
            operations.push_back({0xc1,u8(0xc0|(sub<<3)|reg),count});
        operations.push_back({0xd1,u8(0xc0|(sub<<3)|reg)});
        operations.push_back({0xd3,u8(0xc0|(sub<<3)|reg)});
        operations.push_back({0x21,0xc0,0xd3,u8(0xc0|(sub<<3)|reg),0x9f});
    }
    // Exercise every arithmetic family with partial registers, high bytes,
    // carry inputs, page edges, and the pinned ESP replacement.
    for(unsigned kind=0;kind<8;++kind) {
        const u8 op=kind*8;
        for(u8 reg:{u8(0),u8(4),u8(7)}) {
            const u8 mem=(reg<<3)|7,rr=0xc0|(reg<<3)|4;
            operations.push_back({op,mem});operations.push_back({u8(op+2),mem});
            operations.push_back({op,rr});operations.push_back({u8(op+2),rr});
            operations.push_back({0x66,u8(op+1),mem});operations.push_back({0x66,u8(op+3),mem});
            operations.push_back({0x66,u8(op+1),rr});operations.push_back({0x66,u8(op+3),rr});
        }
        operations.push_back({u8(op+4),0x81});operations.push_back({0x66,u8(op+5),0x01,0x80});
        for(u8 operand:{u8(7),u8(0xc4)}) {
            operations.push_back({0x80,u8(operand|(kind<<3)),0x81});
            operations.push_back({0x66,0x81,u8(operand|(kind<<3)),0x01,0x80});
            operations.push_back({0x66,0x83,u8(operand|(kind<<3)),0x81});
        }
    }
    for(u8 operand:{u8(7),u8(0xc4)}) {
        for(u8 sub:{u8(0),u8(2),u8(3)}) {
            std::vector<u8> byte_op{0xf6,u8(operand|(sub<<3))};
            std::vector<u8> word_op{0x66,0xf7,u8(operand|(sub<<3))};
            if(!sub){byte_op.push_back(0x81);word_op.insert(word_op.end(),{0x01,0x80});}
            operations.push_back(byte_op);operations.push_back(word_op);
        }
        for(u8 sub:{u8(0),u8(1)}) {
            operations.push_back({0xfe,u8(operand|(sub<<3))});
            operations.push_back({0x66,0xff,u8(operand|(sub<<3))});
        }
    }
    for(u8 cc=0;cc<16;++cc) {
        operations.push_back({0x0f,u8(0x90+cc),0x07});
        operations.push_back({0x0f,u8(0x90+cc),0xc4});
        for(u8 operand:{u8(0x27),u8(0xe0),u8(0xc4)}) {
            operations.push_back({0x0f,u8(0x40+cc),operand});
            operations.push_back({0x66,0x0f,u8(0x40+cc),operand});
        }
    }
    if(stack_only) {
        operations.clear();
        for(bool word:{false,true}) {
            const auto add=[&](std::vector<u8> bytes) {
                if(word)bytes.insert(bytes.begin(),0x66);
                operations.push_back(std::move(bytes));
            };
            for(u8 r=0;r<8;++r) {add({u8(0x50+r)});add({u8(0x58+r)});add({0x8f,u8(0xc0+r)});}
            add(word?std::vector<u8>{0x68,0x01,0x80}:std::vector<u8>{0x68,0x01,0x00,0x00,0x80});
            add({0x6a,0x81});add({0xff,0x37});add({0xff,0x74,0x24,0x10});
            add({0x8f,0x07});add({0x8f,0x04,0x24});add({0xc9});add({0x60});add({0x61});
            operations.push_back(word?std::vector<u8>{0x66,0x60,0x66,0x61}:std::vector<u8>{0x60,0x61});
            const auto sequence=[&](const std::vector<std::vector<u8>> &instructions) {
                std::vector<u8> bytes;
                for(const auto &instruction:instructions) {
                    if(word)bytes.push_back(0x66);
                    bytes.insert(bytes.end(),instruction.begin(),instruction.end());
                }
                operations.push_back(std::move(bytes));
            };
            std::vector<std::vector<u8>> pushes,pops;
            for(u8 r=0;r<8;++r)pushes.push_back({u8(0x50+r)});
            for(u8 r:{u8(7),u8(6),u8(5),u8(3),u8(2),u8(1),u8(0),u8(4)})pops.push_back({u8(0x58+r)});
            sequence(pushes);sequence(pops);
            sequence({word?std::vector<u8>{0x68,0x00,0x34}:std::vector<u8>{0x68,0x00,0x34,0,0},{0x5c},{0x58}});
            sequence({{0x50},{0x8d,0x6f,0x40},{0x51},{0x5a},{0x5b}});
            sequence({{0x50},{0xff,0x37},{0x5a},{0x5b}});
            sequence({{0x59},{0x8f,0x07},{0x5a}});
        }
    }
    if(lock_only) {
        operations.clear();
        for(unsigned width:{1u,2u,4u}) {
            const auto add=[&](std::vector<u8> bytes) {
                if(width==2)bytes.insert(bytes.begin(),0x66);
                bytes.insert(bytes.begin(),0xf0);
                operations.push_back(std::move(bytes));
            };
            for(unsigned kind=0;kind<7;++kind) {
                for(unsigned reg:{0u,4u,7u})
                    add({u8(kind*8+(width!=1)),u8((reg<<3)|7)});
                std::vector<u8> immediate{u8(width==1?0x80:0x81),u8((kind<<3)|7),0x81};
                for(unsigned n=1;n<width;++n)immediate.push_back(0x80);
                add(immediate);
                if(width!=1)add({0x83,u8((kind<<3)|7),0x81});
            }
            for(unsigned reg:{0u,4u,7u})add({u8(width==1?0x86:0x87),u8((reg<<3)|7)});
            for(unsigned sub:{2u,3u})add({u8(width==1?0xf6:0xf7),u8((sub<<3)|7)});
            for(unsigned sub:{0u,1u})add({u8(width==1?0xfe:0xff),u8((sub<<3)|7)});
        }
    }
    using sample=std::array<u64,19>;
    for(unsigned test=0;test<operations.size();++test) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            auto code=operations[test];
            code.insert(code.end(),{0xe9,0,0,0,0}); // terminate the direct owner
            code.insert(code.end(),{0xd1,0xc2,0xeb,0x00}); // CI ROL, then boundary
            const auto stop=code.size();code.insert(code.end(),{0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            const unsigned segment_mode=getenv("PC_PARA_TEST_SEGMENTS")?
                std::strtoul(getenv("PC_PARA_TEST_SEGMENTS"),nullptr,10):0;
            if(segment_mode) {
                for(unsigned seg:{unsigned(SEG_DS),unsigned(SEG_ES),unsigned(SEG_SS),unsigned(SEG_FS),unsigned(SEG_GS)}) {
                    auto &d=m.cpu.segd[seg];d.base=segment_mode==1?0x1000:0;
                    d.limit=segment_mode==1?0x1ffff:0x1fff;d.db=true;d.wr=true;
                    d.ed=segment_mode==2;d.flat=d.flat_write=false;
                }
                m.cpu.native_mask_refresh();
            }
            unsigned index=0;
            for(unsigned seed=0;seed<32;++seed) {
                if(backend==2 && getenv("PC_PARA_TEST_CHECKED") && seed>=4 && !(seed&1)) {
                    ++checks;
                    if(!X86::x86_region_test_access<X86::v80686_p2>::para_checked_site(m.cpu,seed==4)) {
                        ++failures;printf("FAIL para checked setup op=%u seed=%u\n",test,seed);
                        goto para_memory_done;
                    }
                }
                if(segment_mode==1 && seed==16) {
                    for(unsigned seg:{unsigned(SEG_DS),unsigned(SEG_ES),unsigned(SEG_SS),unsigned(SEG_FS),unsigned(SEG_GS)})
                        m.cpu.segd[seg].base=0x2000;
                    m.cpu.native_mask_refresh();
                }
                const u32 address=seed&1?0x3fff:0x3000;
                const u32 linear=address+(segment_mode==1?(seed<16?0x1000:0x2000):0);
                for(unsigned n=0;n<0x4040;++n)m.mem[0x2fc0+n]=u8(seed*17+n);
                auto &r=m.cpu.regs;
                r.EIP=0x100;r.EAX=seed&2?0xffffffff:0x80000001;r.ECX=seed;
                r.EDX=seed*0x13579bdf;r.EBX=address;r.ESP=address;
                r.EBP=address+(stack_only?0x80:0);r.ESI=0;r.EDI=address;
                r.F.unpack(2|((seed*0x9b)&0xcd5));
                u64 master=0;m.cpu.cycles=0;
                const i64 deadline=128;
                // Cold CI may return after decoding one owner, whereas first-use
                // para can chain immediately. Compare the same scheduler slice,
                // not the backend-dependent number of virtual-block calls.
                while(master<static_cast<u64>(deadline)) {
                    const auto before=master;
                    m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
                    m.cpu.end_virtual_block();
                    if(master==before) {
                        ++checks;++failures;
                        printf("FAIL para memory stalled op=%u backend=%u seed=%u\n",test,backend,seed);
                        goto para_memory_done;
                    }
                }
                u32 words[6];memcpy(words,m.mem+linear-8,24);
                u64 stack_bytes=14695981039346656037ull;
                for(u32 at=linear-32;at<linear+32;++at)stack_bytes=(stack_bytes^m.mem[at])*1099511628211ull;
                sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                              r.EIP,r.F.pack(),master,m.cpu.cycles,words[0],words[1],words[2],words[3],words[4],words[5],stack_bytes};
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {
                    ++failures;printf("FAIL para memory op=%u backend=%u seed=%u\n",test,backend,seed);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,
                            (unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                    goto para_memory_done;
                }}
                ++index;
            }
            if(backend==2) {
                ++checks;const auto d=m.cpu.native_debug();
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles || m.cpu.native_entry_layout_errors()) {
                    ++failures;printf("FAIL para memory coverage op=%u\n",test);
                }
            }
        }
    }
    {
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        p2_mmx_bench m;
        // Two faults in one artifact, each after completed flag/GPR changes.
        const u8 code[]{0x11,0xc2,0x89,0x17,0x43,0x8b,0x87,0x00,0x10,0x00,0x00,
                        0xe9,0,0,0,0,0xeb,0xfe};
        m.prime(code,sizeof(code));
        const u32 value=0xabcdef01;memcpy(m.mem+0x4000,&value,4);
        for(unsigned warm=0;warm<4;++warm) {
            m.cpu.regs.EIP=0x100;m.cpu.regs.EAX=1;m.cpu.regs.EDX=0xffffffff;
            m.cpu.regs.EDI=0x3000;m.cpu.regs.EBX=0x7fffffff;m.cpu.regs.F.unpack(3);
            u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
            m.cpu.end_virtual_block();
        }
        auto *window=para_test_window_alloc(0x10000);
        if(!window) {++failures;goto para_memory_done;}
        memcpy(window+0x4000,&value,4);
        m.cpu.regs.EIP=0x100;m.cpu.cycles=0;
        m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=window;
        m.cpu.regs.EAX=1;m.cpu.regs.EDX=0xffffffff;m.cpu.regs.EDI=0x3000;
        m.cpu.regs.EBX=0x7fffffff;m.cpu.regs.F.unpack(3);
        para_test_window_protect(window+0x3000,8192,false);
        para_memory_fault_probe probe{&m,window};para_memory_fault_active=&probe;
        void *handler=para_test_fault_install(para_memory_exception);
        u64 master=0;const i64 deadline=128;
        m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
        m.cpu.end_virtual_block();
        para_test_fault_remove(handler);para_memory_fault_active=nullptr;
        ++checks;
        if(probe.faults!=2 || probe.bad || m.cpu.regs.EAX!=value ||
           m.cpu.regs.EDX!=1 || m.cpu.regs.EBX!=0x80000000 ||
           *reinterpret_cast<u32*>(window+0x3000)!=1 || !m.cpu.native_debug().para_entries) {
            ++failures;printf("FAIL para demand recovery faults=%u bad=%u ax=%x dx=%x bx=%x\n",
                probe.faults,probe.bad,m.cpu.regs.EAX,m.cpu.regs.EDX,m.cpu.regs.EBX);
        }
        m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=m.mem;
        para_test_window_free(window,0x10000);
    }
para_memory_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}


static void run_para_stack_fault_contract() {
#if defined(EMUSYNE_X64_PARA)
    for(bool word:{false,true})for(u8 op:{u8(0xc9),u8(0x60),u8(0x61)}) {
        std::vector<u64> oracle;
        for(unsigned backend=0;backend<2;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            std::vector<u8> code;if(word)code.push_back(0x66);
            code.insert(code.end(),{op,0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            const auto reset=[&] {
                auto &r=m.cpu.regs;r.EIP=0x100;r.EAX=0x89abcdef;r.ECX=0x76543210;r.EDX=0x81234567;
                r.EBX=0xfedcba98;r.ESI=0x9abcdef0;r.EDI=0x12345678;
                const u32 half=word?8:16;
                r.ESP=op==0x60?0x4000+half:0x4000-half;
                r.EBP=0x4000-(word?1:2);r.F.unpack(0xcd7);
                m.cpu.cycles=0;
                for(u32 n=0x3000;n<0x5000;++n)m.mem[n]=u8(n*29+7);
            };
            const auto run=[&] {
                u64 master=0;const i64 deadline=128;
                while(master<128) {
                    const auto before=master;m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
                    if(before==master)break;
                }
                return master;
            };
            for(unsigned warm=0;warm<3;++warm) {reset();run();}
            reset();u8 *observed=m.mem;void *handler=nullptr;
            para_memory_fault_probe probe{&m};
            if(backend) {
                probe.window=para_test_window_alloc(0x10000);
                if(!probe.window) {++checks;++failures;continue;}
                memcpy(probe.window,m.mem,0x10000);observed=probe.window;
                m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=probe.window;
                para_test_window_protect(probe.window+0x3000,8192,false);
                para_memory_fault_active=&probe;handler=para_test_fault_install(para_memory_exception);
            }
            const u64 master=run();
            if(backend) {para_test_fault_remove(handler);para_memory_fault_active=nullptr;}
            const auto &r=m.cpu.regs;
            std::vector<u64> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                                    r.EIP,r.F.pack(),master,m.cpu.cycles};
            for(u32 n=0x3fe0;n<0x4020;n+=8) {u64 value;memcpy(&value,observed+n,8);actual.push_back(value);}
            if(!backend)oracle=actual;
            else {
                ++checks;
                if(actual!=oracle || probe.faults!=2 || probe.bad || !m.cpu.native_debug().para_entries) {
                    ++failures;printf("FAIL para stack demand op=%02x word=%u faults=%u bad=%u\n",op,word,probe.faults,probe.bad);
                    for(u32 n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[n],(unsigned long long)actual[n]);
                }
                m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=m.mem;
                para_test_window_free(probe.window,0x10000);
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_fp_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    for(const char *precision:{"32","64"}) {
        std::vector<std::vector<u8>> ops{{0xd9,0x07},{0xd9,0xc1},{0xd9,0xc9},
            {0xdd,0xd1},{0xdd,0xd9},{0xd9,0xe0},{0xd9,0xe1},{0xd9,0xfa},
            {0xd9,0xe8},{0xd9,0xee},{0xd9,0xd0},{0xd9,0x2f},{0xd9,0x3f},{0xdd,0x3f},{0xdf,0xe0},
            {0xd9,0x2f,0xd8,0xc1,0xd9,0x7f,4},{0xd8,0x17},{0xd8,0x1f},{0xd8,0xd1},{0xd8,0xd9},
            {0xd8,0xd1,0xdf,0xe0,0x9e},{0xdc,0x17},{0xdc,0x1f},{0xdd,0xe1},{0xdd,0xe9},{0xde,0xd9},{0xda,0xe9}};
        ops.push_back({0xdb,0x07});ops.push_back({0xdf,0x07});ops.push_back({0xdf,0x2f});
        ops.push_back({0xdb,0x07,0xd8,0x47,4,0xdd,0x5f,8});
        ops.push_back({0xdd,0x07});ops.push_back({0xdd,0x17});ops.push_back({0xdd,0x1f});
        ops.push_back({0xd9,0x17});ops.push_back({0xd9,0x1f});
        ops.push_back({0xdd,0x07,0xd8,0x47,8,0xd9,0x5f,12});
        // FNSTSW after a C1 := 0 that para has not yet written to the status word.
        ops.push_back({0xd9,0xc1,0xdf,0xe0});ops.push_back({0xd9,0xe0,0xdf,0xe0});ops.push_back({0xd9,0x07,0xdd,0x7f,8});
        if(precision[0]=='3') {ops.push_back({0xd9,0x17});ops.push_back({0xd9,0x1f});ops.push_back({0xd9,0x07,0xd8,0x0f,0xd9,0x5f,4});}
        else {ops.push_back({0xdd,0x07});ops.push_back({0xdd,0x17});ops.push_back({0xdd,0x1f});ops.push_back({0xd9,0x07,0xd8,0x0f,0xdd,0x5f,8});}
        for(u8 kind:{u8(0),u8(1),u8(4),u8(5),u8(6),u8(7)}) {
            ops.push_back({0xdc,u8(7|(kind<<3))});ops.push_back({0xd8,u8(7|(kind<<3))});ops.push_back({0xd8,u8(0xc1|(kind<<3))});
            ops.push_back({0xdc,u8(0xc1|(kind<<3))});ops.push_back({0xde,u8(0xc1|(kind<<3))});
        }
        for(unsigned test=0;test<ops.size();++test) {
            std::vector<std::vector<u64>> oracle;
            for(unsigned backend=0;backend<3;++backend) {
                x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
                x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
                x86_test::execution.tiered_compilation=false;
                p2_mmx_bench m;std::vector<u8> code{0x11,0xc3};
                code.insert(code.end(),ops[test].begin(),ops[test].end());
                code.insert(code.end(),{0x11,0xca,0xe9,0,0,0,0,0xd1,0xc2,0xeb,0,0xeb,0xfe});
                m.prime(code.data(),code.size());m.cpu.set_x87_native_precision(precision[0]=='3'?X87::core::NATIVE_FP32:X87::core::NATIVE_FP64);
                m.cpu.set_native_enabled(backend!=0);
                const unsigned segment_mode=getenv("PC_PARA_TEST_SEGMENTS")?std::strtoul(getenv("PC_PARA_TEST_SEGMENTS"),nullptr,10):0;
                for(unsigned seed=0;seed<64;++seed) {
                    if(backend==2 && getenv("PC_PARA_TEST_CHECKED") && seed>=4 && !(seed&1)) {
                        ++checks;if(!X86::x86_region_test_access<X86::v80686_p2>::para_checked_site(m.cpu,seed==4,1)) {
                            ++failures;printf("FAIL para fp checked setup\n");goto para_fp_done;
                        }
                    }
                    if(segment_mode)for(auto seg:{SEG_DS,SEG_ES,SEG_SS,SEG_FS,SEG_GS}) {
                        auto &d=m.cpu.segd[seg];d.base=segment_mode==1?(seed<16?0x1000:0x2000):0;
                        d.limit=segment_mode==1?0x1ffff:0x1fff;d.ed=segment_mode==2;
                        d.db=d.wr=true;d.flat=d.flat_write=false;
                    }
                    auto &r=m.cpu.regs;auto &f=m.cpu.fpu;
                    r.EIP=0x100;r.EAX=0x7fffffff;r.EBX=0x80000000;r.ECX=seed;
                    r.EDX=seed*0x12345678;r.ESP=0x2000;r.EBP=0x87654321;r.ESI=0x76543210;
                    r.EDI=seed&1?0x3fff:0x3000;r.F.unpack(2|((seed*0x9b)&0xcd5));
                    f.top=seed&7;f.cw=0x37f|((seed&3)<<10);f.sw=0x220;
                    f.mmx_raw_mask=f.native_wide_mask=0;
                    f.ins_off=0xabc;f.ins_sel=0x1b;f.opcode=0x321;f.data_off=0xdef;f.data_sel=0x23;
                    for(unsigned i=0;i<8;++i) {f.tag[i]=X87::TAG_empty;f.st_f[i]=0;f.st_d[i]=0;}
                    const double values[]{3.25,-2.5,0.0,-0.0,1e-10,1e10,0.75,2.0};
                    for(unsigned i=0;i<4;++i)f.set(i,X87::core::dv(values[(seed+i)&7]));
                    if(seed>=32 && precision[0]=='3') {
                        if(seed&4)f.set(0,X87::core::dv(values[seed&7]+0x1p-28),true);
                        if(seed&8)f.set(1,X87::core::dv(values[(seed+1)&7]-0x1p-29),true);
                        if(seed&16)f.set(3,X87::core::dv(1.0+0x1p-30),true);
                    }
                    if((seed&31)>=24) {
                        const u64 specials[]{0x7ff0000000000000ull,0x7ff8000000000001ull,0x36a0000000000000ull,0xfff0000000000000ull};
                        f.set(0,X87::core::dv(std::bit_cast<double>(specials[seed&3])));
                    }
                    if((seed&31)==29)f.tag[f.top]=X87::TAG_empty;
                    if((seed&31)==30)f.tag[(f.top+7)&7]=X87::TAG_valid;
                    if((seed&31)==31)f.mmx_raw_mask=1u<<f.top;
                    const unsigned integer_bytes=ops[test][1]<0xc0?(ops[test][0]==0xdb && ops[test][1]==7?4:ops[test][0]==0xdf && ops[test][1]==7?2:ops[test][0]==0xdf && ops[test][1]==0x2f?8:0):0;
                    const bool m64=(ops[test][0]==0xdd || ops[test][0]==0xdc) && ops[test][1]<0xc0;
                    const double mem_value=values[(seed+3)&7];
                    const u32 linear=r.EDI+m.cpu.segd[SEG_DS].base;memset(m.mem+0x3000,0xa5,0x4000);
                    if(integer_bytes) {
                        const i64 values[]{INT64_MIN,INT64_MAX,0,-1,0x1000001,0x7fffffff,-0x1000001,0x4000000000000001ll};
                        memcpy(m.mem+linear,&values[seed&7],integer_bytes);
                    }
                    else if(ops[test][0]==0xd9 && ops[test][1]==0x2f) {const u16 cw=0x037f|(((seed+1)&3)<<10);memcpy(m.mem+linear,&cw,2);}
                    else if(m64)memcpy(m.mem+linear,&mem_value,8);
                    else {const float v=mem_value;memcpy(m.mem+linear,&v,4);}
                    if(!integer_bytes && (seed&31)>=24 && ops[test][1]<0xc0 && !((ops[test][0]==0xd9 && (ops[test][1]==0x2f || ops[test][1]==0x3f)) || (ops[test][0]==0xdd && ops[test][1]==0x3f))) {
                        if(m64) {const u64 bits[]{0x7ff0000000000000ull,0x7ff8000000000000ull,1ull,0xfff0000000000000ull};memcpy(m.mem+linear,&bits[seed&3],8);}
                        else {const u32 bits[]{0x7f800000u,0x7fc00000u,1u,0xff800000u};memcpy(m.mem+linear,&bits[seed&3],4);}
                    }
                    m.cpu.native_mask_refresh();u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
                    while(master<static_cast<u64>(deadline)) {
                        const auto before=master;
                        m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
                        if(master==before) {
                            ++checks;++failures;printf("FAIL para fp stalled\n");goto para_fp_done;
                        }
                    }
                    std::vector<u64> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack(),master,m.cpu.cycles,
                        f.cw,f.sw,f.top,f.mmx_raw_mask,f.native_wide_mask,f.ins_off,f.ins_sel,f.opcode,f.data_off,f.data_sel};
                    for(unsigned i=0;i<8;++i) {actual.push_back(f.tag[i]);actual.push_back(f.tag[i]==X87::TAG_empty?0:(f.mmx_raw_mask&(1u<<i))?f.mmx[i]:std::bit_cast<u64>(f.native_bank_get(i)));}
                    for(unsigned i=0;i<4;++i) {u64 memory_value;memcpy(&memory_value,m.mem+linear+i*8,8);actual.push_back(memory_value);}
                    if(!backend)oracle.push_back(actual);
                    else {++checks;if(actual!=oracle[seed]) {
                        ++failures;printf("FAIL para fp precision=%s op=%u backend=%u seed=%u\n",precision,test,backend,seed);
                        for(unsigned i=0;i<actual.size();++i)if(actual[i]!=oracle[seed][i])printf(" field=%u expected=%llx actual=%llx\n",i,(unsigned long long)oracle[seed][i],(unsigned long long)actual[i]);
                        goto para_fp_done;
                    }}
                    if(backend==2 && seed==7) {
                        ++checks;const auto d=m.cpu.native_debug();
                        if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                            ++failures;printf("FAIL para fp direct coverage precision=%s op=%u total=%llu para=%llu\n",precision,test,(unsigned long long)d.compiles,(unsigned long long)d.para_compiles);
                            goto para_fp_done;
                        }
                    }
                }
            }
        }
    }
    {
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        p2_mmx_bench m;
        const u8 code[]{0x43,0xd9,0xe8,0xdc,0x07,0xd9,0x9f,0,0x10,0,0,0xe9,0,0,0,0,0xeb,0xfe};
        m.prime(code,sizeof(code));m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);const double input=2.5;memcpy(m.mem+0x3000,&input,8);
        const auto run=[&] {
            m.cpu.fpu.init();m.cpu.fpu.sw|=X87::SW_C1;m.cpu.regs.EIP=0x100;m.cpu.regs.EDI=0x3000;m.cpu.regs.EBX=0x7fffffff;
            m.cpu.regs.F.unpack(3);m.cpu.native_mask_refresh();u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
            return master;
        };
        u64 expected=0;for(unsigned i=0;i<4;++i)expected=run();
        auto *window=para_test_window_alloc(0x10000);
        if(!window){++failures;goto para_fp_done;}
        memcpy(window+0x3000,&input,8);m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=window;
        para_test_window_protect(window+0x3000,8192,false);
        para_memory_fault_probe probe{&m,window,0,0,true};para_memory_fault_active=&probe;
        void *handler=para_test_fault_install(para_memory_exception);const auto actual=run();
        para_test_fault_remove(handler);para_memory_fault_active=nullptr;
        ++checks;
        if(probe.faults!=2 || probe.bad || *reinterpret_cast<float*>(window+0x4000)!=3.5f ||
           m.cpu.fpu.top!=0 || (m.cpu.fpu.sw&X87::SW_C1) || m.cpu.regs.EBX!=0x80000000 || actual!=expected) {
            ++failures;printf("FAIL para fp recovery faults=%u bad=%u top=%u clock=%llu/%llu\n",probe.faults,probe.bad,m.cpu.fpu.top,(unsigned long long)actual,(unsigned long long)expected);
        }
        m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=m.mem;para_test_window_free(window,0x10000);
    }
    {
        // FLD m64 is the block's first C1 := 0 and its first access; FSTP m32 the second access.
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        p2_mmx_bench m;
        const u8 code[]{0x43,0xdd,0x07,0xd9,0x9f,0,0x10,0,0,0xe9,0,0,0,0,0xeb,0xfe};
        m.prime(code,sizeof(code));m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);const double input=2.5;memcpy(m.mem+0x3000,&input,8);
        const auto run=[&] {
            m.cpu.fpu.init();m.cpu.fpu.sw|=X87::SW_C1;m.cpu.regs.EIP=0x100;m.cpu.regs.EDI=0x3000;m.cpu.regs.EBX=0x7fffffff;
            m.cpu.regs.F.unpack(3);m.cpu.native_mask_refresh();u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
            return master;
        };
        u64 expected=0;for(unsigned i=0;i<4;++i)expected=run();
        auto *window=para_test_window_alloc(0x10000);
        if(!window){++failures;goto para_fp_done;}
        memcpy(window+0x3000,&input,8);m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=window;
        para_test_window_protect(window+0x3000,8192,false);
        para_memory_fault_probe probe{&m,window};probe.c1=true;para_memory_fault_active=&probe;
        void *handler=para_test_fault_install(para_memory_exception);const auto actual=run();
        para_test_fault_remove(handler);para_memory_fault_active=nullptr;
        ++checks;
        if(probe.faults!=2 || probe.bad || *reinterpret_cast<float*>(window+0x4000)!=2.5f ||
           (m.cpu.fpu.sw&X87::SW_C1) || m.cpu.regs.EBX!=0x80000000 || actual!=expected) {
            ++failures;printf("FAIL para fp first-clear fault faults=%u bad=%u clock=%llu/%llu\n",probe.faults,probe.bad,(unsigned long long)actual,(unsigned long long)expected);
        }
        m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=m.mem;para_test_window_free(window,0x10000);
    }
para_fp_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_host_x87_contract(bool control_only=false) {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    enum class input_kind {f32,f64,f80,i16,i32,i64,bcd,cw,cw_unmask};
    struct operation {const char *name;std::vector<u8> code;input_kind input=input_kind::f32;};
    std::vector<operation> operations{
        {"fadd",{0xd8,0xc1}},{"fadd-reverse",{0xdc,0xc1}},{"faddp",{0xde,0xc1}},
        {"fld-st",{0xd9,0xc1}},{"fxch",{0xd9,0xc9}},{"fchs",{0xd9,0xe0}},
        {"fabs",{0xd9,0xe1}},{"fsqrt",{0xd9,0xfa}},{"fld1",{0xd9,0xe8}},
        {"fldz",{0xd9,0xee}},{"fst-st",{0xdd,0xd1}},{"fstp-st",{0xdd,0xd9}},
        {"fcom",{0xd8,0xd1}},{"fcomp",{0xd8,0xd9}},{"fcompp",{0xde,0xd9}},
        {"fucompp",{0xda,0xe9}},{"fucomi",{0xdb,0xe9}},{"fucomip",{0xdf,0xe9}},
        {"fnstsw",{0xdf,0xe0}},{"fwait",{0x9b}},{"fnclex",{0xdb,0xe2}},
        {"fnstcw-mem",{0xd9,0x3f}},{"fnstsw-mem",{0xdd,0x3f}},
        {"fldcw",{0xd9,0x2f},input_kind::cw},
        {"fldcw-arithmetic",{0xd9,0x2f,0xd8,0xc1},input_kind::cw},
        {"fldcw-unmask",{0xd9,0x7f,0x10,0xd9,0x2f,0xd9,0x7f,0x08,0xd9,0x6f,0x10},input_kind::cw_unmask},
        {"cw-conversion",{0x9b,0xd9,0x7f,0x10,0x9b,0xd9,0x2f,
                           0xdf,0x7f,0x08,0xd9,0x6f,0x10},input_kind::cw},
        {"fld32",{0xd9,0x07}},{"fld64",{0xdd,0x07},input_kind::f64},
        {"fld80",{0xdb,0x2f},input_kind::f80},
        {"fst32",{0xd9,0x17}},{"fstp32",{0xd9,0x1f}},
        {"fst64",{0xdd,0x17}},{"fstp64",{0xdd,0x1f}},{"fstp80",{0xdb,0x3f}},
        {"mixed-ram",{0xd9,0x07,0x8b,0x47,0x10,0xd8,0xc1,0xdd,0x5f,8}},
        {"fild16",{0xdf,0x07},input_kind::i16},{"fild32",{0xdb,0x07},input_kind::i32},
        {"fild64",{0xdf,0x2f},input_kind::i64},
        {"fbld",{0xdf,0x27},input_kind::bcd},{"fbstp",{0xdf,0x37}},
        {"fist16",{0xdf,0x17}},{"fist32",{0xdb,0x17}},
        {"fistp16",{0xdf,0x1f}},{"fistp32",{0xdb,0x1f}},{"fistp64",{0xdf,0x3f}}
    };
    const char *memory_names[]{"add-mem","mul-mem","com-mem","comp-mem",
                               "sub-mem","subr-mem","div-mem","divr-mem"};
    for(unsigned op:{0xd8u,0xdau,0xdcu,0xdeu})for(unsigned sub=0;sub<8;++sub)
        operations.push_back({memory_names[sub],{u8(op),u8((sub<<3)|7)},
            op==0xd8?input_kind::f32:op==0xdc?input_kind::f64:
            op==0xda?input_kind::i32:input_kind::i16});
    for(const u16 control:{u16(0x007f),u16(0x027f),u16(0x037f)})
        for(unsigned top=0;top<8;++top)
            for(const auto &operation:operations) {
                if(control_only && operation.input!=input_kind::cw && operation.input!=input_kind::cw_unmask &&
                   std::strcmp(operation.name,"fwait") && std::strcmp(operation.name,"fnclex") &&
                   std::strcmp(operation.name,"fnstcw-mem") && std::strcmp(operation.name,"fnstsw-mem"))continue;
                std::vector<u64> oracle;
                for(unsigned backend=0;backend<3;++backend) {
                    x86_test::execution.native=backend!=0;
                    setenv("PC_CI_PARA",backend==2?"1":"0",1);
                    x86_test::execution.asynchronous=false;
                    x86_test::execution.hot_threshold=0;
                    x86_test::execution.tiered_compilation=false;
                    p2_mmx_bench m;
                    std::vector<u8> code{0x43}; // integer flags/GPRs stay live around x87
                    code.insert(code.end(),operation.code.begin(),operation.code.end());
                    code.insert(code.end(),{0x11,0xca}); // ADC EDX,ECX observes FCOMI flags
                    code.push_back(0x49); // DEC ECX; taken JNZ edges self-link through the aperture
                    const u32 loop_branch=static_cast<u32>(code.size());
                    code.insert(code.end(),{0x75,u8(0u-(loop_branch+2))});
                    const auto jump=[&](u32 destination) {
                        const u32 at=static_cast<u32>(code.size());code.push_back(0xe9);
                        const u32 relative=destination-at-5;
                        for(unsigned n=0;n<4;++n)code.push_back(relative>>(8*n));
                    };
                    jump(0x40);code.resize(0x40,0x90);
                    // The fixture keeps this owner on CI; its register x87 operation consumes the
                    // canonical x80 image just committed by the preceding para block.
                    code.insert(code.end(),{0xd1,0xc6,0xd8,0xc2});jump(0x80);
                    code.resize(0x80,0x90);code.insert(code.end(),{0xeb,0xfe});
                    m.prime(code.data(),code.size());
                    // CI, MIR, and para all use the same follows-host contract. The
                    // low-level x64-host-x87 canary separately compares PC64 to exact x80.
                    m.cpu.set_x87_mode(backend==2?X87::core::DIRECT_HARDWARE:1);
                    m.cpu.set_x87_note_publication(X87::core::NOTE_NONE);
                    m.cpu.set_native_enabled(backend!=0);
                    auto &r=m.cpu.regs;auto &f=m.cpu.fpu;
                    const auto reset=[&] {
                        r.EIP=0x100;r.EAX=0xdeadbeef;r.EBX=0x7fffffff;r.ECX=3;
                        r.EDX=0x87654321;r.ESI=0x12345678;r.EDI=0x3000;r.F.unpack(0x8d7);
                        f.init();f.set_cw(control);f.top=top;
                        for(auto &tag:f.tag)tag=X87::TAG_empty;
                        f.set(0,X87::core::xv(X87::core::from_dbl(1.0)));
                        f.set(1,X87::core::xv(X87::core::from_dbl(std::ldexp(1.0,-59))));
                        f.set(2,X87::core::xv(X87::core::from_dbl(0.5)));
                        f.set(3,X87::core::xv(X87::core::from_dbl(2.0)));
                        f.ins_off=0xabcdef;f.ins_sel=0x1b;f.opcode=0x321;
                        f.data_off=0x12345;f.data_sel=0x23;
                        std::memset(m.mem+0x3000,0xa5,32);
                        if(operation.input==input_kind::f64) {
                            const double value=1.25;std::memcpy(m.mem+0x3000,&value,8);
                        } else if(operation.input==input_kind::f80) {
                            const auto value=X87::core::from_dbl(1.25);
                            std::memcpy(m.mem+0x3000,&value.low,8);
                            std::memcpy(m.mem+0x3008,&value.high,2);
                        } else if(operation.input==input_kind::cw || operation.input==input_kind::cw_unmask) {
                            // Change precision and rounding without changing
                            // the guest mode. Separately exercise the genuine
                            // exception-mask boundary, restoring it in-block.
                            const u16 value=operation.input==input_kind::cw_unmask?control & ~4u:
                                ((control&0x300)?0x007f:0x027f) | 0x0c00;
                            std::memcpy(m.mem+0x3000,&value,2);
                        } else if(operation.input==input_kind::i16) {
                            const i16 value=-3;std::memcpy(m.mem+0x3000,&value,2);
                        } else if(operation.input==input_kind::i32) {
                            const i32 value=-3;std::memcpy(m.mem+0x3000,&value,4);
                        } else if(operation.input==input_kind::i64) {
                            const i64 value=-3;std::memcpy(m.mem+0x3000,&value,8);
                        } else if(operation.input==input_kind::bcd) {
                            const u8 value[]{0x78,0x56,0x34,0x12,0x90,0x78,0x56,0x34,0x12,0x80};
                            std::memcpy(m.mem+0x3000,value,sizeof(value));
                        } else {
                            const float value=1.25;std::memcpy(m.mem+0x3000,&value,4);
                        }
                        m.cpu.native_mask_refresh();m.cpu.cycles=0;
                    };
                    const auto execute=[&] {
                        // Three modeled FSQRT iterations exceed 64 cycles.
                        // Reach the CI consumer and following para owner for
                        // every opcode while retaining equal backend deadlines.
                        u64 master=0;const i64 deadline=512;
                        while(master<static_cast<u64>(deadline)) {
                            const u64 before=master;
                            m.cpu.begin_virtual_block();
                            m.cpu.run_virtual_block(&master,&deadline,512,10000);
                            m.cpu.end_virtual_block();
                            if(master==before)break;
                        }
                        return master;
                    };
                    for(unsigned warm=0;warm<4;++warm) {reset();execute();}
                    reset();const auto before=m.cpu.native_debug();const u64 master=execute();
                    std::vector<u64> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                        r.EIP,r.F.pack(),master,m.cpu.cycles,f.cw,f.sw,f.top,f.mmx_raw_mask,
                        f.ins_off,f.ins_sel,f.opcode};
                    for(unsigned physical=0;physical<8;++physical) {
                        const auto value=f.raw_physical(physical);
                        actual.push_back(f.tag[physical]);actual.push_back(value.low);
                        actual.push_back(value.high);
                    }
                    actual.push_back(f.data_off);actual.push_back(f.data_sel);
                    for(unsigned offset=0;offset<32;offset+=8) {
                        u64 value;std::memcpy(&value,m.mem+0x3000+offset,8);actual.push_back(value);
                    }
                    if(!backend)oracle=actual;
                    else {
                        ++checks;
                        if(actual!=oracle) {
                            ++failures;
                            printf("FAIL para host-x87 pc=%04x top=%u op=%s backend=%u\n",
                                   control,top,operation.name,backend);
                            for(unsigned i=0;i<actual.size();++i)if(actual[i]!=oracle[i])
                                printf(" field=%u expected=%llx actual=%llx\n",i,
                                    (unsigned long long)oracle[i],(unsigned long long)actual[i]);
                            continue; // report independent operations in this matrix too
                        }
                        if(backend==2) {
                            ++checks;const auto debug=m.cpu.native_debug();
                            if(debug.para_compiles<2 || !debug.para_entries ||
                               // Only the tested loop is a multi-cell para owner;
                               // its single-cell bridge/idle jumps cannot satisfy this.
                               (operation.input!=input_kind::cw_unmask &&
                                debug.para_cells-before.para_cells<=debug.para_entries-before.para_entries) ||
                               debug.compiles!=debug.para_compiles) {
                                ++failures;
                                printf("FAIL para host-x87 coverage pc=%04x top=%u op=%s total=%llu para=%llu entries=%llu\n",
                                    control,top,operation.name,
                                    (unsigned long long)debug.compiles,
                                    (unsigned long long)debug.para_compiles,
                                    (unsigned long long)debug.para_entries);
                                continue;
                            }
                        }
                    }
                }
            }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}


static void run_para_mmx_contract() {
#if defined(EMUSYNE_X64_PARA)
    scoped_rotate_ci_fixture ci_seams;
    std::vector<std::vector<u8>> ops{{0x0f,0x77},{0x0f,0x77,0x0f,0x6f,0xc1},
        {0x0f,0x6f,0xc1,0x0f,0x77,0xd9,0xe8,0x0f,0x6e,0xc0},
        {0x0f,0x6f,0x07,0x0f,0xfd,0xc1,0x0f,0x7f,0x47,8}};
    for(unsigned op=0;op<256;++op)if(X86::original_mmx_modrm_0f(op)) {
        if(op>=0x71 && op<=0x73) {
            for(unsigned sub:{2u,4u,6u})if(sub!=4 || op!=0x73)
                for(unsigned count:{0u,1u,15u,16u,31u,32u,63u,64u,255u})
                    ops.push_back({0x0f,u8(op),u8(0xc0|(sub<<3)|7),u8(count)});
        } else {
            for(unsigned reg=0;reg<8;++reg)ops.push_back({0x0f,u8(op),u8(0xc0|(reg<<3)|((reg+1)&7))});
            ops.push_back({0x0f,u8(op),0x27});
        }
    }
    for(unsigned test=0;test<ops.size();++test) {
        std::vector<std::vector<u64>> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;std::vector<u8> code{0x11,0xc3};
            code.insert(code.end(),ops[test].begin(),ops[test].end());
            code.insert(code.end(),{0x11,0xca,0xe9,0,0,0,0,0xd1,0xc2,0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            const unsigned segment_mode=getenv("PC_PARA_TEST_SEGMENTS")?std::strtoul(getenv("PC_PARA_TEST_SEGMENTS"),nullptr,10):0;
            for(unsigned seed=0;seed<32;++seed) {
                if(backend==2 && getenv("PC_PARA_TEST_CHECKED") && seed>=4 && !(seed&1)) {
                    ++checks;if(!X86::x86_region_test_access<X86::v80686_p2>::para_checked_site(m.cpu,seed==4,1)) {
                        ++failures;printf("FAIL para mmx checked setup\n");goto para_mmx_done;
                    }
                }
                if(segment_mode)for(auto seg:{SEG_DS,SEG_ES,SEG_SS,SEG_FS,SEG_GS}) {
                    auto &d=m.cpu.segd[seg];d.base=segment_mode==1?(seed<16?0x1000:0x2000):0;
                    d.limit=segment_mode==1?0x1ffff:0x1fff;d.ed=segment_mode==2;
                    d.db=d.wr=true;d.flat=d.flat_write=false;
                }
                auto &r=m.cpu.regs;auto &f=m.cpu.fpu;
                r.EIP=0x100;r.EAX=0x7fffffff;r.EBX=0x80000000;r.ECX=seed;
                r.EDX=seed*0x12345678;r.ESP=0x2000;r.EBP=0x87654321;r.ESI=0x76543210;
                r.EDI=seed&1?0x3fff:0x3000;r.F.unpack(2|((seed*0x9b)&0xcd5));
                f.top=seed&7;f.cw=0x37f;f.sw=0x220;f.mmx_raw_mask=255;f.native_wide_mask=0;
                f.ins_off=0xabc;f.ins_sel=0x1b;f.opcode=0x321;f.data_off=0xdef;f.data_sel=0x23;
                const u64 values[]{0,1,15,16,31,32,63,64,255,0xffffffffffffffffull,
                    0x80007fff80007fffull,0x807f00ff817e01feull,0x800000007fffffffull,
                    0x100000000ull,0xdeadbeef87654321ull,0x7fff80000001ffffull};
                for(unsigned i=0;i<8;++i) {
                    f.tag[i]=(seed&4)?X87::TAG_empty:X87::TAG_valid;
                    f.mmx[i]=values[(seed+i)&15];f.st_f[i]=float(i)-2.25f;f.st_d[i]=double(i)+0x1p-29;
                }
                if(seed>=24) {f.mmx_raw_mask=seed&1?0xa5:0;f.native_wide_mask=0x5a;}
                const u32 linear=r.EDI+m.cpu.segd[SEG_DS].base;
                memset(m.mem+0x3000,0xa5,0x4000);memcpy(m.mem+linear,&values[seed&15],8);
                m.cpu.native_mask_refresh();u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
                while(master<static_cast<u64>(deadline)) {
                    const auto before=master;
                    m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
                    if(master==before) {
                        ++checks;++failures;printf("FAIL para mmx stalled\n");goto para_mmx_done;
                    }
                }
                std::vector<u64> actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack(),master,m.cpu.cycles,
                    f.cw,f.sw,f.top,f.mmx_raw_mask,f.native_wide_mask,f.ins_off,f.ins_sel,f.opcode,f.data_off,f.data_sel};
                for(unsigned i=0;i<8;++i) {actual.push_back(f.tag[i]);actual.push_back(f.mmx[i]);}
                for(unsigned i=0;i<4;++i) {u64 v;memcpy(&v,m.mem+linear+i*8,8);actual.push_back(v);}
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[seed]) {
                    ++failures;printf("FAIL para mmx op=%u (%02x) backend=%u seed=%u\n",test,ops[test][1],backend,seed);
                    for(unsigned i=0;i<actual.size();++i)if(actual[i]!=oracle[seed][i])printf(" field=%u expected=%llx actual=%llx\n",i,(unsigned long long)oracle[seed][i],(unsigned long long)actual[i]);
                    goto para_mmx_done;
                }}
                if(backend==2 && seed==7) {
                    ++checks;const auto d=m.cpu.native_debug();
                    if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                        ++failures;printf("FAIL para mmx direct coverage op=%u total=%llu para=%llu\n",test,(unsigned long long)d.compiles,(unsigned long long)d.para_compiles);
                        goto para_mmx_done;
                    }
                }
            }
        }
    }
    {
        x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
        p2_mmx_bench m;
        const u8 code[]{0x43,0x0f,0x6f,0x07,0x0f,0x7f,0x87,0,0x10,0,0,0xe9,0,0,0,0,0xeb,0xfe};
        m.prime(code,sizeof(code));m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);const u64 input=0x123456789abcdef0ull;memcpy(m.mem+0x3000,&input,8);
        const auto run=[&] {
            auto &f=m.cpu.fpu;f.init();f.mmx_raw_mask=255;f.top=3;f.ins_off=0xabc;f.data_off=0xdef;
            for(unsigned i=0;i<8;++i)f.mmx[i]=0xa5a5a5a5a5a5a5a5ull;
            m.cpu.regs.EIP=0x100;m.cpu.regs.EDI=0x3000;m.cpu.regs.EBX=0x7fffffff;
            m.cpu.regs.F.unpack(3);m.cpu.native_mask_refresh();u64 master=0;m.cpu.cycles=0;const i64 deadline=128;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);m.cpu.end_virtual_block();
            return master;
        };
        u64 expected=0;for(unsigned i=0;i<4;++i)expected=run();
        auto *window=para_test_window_alloc(0x10000);
        if(!window){++failures;goto para_mmx_done;}
        memcpy(window+0x3000,&input,8);m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=window;
        para_test_window_protect(window+0x3000,8192,false);
        para_memory_fault_probe probe{&m,window,0,0,false,true};para_memory_fault_active=&probe;
        void *handler=para_test_fault_install(para_memory_exception);const auto actual=run();
        para_test_fault_remove(handler);para_memory_fault_active=nullptr;
        ++checks;
        if(probe.faults!=2 || probe.bad || *reinterpret_cast<u64*>(window+0x4000)!=input ||
           m.cpu.fpu.top!=0 || m.cpu.regs.EBX!=0x80000000 || actual!=expected) {
            ++failures;printf("FAIL para mmx recovery faults=%u bad=%u top=%u clock=%llu/%llu\n",probe.faults,probe.bad,m.cpu.fpu.top,(unsigned long long)actual,(unsigned long long)expected);
        }
        m.cpu.host_mmu_window=m.cpu.host_mmu_write_window=m.cpu.host_mmu_para_window=m.mem;para_test_window_free(window,0x10000);
    }
para_mmx_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_loop_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,12>;
    for(unsigned op=0xe0;op<=0xe3;++op)for(bool self:{false,true})for(bool word:{false,true}) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            // Para's owners are linear blocks (no CFG regions). Compare them with linear CI/JIT
            // owners, which batch the same tiny self-loops; a region checks every back edge.
            x86_test::execution.shared_cfg=false;
            p2_mmx_bench m;
            x86_test::execution.shared_cfg=true;
            std::vector<u8> code(0x90,0x90);
            const auto jump=[&](unsigned at,unsigned target) {
                code[at]=0xe9;const u32 rel=target-at-5;memcpy(code.data()+at+1,&rel,4);
            };
            code[0]=0x8d;code[1]=0x52;code[2]=1; // LEA EDX,[EDX+1] preserves all flags
            const unsigned edge=word?4:3,end=edge+2;
            if(word)code[3]=0x67;
            code[edge]=op;code[edge+1]=self?u8(-i32(end)):u8(0x20-end);
            jump(end,0x80);
            code[0x20]=0x8d;code[0x21]=0x5b;code[0x22]=1; // taken aperture path
            jump(0x23,0);
            code[0x80]=0xeb;code[0x81]=0xfe;
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            unsigned index=0;
            for(u32 count:{0u,1u,2u,17u,0xffffu,0x10000u,0x80000000u,0xffffffffu})
            for(u32 flags:{2u,0x43u,0x897u,0xcd7u})
            for(u64 quantum:{1ull,2ull,7ull,31ull,127ull}) {
                m.cpu.regs.EIP=0x100;m.cpu.regs.EAX=0x12345678;
                m.cpu.regs.ECX=count;m.cpu.regs.EDX=0x7fffffff;m.cpu.regs.EBX=0xffffffff;
                m.cpu.regs.ESP=0x4000;m.cpu.regs.EBP=0x89abcdef;
                m.cpu.regs.ESI=0x13579bdf;m.cpu.regs.EDI=0x2468ace0;m.cpu.regs.F.unpack(flags);
                u64 master=0;m.cpu.cycles=0;const i64 deadline=quantum;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,quantum,10000);
                m.cpu.end_virtual_block();
                auto &r=m.cpu.regs;
                sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,
                              r.EIP,r.F.pack(),master,m.cpu.cycles};
                if(!backend)oracle.push_back(actual);
                else {
                    ++checks;if(actual!=oracle[index]) {
                        ++failures;printf("FAIL para loop op=%02x self=%u word=%u backend=%u count=%08x flags=%x quantum=%llu\n",
                            op,self,word,backend,count,flags,(unsigned long long)quantum);
                        for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                            printf(" field=%u expected=%llx actual=%llx\n",n,
                                (unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                        goto para_loop_done;
                    }
                }
                ++index;
            }
            if(backend==2) {
                ++checks;const auto d=m.cpu.native_debug();
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles ||
                   m.cpu.native_entry_layout_errors()) {
                    ++failures;printf("FAIL para loop coverage op=%02x self=%u word=%u para=%llu total=%llu\n",
                        op,self,word,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
                }
            }
        }
    }
para_loop_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_imul_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,12>;
    constexpr u32 values[]{0,1,0xffffffff,0x7fff,0x8000,0xffff,0x7fffffff,0x80000000,0x12345678};
    constexpr u32 immediates[]{0,1,0xffffffff,0xffffff80,0x7f,0x80000000,0x8000,0x1234};
    for(unsigned form=0;form<3;++form)for(bool word:{false,true})
    for(unsigned dst=0;dst<8;++dst)for(unsigned src=0;src<9;++src) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;std::vector<u8> code;
            if(word)code.push_back(0x66);
            if(!form)code.insert(code.end(),{0x0f,0xaf});else code.push_back(form==1?0x69:0x6b);
            code.push_back((dst<<3)|(src<8?0xc0|src:5));
            if(src==8)code.insert(code.end(),{0,0x30,0,0});
            if(form)for(unsigned n=0;n<(form==2?1u:word?2u:4u);++n)code.push_back(immediates[dst]>>(8*n));
            code.insert(code.end(),{0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            unsigned index=0;
            for(u32 left:values)for(u32 right:values)for(u32 flags:{2u,0xcd7u}) {
                auto &r=m.cpu.regs;u32 *g[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
                for(unsigned n=0;n<8;++n)*g[n]=0x87654321+n;
                *g[dst]=left;if(src<8)*g[src]=right;else memcpy(m.mem+0x3000,&right,4);
                r.EIP=0x100;r.F.unpack(flags);m.cpu.cycles=0;
                u64 master=0;const i64 deadline=64;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack(),master,m.cpu.cycles};
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {
                    ++failures;printf("FAIL para IMUL form=%u word=%u dst=%u src=%u backend=%u left=%x right=%x flags=%x\n",
                        form,word,dst,src,backend,left,right,flags);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                    goto para_imul_done;
                }}
                ++index;
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                    ++failures;printf("FAIL para IMUL direct coverage form=%u word=%u dst=%u src=%u\n",form,word,dst,src);
                    goto para_imul_done;
                }
            }
        }
    }
para_imul_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_mul_contract() {
#if defined(EMUSYNE_X64_PARA)
    constexpr u32 values[]{0,1,0xffffffff,0x7f,0x80,0x7fff,0x8000,0x7fffffff,0x80000000};
    using sample=std::array<u64,12>;
    for(bool sign:{false,true})for(unsigned width:{8u,16u,32u})for(unsigned src=0;src<9;++src) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;std::vector<u8> code;
            if(width==16)code.push_back(0x66);
            code.push_back(width==8?0xf6:0xf7);
            code.push_back(((sign?5:4)<<3)|(src<8?0xc0|src:5));
            if(src==8)code.insert(code.end(),{0,0x30,0,0});
            code.insert(code.end(),{0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            unsigned index=0;
            for(u32 left:values)for(u32 right:values)for(u32 flags:{2u,0xcd7u}) {
                auto &r=m.cpu.regs;u32 *g[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
                for(unsigned n=0;n<8;++n)*g[n]=0x87654321+n;
                r.EAX=left;
                if(src==8)memcpy(m.mem+0x3000,&right,4);
                else if(width==8) {
                    const unsigned shift=src<4?0:8,reg=src&3;
                    *g[reg]=(*g[reg]&~(255u<<shift))|((right&255)<<shift);
                } else if(width==16)*g[src]=(*g[src]&0xffff0000)|(right&0xffff);
                else *g[src]=right;
                r.EIP=0x100;r.F.unpack(flags);m.cpu.cycles=0;
                u64 master=0;const i64 deadline=64;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                const sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack(),master,m.cpu.cycles};
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {
                    ++failures;printf("FAIL para MUL sign=%u width=%u src=%u backend=%u left=%x right=%x flags=%x\n",
                        sign,width,src,backend,left,right,flags);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                    goto para_mul_done;
                }}
                ++index;
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                    ++failures;printf("FAIL para MUL direct coverage sign=%u width=%u src=%u\n",sign,width,src);
                    goto para_mul_done;
                }
            }
        }
    }
para_mul_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

#if defined(EMUSYNE_X64_PARA)
static thread_local X86::core<X86::v80686_p2> *para_div_exception_cpu;
static bool para_div_exception(para_test_fault &f) {
    if(!para_div_exception_cpu || f.gpr[15]!=reinterpret_cast<u64>(para_div_exception_cpu) ||
       f.kind!=para_test_fault::divide)return false;
    // The FXSAVE image's XMM lanes start at byte 160 (Windows' FltSave, Linux's fpregs alike).
    u64 simd[16];
    for(unsigned n=0;n<16;++n)memcpy(simd+n,static_cast<const u8*>(f.fxsave)+160+16*n,8);
    const u64 flags=f.flags;
    // A handled #DE leaves through the CI's nonlocal escape; a return here is a fault it refused.
    (void)X86::native_recovery::divide_error(*para_div_exception_cpu,f.rip,f.gpr,simd,&flags,f.fxsave);
    return false;
}

static std::array<u64,3> physical_divide(bool sign,unsigned width,u32 a,u32 d,u32 operand,u64 seed) {
    u64 flags;
    // Restore the C caller's flags (including DF) after capturing the hardware
    // result. The source operand uses EBX; all guest aliasing was resolved by
    // the caller before this independent reference instruction executes.
#define PHYSICAL_DIV(inst) asm volatile("pushfq; pushq %[seed]; popfq; " inst "; pushfq; popq %[flags]; popfq" \
    : "+a"(a), "+d"(d), [flags] "=&r"(flags) : "b"(operand), [seed] "r"(seed) : "cc", "memory")
    if(sign) {
        if(width==8) {PHYSICAL_DIV("idivb %%bl");}
        else if(width==16) {PHYSICAL_DIV("idivw %%bx");}
        else {PHYSICAL_DIV("idivl %%ebx");}
    } else {
        if(width==8) {PHYSICAL_DIV("divb %%bl");}
        else if(width==16) {PHYSICAL_DIV("divw %%bx");}
        else {PHYSICAL_DIV("divl %%ebx");}
    }
#undef PHYSICAL_DIV
    return {a,d,flags&0x8d5};
}
#endif

static void run_para_div_contract() {
#if defined(EMUSYNE_X64_PARA)
    const auto exception_handler=para_test_fault_install(para_div_exception);
    ++checks;if(!exception_handler) {++failures;printf("FAIL install DIV test exception handler\n");return;}
    const bool previous_ready=X86::native_recovery::divide_error_ready;
    X86::native_recovery::divide_error_ready=true;
    constexpr u32 values[]{0,1,0xffffffff,0x7f,0x80,0x7fff,0x8000,0x7fffffff,0x80000000};
    using sample=std::array<u64,12>;
    for(bool sign:{false,true})for(unsigned width:{8u,16u,32u})for(unsigned src=0;src<9;++src) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;std::vector<u8> code;
            if(width==16)code.push_back(0x66);
            code.push_back(width==8?0xf6:0xf7);
            code.push_back(((sign?7:6)<<3)|(src<8?0xc0|src:5));
            if(src==8)code.insert(code.end(),{0,0x30,0,0});
            code.insert(code.end(),{0xeb,0,0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            para_div_exception_cpu=&m.cpu;
            unsigned index=0;
            for(u32 left:values)for(u32 high:{0u,1u,0xffffffffu})for(u32 right:values)for(u32 flags:{2u,0xcd7u}) {
                auto &r=m.cpu.regs;u32 *g[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
                for(unsigned n=0;n<8;++n)*g[n]=0x87654321+n;
                r.EAX=left;r.EDX=high;
                if(src==8)memcpy(m.mem+0x3000,&right,4);
                else if(width==8) {
                    const unsigned shift=src<4?0:8,reg=src&3;
                    *g[reg]=(*g[reg]&~(255u<<shift))|((right&255)<<shift);
                } else if(width==16)*g[src]=(*g[src]&0xffff0000)|(right&0xffff);
                else *g[src]=right;
                const u64 mask=width==32?0xffffffffull:(1ull<<width)-1;
                const u32 operand=src==8?right:width==8?(*g[src&3]>>(src<4?0:8)):*g[src];
                const u64 divisor=operand&mask;
                const u64 dividend=width==8?r.AX:width==16?(u64{r.DX}<<16)|r.AX:(u64{r.EDX}<<32)|r.EAX;
                if(!divisor)continue;
                if(sign) {
                    const i64 a=width==8?static_cast<i16>(dividend):width==16?static_cast<i32>(dividend):static_cast<i64>(dividend);
                    const i64 b=width==8?static_cast<i8>(divisor):width==16?static_cast<i16>(divisor):static_cast<i32>(divisor);
                    if(a==std::numeric_limits<i64>::min() && b==-1)continue;
                    const i64 q=a/b,limit=i64{1}<<(width-1);
                    if(q < -limit || q>=limit)continue;
                } else if(dividend/divisor>mask)continue;
                const auto hardware=physical_divide(sign,width,r.EAX,r.EDX,operand,flags);
                r.EIP=0x100;r.F.unpack(flags);m.cpu.cycles=0;
                u64 master=0;const i64 deadline=64;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                // Arithmetic flags are undefined: software-tier policy is not
                // an oracle for raw DIV. Compare direct flags to hardware.
                const sample actual{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI,r.EIP,r.F.pack()&~0x8d5u,master,m.cpu.cycles};
                ++checks;
                if(r.EAX!=hardware[0] || r.EDX!=hardware[1] ||
                   (backend==2 && (r.F.pack()&0x8d5)!=hardware[2])) {
                    ++failures;printf("FAIL DIV hardware sign=%u width=%u src=%u backend=%u a=%x high=%x b=%x flags=%x actual=%x/%x/%x expected=%llx/%llx/%llx\n",
                        sign,width,src,backend,left,high,right,flags,r.EAX,r.EDX,r.F.pack()&0x8d5,
                        (unsigned long long)hardware[0],(unsigned long long)hardware[1],(unsigned long long)hardware[2]);
                    goto para_div_done;
                }
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {
                    ++failures;printf("FAIL para DIV sign=%u width=%u src=%u backend=%u\n",sign,width,src,backend);
                    goto para_div_done;
                }}
                ++index;
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                    // Unsigned DIV by its own high dividend half always #DEs;
                    // the WHP exception fixture covers those operand forms.
                    if(!index && !sign && src==(width==8?4u:2u))continue;
                    ++failures;printf("FAIL para DIV direct coverage sign=%u width=%u src=%u\n",sign,width,src);
                    goto para_div_done;
                }
            }
        }
    }
para_div_done:
    para_div_exception_cpu=nullptr;
    X86::native_recovery::divide_error_ready=previous_ready;
    para_test_fault_remove(exception_handler);
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_rdtsc_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,9>;
    for(bool memory:{false,true})for(bool self:{false,true}) {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            std::vector<u8> code{0x8d,0x5b,1}; // LEA EBX,[EBX+1], flags live
            if(memory)code.insert(code.end(),{0x8b,0x3e}); // MOV EDI,[ESI]
            code.insert(code.end(),{0x0f,0x31});
            if(self) {code.push_back(0xe2);code.push_back(u8(-i32(code.size()+1)));}
            else code.insert(code.end(),{0xeb,0});
            code.insert(code.end(),{0xeb,0xfe});
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            const u32 datum=0x12345678;memcpy(m.mem+0x3000,&datum,4);
            unsigned index=0;
            for(u64 base:{0ull,0xfffffffeull,0x12345678ffffffffull,0xfffffffffffffff0ull})
            for(u64 bias:{0ull,0x100000003ull,0xfffffffffffffff9ull})
            for(u32 flags:{2u,0x897u,0xcd7u})for(u64 quantum:{1ull,31ull,127ull}) {
                m.cpu.regs.EIP=0x100;m.cpu.regs.EAX=0x89abcdef;m.cpu.regs.EDX=0x76543210;
                m.cpu.regs.EBX=7;m.cpu.regs.ECX=3;m.cpu.regs.ESI=0x3000;m.cpu.regs.EDI=0;
                m.cpu.regs.F.unpack(flags);m.cpu.cycles=base;m.cpu.tsc_offset=bias;
                u64 master=0;const i64 deadline=quantum;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,quantum,10000);
                m.cpu.end_virtual_block();
                const auto &r=m.cpu.regs;
                sample actual{r.EAX,r.EDX,r.EBX,r.ECX,r.EDI,r.EIP,r.F.pack(),master,m.cpu.cycles};
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {
                    ++failures;printf("FAIL para RDTSC memory=%u self=%u backend=%u base=%llx bias=%llx flags=%x quantum=%llu\n",
                        memory,self,backend,(unsigned long long)base,(unsigned long long)bias,flags,(unsigned long long)quantum);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[index][n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,(unsigned long long)oracle[index][n],(unsigned long long)actual[n]);
                    goto para_rdtsc_done;
                }}
                ++index;
            }
            if(backend==2) {
                const auto d=m.cpu.native_debug();++checks;
                if(!d.para_entries || d.para_compiles<2 || d.compiles!=d.para_compiles) {
                    ++failures;printf("FAIL para RDTSC direct coverage\n");goto para_rdtsc_done;
                }
            }
        }
    }
    // Warm a permitted owner, restrict CR4.TSD, then restore permission at the
    // same CS:EIP. A stale direct entry must never bypass the architectural #GP.
    {
        std::vector<sample> oracle;
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            p2_mmx_bench m;
            const u8 code[]{0x43,0x0f,0x31,0xeb,0,0xeb,0xfe};m.prime(code,sizeof code);
            m.cpu.set_native_enabled(backend!=0);
            const u64 desc=0x00cffa000000ffffull;memcpy(m.mem+0x9018,&desc,8);
            const u64 gate=0x200|(u64{0x1b}<<16)|(u64{0xef}<<40);memcpy(m.mem+0xa000+13*8,&gate,8);
            const u8 handler[]{0xbf,0x13,0,0,0,0xeb,0xfe};memcpy(m.mem+0x200,handler,sizeof handler);
            m.cpu.regs.GDTR.base=0x9000;m.cpu.regs.GDTR.limit=63;
            m.cpu.regs.IDTR.base=0xa000;m.cpu.regs.IDTR.limit=2047;
            unsigned index=0;
            for(u32 tsd:{0u,0u,4u,0u,4u,0u}) {
                m.cpu.regs.CR4=tsd;m.cpu.native_mask_refresh();
                m.cpu.regs.EIP=0x100;m.cpu.regs.ESP=0x8000;m.cpu.regs.EAX=0x1234;
                m.cpu.regs.EDX=0x5678;m.cpu.regs.EBX=7;m.cpu.regs.EDI=0;m.cpu.regs.F.unpack(3);
                m.cpu.cycles=100;m.cpu.tsc_offset=0x123456789ull;
                u64 master=0;const i64 deadline=128;
                m.cpu.begin_virtual_block();
                const int reason=X86_FAULT_SETJMP(m.cpu.fault_context());
                if(!reason)m.cpu.run_virtual_block(&master,&deadline,128,10000);
                else if(reason==1)master+=m.cpu.settle_virtual_block_escape(m.cpu.finish_fault_step(),true);
                else {++failures;printf("FAIL para RDTSC unexpected escape=%d\n",reason);}
                m.cpu.end_virtual_block();
                const auto &r=m.cpu.regs;u32 fault_ip=0;
                if(tsd)memcpy(&fault_ip,m.mem+r.ESP+4,4);
                sample actual{r.EAX,r.EDX,r.EBX,r.EDI,r.EIP,r.ESP,r.F.pack(),master,fault_ip};
                ++checks;if((tsd && (r.EIP!=0x200 || fault_ip!=0x101 || r.EAX!=0x1234 || r.EDX!=0x5678)) ||
                            (!tsd && r.EDI)) {++failures;printf("FAIL para RDTSC permission backend=%u tsd=%u\n",backend,tsd);}
                if(!backend)oracle.push_back(actual);
                else {++checks;if(actual!=oracle[index]) {++failures;printf("FAIL para RDTSC permission parity backend=%u tsd=%u\n",backend,tsd);}}
                ++index;
            }
        }
    }
para_rdtsc_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_control_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,7>;
    for(unsigned kind=0;kind<13;++kind) {
        sample oracle{};
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;
            setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            std::vector<u8> code(0x90,0x90);
            const auto branch=[&](unsigned at,unsigned target) {
                code[at]=0xe9;const u32 displacement=target-at-5;
                memcpy(code.data()+at+1,&displacement,4);
            };
            if(kind<8) {
                code[0]=0xb8+kind;const u32 target=0x140;memcpy(code.data()+1,&target,4);
                code[5]=0xff;code[6]=0xe0+kind; // JMP each guest register, including ESP
            } else if(kind==8) {code[0]=0xff;code[1]=0x27;} // JMP [EDI]
            else if(kind==9) {branch(0,0x40);code[0]=0xe8;branch(5,0x80);} // CALL rel
            else if(kind==10) {code[0]=0xff;code[1]=0xd0;branch(2,0x80);} // CALL EAX
            else if(kind==11) {code[0]=0xff;code[1]=0x17;branch(2,0x80);} // CALL [EDI]
            else {code[0]=0xff;code[1]=0x14;code[2]=0x24;branch(3,0x80);} // CALL [ESP]
            code[0x40]=0x42; // INC EDX proves the selected target executed
            if(kind>=9) {code[0x41]=0xc2;code[0x42]=8;code[0x43]=0;}
            else branch(0x41,0x80);
            code[0x80]=0xeb;code[0x81]=0xfe;
            m.prime(code.data(),code.size());m.cpu.set_native_enabled(backend!=0);
            u64 master=0;
            for(unsigned warm=0;warm<4;++warm) {
                m.cpu.regs.EIP=0x100;m.cpu.regs.EAX=0x140;m.cpu.regs.EDX=0x7fffffff;
                m.cpu.regs.EDI=0x3000;m.cpu.regs.ESP=0x4000;m.cpu.regs.F.unpack(2);
                const u32 target=0x140;memcpy(m.mem+0x3000,&target,4);memcpy(m.mem+0x4000,&target,4);
                master=0;m.cpu.cycles=0;const i64 deadline=128;
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
                m.cpu.end_virtual_block();
            }
            u32 saved_return{};memcpy(&saved_return,m.mem+0x3ffc,4);
            sample actual{m.cpu.regs.EAX,m.cpu.regs.EDX,m.cpu.regs.ESP,m.cpu.regs.EIP,
                          m.cpu.regs.F.pack(),master,saved_return};
            if(!backend)oracle=actual;
            else {
                ++checks;if(actual!=oracle) {
                    ++failures;printf("FAIL para control kind=%u backend=%u\n",kind,backend);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,
                               (unsigned long long)oracle[n],(unsigned long long)actual[n]);
                }
                if(backend==2) {
                    ++checks;const auto d=m.cpu.native_debug();
                    if(d.para_compiles<2 || d.compiles!=d.para_compiles || !d.para_entries ||
                       m.cpu.native_entry_layout_errors()) {
                        ++failures;printf("FAIL para control coverage kind=%u para=%llu total=%llu\n",kind,
                            (unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
                    }
                }
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

// POPF at every privilege level para runs, against the CI: the fields ins_popf writes by width,
// CPL and IOPL (a 16-bit POPF keeps AC/ID; IOPL is CPL0's; IF is written only at CPL <= IOPL), and
// an AC change under CR0.AM at CPL3, which clears the capability word's NSM_AC_OFF. Para lowers
// each POPF itself: PC_CI_PARA_HELPER=0 rejects a block it would hand a helper cell. (TF is left
// clear: the bench has no IDT for its trap.)
static void run_para_popf_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,6>;
    for(bool o16:{false,true})
    for(u8 cpl:{u8(0),u8(3)})
    for(u32 iopl:{0u,3u})
    for(bool am:{false,true})
    for(u32 image:{0x00000000u,0x00243ed5u,0x00000ad7u,0xfffffeffu,0x00040202u}) {
        sample oracle{};
        for(unsigned backend:{0u,2u}) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            setenv("PC_CI_PARA_HELPER","0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            std::vector<u8> code(0x90,0x90);
            unsigned at=0;
            if(o16)code[at++]=0x66;
            code[at++]=0x9d;              // POPF: the block's end
            code[at++]=0x42;              // INC EDX: the successor ran
            code[at++]=0xeb;code[at]=0xfe;
            p2_mmx_bench m;m.prime(code.data(),code.size());
            if(!cpl) {
                m.cpu.regs.CS=8;m.cpu.regs.SS=m.cpu.regs.DS=m.cpu.regs.ES=16;
                for(auto &seg:m.cpu.segd)seg.pl=0;
                m.use_supervisor_windows();
            }
            if(am)m.cpu.regs.CR0|=0x40000u;
            m.cpu.set_native_enabled(backend!=0);
            u64 master=0;
            for(unsigned warm=0;warm<4;++warm) {
                m.cpu.regs.EIP=0x100;m.cpu.regs.ESP=0x4000;m.cpu.regs.EDX=0;
                m.cpu.regs.F.unpack(0x0202u|(iopl<<12));
                memcpy(m.mem+0x4000,&image,4);
                m.cpu.native_mask_refresh();
                // Runs until the deadline: a cold exit (the AC arm) ends a virtual block early.
                master=0;m.cpu.cycles=0;const i64 deadline=128;
                for(unsigned slice=0;slice<64 && master<static_cast<u64>(deadline);++slice) {
                    m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
                    m.cpu.end_virtual_block();
                }
            }
            using core_t=std::remove_reference_t<decltype(m.cpu)>;
            const sample actual{m.cpu.regs.F.pack(),m.cpu.regs.ESP,m.cpu.regs.EIP,m.cpu.regs.EDX,master,
                (m.cpu.native_state_mask&core_t::NSM_AC_OFF)?1u:0u};
            if(!backend) {oracle=actual;continue;}
            ++checks;
            if(actual!=oracle) {
                ++failures;printf("FAIL para popf o16=%u cpl=%u iopl=%u am=%u image=%08x\n",o16,cpl,iopl,am,image);
                for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                    printf(" field=%u expected=%llx actual=%llx\n",n,
                           (unsigned long long)oracle[n],(unsigned long long)actual[n]);
            }
            // Three blocks, all para's: the POPF, INC EDX, and the JMP $ it falls into.
            ++checks;const auto d=m.cpu.native_debug();
            if(d.para_compiles!=3 || d.compiles!=d.para_compiles || !d.para_entries ||
               m.cpu.native_entry_layout_errors()) {
                ++failures;printf("FAIL para popf coverage o16=%u cpl=%u iopl=%u am=%u image=%08x para=%llu total=%llu\n",
                    o16,cpl,iopl,am,image,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
            }
        }
    }
    x86_test::execution={};for(const char *key:{"PC_CI_PARA","PC_CI_PARA_HELPER"})unsetenv(key);
#else
    ++skipped;
#endif
}

// IRETD at CPL0, against the CI. Para lowers its same-ring common return (the same CS, its GDT
// descriptor present, accessed and producing the live cache, no VM/RF/NT) and sends every other
// case through the cell's CI exit: an RF image, a descriptor whose accessed bit is clear (CI sets
// it), a live CS cache the descriptor does not produce (a writable one, as a real-mode load leaves
// it: CI reloads CS). The flags it writes are POPF's at CPL0 (IOPL and IF included, NT from the
// image; VIF/VIP are not writable). PC_CI_PARA_HELPER=0 rejects a block it would hand a helper
// cell. (TF is left clear: the bench has no IDT for its trap.)
static void run_para_iret_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,8>;
    for(unsigned descriptor:{0u,1u,2u}) // accessed (native), not accessed, a writable cache (CI)
    for(u32 iopl:{0u,3u})
    for(u32 image:{0x00000002u,0x00243ed5u,0x00000ad7u,0x00007202u,0x00010202u,0x003c7ed7u}) {
        sample oracle{};
        for(unsigned backend:{0u,2u}) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            setenv("PC_CI_PARA_HELPER","0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            std::vector<u8> code(0x90,0x90);
            code[0]=0xcf;                 // IRETD: the block's end
            code[0x40]=0x42;              // INC EDX at 0x140: the return target ran
            code[0x41]=0xeb;code[0x42]=0xfe;
            p2_mmx_bench m;m.prime(code.data(),code.size());
            m.cpu.regs.CS=8;m.cpu.regs.SS=m.cpu.regs.DS=m.cpu.regs.ES=16;
            for(auto &seg:m.cpu.segd)seg.pl=0;
            m.use_supervisor_windows();
            m.cpu.regs.GDTR.base=0x5000;m.cpu.regs.GDTR.limit=0x17;
            m.cpu.set_native_enabled(backend!=0);
            u64 master=0;
            for(unsigned warm=0;warm<4;++warm) {
                // A flat code descriptor at 8 (G, D, P, DPL 0, execute/read), data at 16.
                const u64 code_descriptor=descriptor==1?0x00cf9a000000ffffull:0x00cf9b000000ffffull;
                const u64 data_descriptor=0x00cf93000000ffffull;
                memset(m.mem+0x5000,0,8);memcpy(m.mem+0x5008,&code_descriptor,8);
                memcpy(m.mem+0x5010,&data_descriptor,8);
                auto &cs=m.cpu.segd[SEG_CS]; // what descriptor_cache makes of a flat code segment
                cs.base=0;cs.limit=0xffffffffu;cs.db=true;cs.wr=descriptor==2;cs.ed=false;
                cs.flat=true;cs.flat_write=descriptor==2;cs.valid=true;cs.pl=0;
                m.cpu.regs.EIP=0x100;m.cpu.regs.ESP=0x4000;m.cpu.regs.EDX=0;
                m.cpu.regs.F.unpack(0x0202u|(iopl<<12));
                const u32 frame[3]{0x140,8,image};
                memcpy(m.mem+0x4000,frame,sizeof frame);
                m.cpu.native_mask_refresh();
                master=0;m.cpu.cycles=0;const i64 deadline=128;
                for(unsigned slice=0;slice<64 && master<static_cast<u64>(deadline);++slice) {
                    m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,128,10000);
                    m.cpu.end_virtual_block();
                }
            }
            const sample actual{m.cpu.regs.F.pack(),m.cpu.regs.ESP,m.cpu.regs.EIP,m.cpu.regs.EDX,master,
                m.cpu.segd[SEG_CS].wr+2u*m.cpu.segd[SEG_CS].flat_write,m.mem[0x500d],m.cpu.regs.CS};
            if(!backend) {oracle=actual;continue;}
            ++checks;
            if(actual!=oracle) {
                ++failures;printf("FAIL para iret descriptor=%u iopl=%u image=%08x\n",descriptor,iopl,image);
                for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                    printf(" field=%u expected=%llx actual=%llx\n",n,
                           (unsigned long long)oracle[n],(unsigned long long)actual[n]);
            }
            // Three blocks, all para's: the IRETD, INC EDX, and the JMP $ it falls into.
            ++checks;const auto d=m.cpu.native_debug();
            if(d.para_compiles!=3 || d.compiles!=d.para_compiles || !d.para_entries ||
               m.cpu.native_entry_layout_errors()) {
                ++failures;printf("FAIL para iret coverage descriptor=%u iopl=%u image=%08x para=%llu total=%llu\n",
                    descriptor,iopl,image,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
            }
        }
    }
    x86_test::execution={};for(const char *key:{"PC_CI_PARA","PC_CI_PARA_HELPER"})unsetenv(key);
#else
    ++skipped;
#endif
}


// The cells para lowers to a narrow service or natively instead of a helper cell, at CPL0, against
// the CI: IN/OUT (imm8 and DX ports, every width; the bench's ports answer from the port number
// and log every write), SFENCE, MOV r32,CR0/CR2/CR3/CR4, INVLPG and MOV CR0,r32 (its first TS set
// changes the capability word and ends the block after it). PC_CI_PARA_HELPER=0 rejects a block it
// would hand a helper cell.
static u64 para_port_log;
static u8 para_port_in8(void *, u16 port) { return static_cast<u8>(port * 7 + 0x35); }

static void para_port_out8(void *, u16 port, u8 value) {
    para_port_log = para_port_log * 0x100000001b3ull ^ (static_cast<u64>(port) << 8 | value);
}

static void run_para_narrow_service_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,11>;
    sample oracle{};
    for(unsigned backend:{0u,2u}) {
        x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
        setenv("PC_CI_PARA_HELPER","0",1);
        x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
        x86_test::execution.tiered_compilation=false;
        const u8 body[]{
            0xe4,0x61,                   // IN AL,61h
            0x66,0xe5,0x40,              // IN AX,40h
            0x88,0xc7,                   // MOV BH,AL
            0xec,                        // IN AL,DX
            0x66,0xed,                   // IN AX,DX
            0xed,                        // IN EAX,DX
            0x89,0xc6,                   // MOV ESI,EAX
            0xe6,0x20,                   // OUT 20h,AL
            0x66,0xe7,0x70,              // OUT 70h,AX
            0xee,                        // OUT DX,AL
            0x66,0xef,                   // OUT DX,AX
            0xef,                        // OUT DX,EAX
            0x0f,0xae,0xf8,              // SFENCE
            0x0f,0x20,0xc1,              // MOV ECX,CR0
            0x0f,0x20,0xd5,              // MOV EBP,CR2
            0x0f,0x20,0xdf,              // MOV EDI,CR3
            0x0f,0x20,0xe3,              // MOV EBX,CR4
            0x0f,0x01,0x3c,0x24,         // INVLPG [ESP]
            0x0f,0x01,0x39,              // INVLPG [ECX]
            0x0f,0x20,0xc0,              // MOV EAX,CR0
            0x83,0xc8,0x08,              // OR EAX,8: TS
            0x0f,0x22,0xc0,              // MOV CR0,EAX: the capability word changes once
            0x42,                        // INC EDX: the block ran to its end
            0xeb,0xfe};
        std::vector<u8> code(0x90,0x90);memcpy(code.data(),body,sizeof body);
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size()); // SSE: SFENCE
        m.cpu.in8=m.cpu.bus_access[0].in8=&para_port_in8;
        m.cpu.out8=m.cpu.bus_access[0].out8=&para_port_out8;
        m.cpu.regs.CS=8;m.cpu.regs.SS=m.cpu.regs.DS=m.cpu.regs.ES=16;
        for(auto &seg:m.cpu.segd)seg.pl=0;
        m.use_supervisor_windows();
        m.cpu.regs.CR2=0x12345678u;m.cpu.regs.CR4=0x00000210u;
        m.cpu.set_native_enabled(backend!=0);
        u64 master=0;
        for(unsigned warm=0;warm<4;++warm) {
            m.cpu.regs.EIP=0x100;m.cpu.regs.ESP=0x4000;m.cpu.regs.EDX=0x3f8;m.cpu.regs.EAX=0x89abcdefu;
            m.cpu.regs.EBX=m.cpu.regs.ECX=m.cpu.regs.ESI=m.cpu.regs.EDI=m.cpu.regs.EBP=0;
            m.cpu.regs.F.unpack(0x0ad7u);
            m.cpu.native_mask_refresh();
            para_port_log=0;
            master=0;m.cpu.cycles=0;const i64 deadline=256;
            for(unsigned slice=0;slice<64 && master<static_cast<u64>(deadline);++slice) {
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,256,10000);
                m.cpu.end_virtual_block();
            }
        }
        const sample actual{m.cpu.regs.EAX,m.cpu.regs.EBX,m.cpu.regs.ECX,m.cpu.regs.EDX,m.cpu.regs.ESI,
            m.cpu.regs.EDI,m.cpu.regs.EBP,m.cpu.regs.F.pack(),para_port_log,master,m.cpu.regs.CR0};
        if(!backend) {oracle=actual;continue;}
        ++checks;
        if(actual!=oracle) {
            ++failures;printf("FAIL para narrow services\n");
            for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                printf(" field=%u expected=%llx actual=%llx\n",n,
                       (unsigned long long)oracle[n],(unsigned long long)actual[n]);
        }
        // Five blocks, all para's (INVLPG and MOV to CR end decoded blocks): to INVLPG [ESP],
        // INVLPG [ECX], the CR0 read/OR/write, INC EDX (where the first TS write's block end
        // resumes) with its JMP, and the JMP $ loop.
        ++checks;const auto d=m.cpu.native_debug();
        if(d.para_compiles!=5 || d.compiles!=d.para_compiles || !d.para_entries ||
           m.cpu.native_entry_layout_errors()) {
            ++failures;printf("FAIL para narrow services coverage para=%llu total=%llu\n",
                (unsigned long long)d.para_compiles,(unsigned long long)d.compiles);
        }
    }
    x86_test::execution={};for(const char *key:{"PC_CI_PARA","PC_CI_PARA_HELPER"})unsetenv(key);
#else
    ++skipped;
#endif
}


static void run_para_segment_fault_contract() {
#if defined(EMUSYNE_X64_PARA)
    using sample=std::array<u64,12>;
    for(bool expand_down:{false,true}) {
        sample oracle{};
        for(unsigned backend=0;backend<3;++backend) {
            x86_test::execution.native=backend!=0;setenv("PC_CI_PARA",backend==2?"1":"0",1);
            x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
            x86_test::execution.tiered_compilation=false;
            p2_mmx_bench m;
            const u8 code[]{0x43,0x8b,0x07,0x11,0xd1,0xe9,0,0,0,0,0xeb,0xfe};
            m.prime(code,sizeof(code));m.cpu.set_native_enabled(backend!=0);
            auto &ds=m.cpu.segd[SEG_DS];ds.base=0;ds.limit=expand_down?0x1fff:0xffff;
            ds.ed=expand_down;ds.wr=true;ds.db=true;ds.flat=ds.flat_write=false;
            const u64 descriptor=0x00cffa000000ffffull;
            memcpy(m.mem+0x9000+3*8,&descriptor,8);
            const u64 gate=0x200|(u64{0x1b}<<16)|(u64{0xef}<<40);
            memcpy(m.mem+0xa000+13*8,&gate,8);
            const u8 handler[]{0xba,2,0,0,0,0xeb,0xfe};memcpy(m.mem+0x200,handler,sizeof(handler));
            m.cpu.regs.GDTR.base=0x9000;m.cpu.regs.GDTR.limit=63;
            m.cpu.regs.IDTR.base=0xa000;m.cpu.regs.IDTR.limit=2047;
            m.cpu.native_mask_refresh();
            const auto reset=[&] {
                m.cpu.regs.EIP=0x100;m.cpu.regs.ESP=0x8000;m.cpu.regs.EAX=0x10101010;
                m.cpu.regs.EBX=0x7fffffff;m.cpu.regs.ECX=7;m.cpu.regs.EDX=3;
                m.cpu.regs.EDI=0x3000;m.cpu.regs.F.unpack(3);m.cpu.cycles=0;
            };
            const auto run=[&] {
                u64 master=0;const i64 deadline=128;m.cpu.begin_virtual_block();
                const int reason=X86_FAULT_SETJMP(m.cpu.fault_context());
                if(!reason)m.cpu.run_virtual_block(&master,&deadline,128,10000);
                else if(reason==1)master+=m.cpu.settle_virtual_block_escape(m.cpu.finish_fault_step(),true);
                else {++failures;printf("FAIL para segment unexpected escape=%d\n",reason);}
                m.cpu.end_virtual_block();return master;
            };
            for(unsigned warm=0;warm<4;++warm) {reset();run();}
            const auto before=m.cpu.native_debug();
            ds.limit=expand_down?0x3000:0x2fff;m.cpu.native_mask_refresh();
            reset();const u64 master=run();
            u32 frame[4];memcpy(frame,m.mem+m.cpu.regs.ESP,sizeof(frame));
            sample actual{m.cpu.regs.EAX,m.cpu.regs.EBX,m.cpu.regs.ECX,m.cpu.regs.EDX,
                m.cpu.regs.EIP,m.cpu.regs.ESP,m.cpu.regs.F.pack(),master,frame[0],frame[1],frame[2],frame[3]};
            if(!backend)oracle=actual;
            else {
                ++checks;if(actual!=oracle) {
                    ++failures;printf("FAIL para segment fault ed=%u backend=%u\n",expand_down,backend);
                    for(unsigned n=0;n<actual.size();++n)if(actual[n]!=oracle[n])
                        printf(" field=%u expected=%llx actual=%llx\n",n,
                            (unsigned long long)oracle[n],(unsigned long long)actual[n]);
                }
                if(backend==2) {
                    ++checks;const auto after=m.cpu.native_debug();
                    if(after.para_entries<=before.para_entries || after.indexed_ci_resumes<=before.indexed_ci_resumes ||
                       after.indexed_ci_resume_misses || m.cpu.regs.EBX!=0x80000000 || m.cpu.regs.EDX!=3 || m.cpu.regs.EIP!=0x200) {
                        ++failures;printf("FAIL para segment CI resume ed=%u bx=%x dx=%x\n",expand_down,m.cpu.regs.EBX,m.cpu.regs.EDX);
                    }
                }
            }
        }
    }
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}
