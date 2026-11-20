#if defined(EMUSYNE_X64_PARA)
static std::array<u64,2> physical_dshift(bool left,unsigned width,u32 value,u32 source,u32 count,u64 seed) {
    u64 flags;
#define DSHIFT_HW(inst) asm volatile("pushfq; pushq %[seed]; popfq; " inst "; pushfq; popq %[flags]; popfq" \
    : "+a"(value), [flags] "=&r"(flags) : "c"(count), "d"(source), [seed] "r"(seed) : "cc", "memory")
    if(width==16) {if(left){DSHIFT_HW("shldw %%cl,%%dx,%%ax");}else{DSHIFT_HW("shrdw %%cl,%%dx,%%ax");}}
    else {if(left){DSHIFT_HW("shldl %%cl,%%edx,%%eax");}else{DSHIFT_HW("shrdl %%cl,%%edx,%%eax");}}
#undef DSHIFT_HW
    return {value,flags&0xcd5};
}
#endif

static void run_para_dshift_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
    x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    unsigned selected[5]{};const char *selector=getenv("PC_DSHIFT_CASE");
    if(selector && std::sscanf(selector,"%u,%u,%u,%u,%u",selected,selected+1,selected+2,selected+3,selected+4)!=5) {
        ++checks;++failures;printf("FAIL invalid PC_DSHIFT_CASE\n");return;
    }
    unsigned cases=0;
    constexpr u32 values[]{0,1,0x80018001,0x7fff7fff,0xffffffff};
    // form 0 varies all CL bytes; other forms encode distinct immediate owners.
    constexpr u32 immediates[]{0,1,15,16,17,31,32,255};
    for(unsigned width:{16u,32u})for(unsigned left:{0u,1u})
    for(unsigned location=0;location<10;++location)for(unsigned source=0;source<8;++source)
    for(unsigned form=0;form<=std::size(immediates);++form) {
        if(selector && (width!=selected[0] || left!=selected[1] || location!=selected[2] || source!=selected[3] || form!=selected[4]))continue;
        ++cases;
        const bool memory=location>=8;const u32 address=location==9?0x3fff:0x3001;
        const u32 op=(left?0xa4:0xac)+(form==0);
        std::vector<u8> code;if(width==16)code.push_back(0x66);
        code.insert(code.end(),{0x0f,static_cast<u8>(op)});
        code.push_back((source<<3)|(memory?5:0xc0|location));
        if(memory)for(unsigned b=0;b<4;++b)code.push_back(address>>(8*b));
        if(form)code.push_back(immediates[form-1]);
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size());
        m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        for(u32 value:values)for(u32 seed:{2u,0xcd7u})for(unsigned c=0;c<(form?1u:256u);++c) {
            auto &r=m.cpu.regs;u32 *regs[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
            for(unsigned n=0;n<8;++n)*regs[n]=0xa5987621u+n*0x112233u;
            *regs[source]=~value; // complementary source/destination patterns
            if(!memory)*regs[location]=value;
            if(!form)r.ECX=(r.ECX&~255u)|c;
            std::memset(m.mem+address-1,0xa5,6);std::memcpy(m.mem+address,&value,width/8);
            std::array<u32,8> expected;for(unsigned n=0;n<8;++n)expected[n]=*regs[n];
            const u32 input=memory?value:*regs[location],count=form?immediates[form-1]:r.CL;
            const auto oracle=physical_dshift(left,width,input,*regs[source],count,seed);
            const u32 mask=width==32?UINT32_MAX:0xffff;
            if(!memory)expected[location]=(expected[location]&~mask)|u32(oracle[0]&mask);
            r.EIP=0x100;r.F.unpack(seed);m.cpu.cycles=0;m.cpu.native_mask_refresh();
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            bool ok=(r.F.pack()&0xcd5)==oracle[1];
            for(unsigned n=0;n<8;++n)ok&=*regs[n]==expected[n];
            if(memory){u32 actual=0;std::memcpy(&actual,m.mem+address,width/8);
                ok&=actual==(oracle[0]&mask) && m.mem[address-1]==0xa5 && m.mem[address+width/8]==0xa5;}
            ++checks;
            if(!ok){++failures;printf("FAIL para dshift width=%u left=%u location=%u source=%u form=%u count=%u value=%x flags=%x/%llx\n",
                width,left,location,source,form,count,value,r.F.pack()&0xcd5,(unsigned long long)oracle[1]);goto dshift_done;}
        }
        {const auto d=m.cpu.native_debug();++checks;
         if(!d.para_entries || d.compiles!=d.para_compiles){++failures;printf("FAIL dshift direct coverage width=%u left=%u location=%u source=%u form=%u\n",width,left,location,source,form);goto dshift_done;}}
    }
dshift_done:
    if(!cases){++checks;++failures;printf("FAIL no dshift case selected\n");}
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}
