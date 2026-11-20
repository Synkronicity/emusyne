#if defined(EMUSYNE_X64_PARA)
static std::array<u64,2> physical_group2(unsigned sub,unsigned width,u32 value,u32 count,u64 seed) {
    u64 flags;
#define GROUP2_HW(inst) asm volatile("pushfq; pushq %[seed]; popfq; " inst "; pushfq; popq %[flags]; popfq" \
    : "+a"(value), [flags] "=&r"(flags) : "c"(count), [seed] "r"(seed) : "cc", "memory")
#define GROUP2_WIDTH(name) if(width==8){GROUP2_HW(name "b %%cl,%%al");} \
    else if(width==16){GROUP2_HW(name "w %%cl,%%ax");}else{GROUP2_HW(name "l %%cl,%%eax");}
    switch(sub) {
        case 0: GROUP2_WIDTH("rol");break;case 1: GROUP2_WIDTH("ror");break;
        case 2: GROUP2_WIDTH("rcl");break;case 3: GROUP2_WIDTH("rcr");break;
        case 4: case 6: GROUP2_WIDTH("shl");break;case 5: GROUP2_WIDTH("shr");break;
        default: GROUP2_WIDTH("sar");break;
    }
#undef GROUP2_WIDTH
#undef GROUP2_HW
    return {value,flags&0xcd5};
}
#endif

static void run_para_group2_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;
    x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    unsigned selected[4]{};
    const char *selector=getenv("PC_GROUP2_CASE");
    if(selector && std::sscanf(selector,"%u,%u,%u,%u",selected,selected+1,selected+2,selected+3)!=4) {
        ++checks;++failures;printf("FAIL invalid PC_GROUP2_CASE\n");return;
    }
    unsigned cases=0;
    constexpr u32 values[]{0,1,0x80000001,0x7fffffff,0xffffffff};
    for(unsigned width:{8u,16u,32u})for(unsigned sub=0;sub<8;++sub)
    for(unsigned location=0;location<10;++location)for(unsigned form=0;form<3;++form) {
        if(selector && (width!=selected[0] || sub!=selected[1] || location!=selected[2] || form!=selected[3]))continue;
        ++cases;
        const bool memory=location>=8;
        const unsigned op=(form==0?0xd2:form==1?0xd0:0xc0)+(width!=8);
        const u32 address=location==9?0x3fff:0x3001;
        std::vector<u8> code;
        if(width==16)code.push_back(0x66);
        code.push_back(op);
        if(memory) {code.push_back((sub<<3)|5);for(unsigned b=0;b<4;++b)code.push_back(address>>(8*b));}
        else code.push_back(0xc0|(sub<<3)|location);
        if(form==2)code.push_back(width+1);
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        simd_core_bench<v80686_p3> m;m.prime(code.data(),code.size());
        m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
        for(u32 value:values)for(u32 seed:{2u,0xcd7u})for(unsigned c=0;c<(form?1u:256u);++c) {
            auto &r=m.cpu.regs;
            u32 *regs[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
            for(unsigned n=0;n<8;++n)*regs[n]=0xa5987621u+n*0x112233u;
            const unsigned reg=width==8?location&3:location;
            const unsigned shift=width==8 && location>=4?8:0;
            if(!memory)*regs[reg]=value;
            r.ECX=(r.ECX&~255u)|c;
            std::memset(m.mem+address-1,0xa5,6);std::memcpy(m.mem+address,&value,width/8);
            std::array<u32,8> expected;for(unsigned n=0;n<8;++n)expected[n]=*regs[n];
            const u32 input=memory?value:*regs[reg]>>shift;
            const u32 count=form==0?r.CL:form==1?1:width+1;
            const auto oracle=physical_group2(sub,width,input,count,seed);
            const u32 mask=width==32?UINT32_MAX:(1u<<width)-1;
            if(!memory)expected[reg]=(expected[reg]&~(mask<<shift))|(u32(oracle[0]&mask)<<shift);
            r.EIP=0x100;r.F.unpack(seed);m.cpu.cycles=0;m.cpu.native_mask_refresh();
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            bool ok=(r.F.pack()&0xcd5)==oracle[1];
            for(unsigned n=0;n<8;++n)ok&=*regs[n]==expected[n];
            if(memory) {u32 actual=0;std::memcpy(&actual,m.mem+address,width/8);
                ok&=actual==(oracle[0]&mask) && m.mem[address-1]==0xa5 && m.mem[address+width/8]==0xa5;}
            ++checks;
            if(!ok) {++failures;printf("FAIL para group2 width=%u sub=%u location=%u form=%u count=%u value=%x seed=%x flags=%x/%llx\n",
                width,sub,location,form,count,value,seed,r.F.pack()&0xcd5,(unsigned long long)oracle[1]);
                goto group2_done;}
        }
        {const auto d=m.cpu.native_debug();++checks;
         if(!d.para_entries || d.compiles!=d.para_compiles){++failures;printf("FAIL group2 direct coverage width=%u sub=%u location=%u form=%u\n",width,sub,location,form);goto group2_done;}}
    }
group2_done:
    if(!cases){++checks;++failures;printf("FAIL no group2 case selected\n");}
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}
