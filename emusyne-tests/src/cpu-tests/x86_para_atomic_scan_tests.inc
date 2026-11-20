#if defined(EMUSYNE_X64_PARA)
static std::array<u64,4> physical_atomic_scan(unsigned kind,unsigned width,u32 dest,u32 source,u32 acc,u64 seed) {
    u64 flags;
#define AS_HW(inst) asm volatile("pushfq; pushq %[seed]; popfq; " inst "; pushfq; popq %[flags]; popfq" \
    : "+b"(dest), "+d"(source), "+a"(acc), [flags] "=&r"(flags) : [seed] "r"(seed) : "cc", "memory")
    if(kind==0) {
        if(width==8){AS_HW("cmpxchgb %%dl,%%bl");}else if(width==16){AS_HW("cmpxchgw %%dx,%%bx");}else{AS_HW("cmpxchgl %%edx,%%ebx");}
    } else if(kind==1) {
        if(width==8){AS_HW("xaddb %%dl,%%bl");}else if(width==16){AS_HW("xaddw %%dx,%%bx");}else{AS_HW("xaddl %%edx,%%ebx");}
    } else if(kind==2) {
        if(width==16){AS_HW("bsfw %%bx,%%dx");}else{AS_HW("bsfl %%ebx,%%edx");}
    } else {
        if(width==16){AS_HW("bsrw %%bx,%%dx");}else{AS_HW("bsrl %%ebx,%%edx");}
    }
#undef AS_HW
    return {dest,source,acc,flags&0xcd5};
}
#endif

static void run_para_atomic_scan_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
    x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    unsigned selected[5]{};const char *selector=getenv("PC_ATOMIC_SCAN_CASE");
    if(selector && std::sscanf(selector,"%u,%u,%u,%u,%u",selected,selected+1,selected+2,selected+3,selected+4)!=5) {
        ++checks;++failures;printf("FAIL invalid PC_ATOMIC_SCAN_CASE\n");return;
    }
    unsigned cases=0;constexpr u32 values[]{0,1,0x80018001,0x7fff7fff,0xffffffff};
    for(unsigned kind=0;kind<4;++kind)for(unsigned width:{8u,16u,32u}) {
    if(kind>=2 && width==8)continue;
    for(unsigned location=0;location<10;++location)for(unsigned source=0;source<8;++source)
    for(unsigned locked=0;locked<(kind<2 && location>=8?2u:1u);++locked) {
        if(selector && (kind!=selected[0] || width!=selected[1] || location!=selected[2] || source!=selected[3] || locked!=selected[4]))continue;
        ++cases;
        const bool memory=location>=8;const u32 address=location==9?0x3fff:0x3001;
        const u32 op=kind==0?0xb0+(width!=8):kind==1?0xc0+(width!=8):kind==2?0xbc:0xbd;
        std::vector<u8> code;if(locked)code.push_back(0xf0);if(width==16)code.push_back(0x66);
        code.insert(code.end(),{0x0f,static_cast<u8>(op),static_cast<u8>((source<<3)|(memory?5:0xc0|location))});
        if(memory)for(unsigned b=0;b<4;++b)code.push_back(address>>(8*b));
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size());
        m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        for(u32 value:values)for(u32 seed:{2u,0xcd7u})for(bool equal:{false,true}) {
            auto &r=m.cpu.regs;u32 *regs[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
            for(unsigned n=0;n<8;++n)*regs[n]=0xa5987621u+n*0x112233u;
            const u32 mask=width==32?UINT32_MAX:(1u<<width)-1;
            auto get=[&](unsigned n){return width==8?(*regs[n&3]>>(n>=4?8:0))&255:*regs[n]&mask;};
            auto put=[&](unsigned n,u32 v){unsigned parent=width==8?n&3:n,shift=width==8&&n>=4?8:0;
                *regs[parent]=(*regs[parent]&~(mask<<shift))|((v&mask)<<shift);};
            put(source,~value);if(!memory)put(location,value);
            std::memset(m.mem+address-1,0xa5,6);std::memcpy(m.mem+address,&value,width/8);
            if(kind==0)put(0,(memory?value:get(location))+(equal?0:1));
            const u32 input=memory?value:get(location),src=get(source),acc=get(0);
            const auto oracle=physical_atomic_scan(kind,width,input,src,acc,seed);
            std::array<u32,8> initial,expected;for(unsigned n=0;n<8;++n)initial[n]=*regs[n];
            if(kind==0){put(0,oracle[2]);if(!memory)put(location,oracle[0]);}
            else if(kind==1){put(source,oracle[1]);if(!memory)put(location,oracle[0]);}
            else put(source,oracle[1]);
            for(unsigned n=0;n<8;++n){expected[n]=*regs[n];*regs[n]=initial[n];}
            r.EIP=0x100;r.F.unpack(seed);m.cpu.cycles=0;m.cpu.native_mask_refresh();
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            bool ok=(r.F.pack()&0xcd5)==oracle[3];
            for(unsigned n=0;n<8;++n)ok&=*regs[n]==expected[n];
            if(memory){u32 actual=0;std::memcpy(&actual,m.mem+address,width/8);
                ok&=actual==((kind<2?oracle[0]:value)&mask) && m.mem[address-1]==0xa5 && m.mem[address+width/8]==0xa5;}
            ++checks;
            if(!ok){++failures;printf("FAIL para atomic/scan kind=%u width=%u location=%u source=%u locked=%u value=%x equal=%u flags=%x/%llx\n",
                kind,width,location,source,locked,value,equal,r.F.pack()&0xcd5,(unsigned long long)oracle[3]);goto atomic_scan_done;}
        }
        {const auto d=m.cpu.native_debug();++checks;
         if(!d.para_entries || d.compiles!=d.para_compiles){++failures;printf("FAIL atomic/scan direct coverage kind=%u width=%u location=%u source=%u locked=%u\n",kind,width,location,source,locked);goto atomic_scan_done;}}
    }}
atomic_scan_done:
    if(!cases){++checks;++failures;printf("FAIL no atomic/scan case selected\n");}
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}

static void run_para_cmpxchg8b_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
    x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    constexpr u64 values[]{0,1,0x8000000100000001ull,0x7fffffff80000000ull,UINT64_MAX};
    for(u32 address:{0x3000u,0x3001u,0x3ffcu})for(bool locked:{false,true}) {
        std::vector<u8> code;if(locked)code.push_back(0xf0);
        code.insert(code.end(),{0x0f,0xc7,0x0d});for(unsigned b=0;b<4;++b)code.push_back(address>>(8*b));
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size());
        m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        for(u64 value:values)for(u64 source:values)for(bool equal:{false,true})for(u64 seed:{2ull,0xcd7ull}) {
            u64 expected=value,flags,compare=value^(equal?0ull:1ull);
            u32 lo=compare,hi=compare>>32;
            asm volatile("pushfq; pushq %[seed]; popfq; cmpxchg8b (%%rsi); pushfq; popq %[flags]; popfq"
                : [dest] "+m"(expected), "+a"(lo), "+d"(hi), [flags] "=&r"(flags)
                : "b"(u32(source)), "c"(u32(source>>32)), "S"(&expected), [seed] "r"(seed) : "cc", "memory");
            auto &r=m.cpu.regs;r.EAX=compare;r.EDX=compare>>32;r.EBX=source;r.ECX=source>>32;
            r.ESP=0x456789ab;r.EBP=0x89abcdef;r.ESI=0x12345678;r.EDI=0x87654321;
            std::memset(m.mem+address-1,0xa5,10);std::memcpy(m.mem+address,&value,8);
            r.EIP=0x100;r.F.unpack(seed);m.cpu.cycles=0;m.cpu.native_mask_refresh();
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            u64 actual;std::memcpy(&actual,m.mem+address,8);++checks;
            if(actual!=expected || r.EAX!=lo || r.EDX!=hi || r.EBX!=u32(source) || r.ECX!=u32(source>>32) ||
               r.ESP!=0x456789ab || r.EBP!=0x89abcdef || r.ESI!=0x12345678 || r.EDI!=0x87654321 ||
               (r.F.pack()&0xcd5)!=(flags&0xcd5) || m.mem[address-1]!=0xa5 || m.mem[address+8]!=0xa5) {
                ++failures;printf("FAIL para cmpxchg8b address=%x lock=%u equal=%u\n",address,locked,equal);goto cmpxchg8b_done;
            }
        }
        {auto d=m.cpu.native_debug();++checks;if(!d.para_entries || d.compiles!=d.para_compiles){++failures;printf("FAIL cmpxchg8b direct coverage\n");goto cmpxchg8b_done;}}
    }
cmpxchg8b_done:
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}
