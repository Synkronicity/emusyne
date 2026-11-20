// Ported from upstream Xbox CPU tests to the Windows PC scheduler/WHP fixture.
// Architectural MSR checks through ordinary EL1 CPU dispatch, never single-step.
// MSRs currently execute via CI even when JIT is enabled for surrounding code.
void prepare_mtrr(PC::core &b) {
    const u64 descriptors[]{0,0x00cf9a000000ffffull,0x00cf92000000ffffull,
        0x00cffa000000ffffull,0x00cff2000000ffffull};
    std::memcpy(b.ram_at(0)+0x4000,descriptors,sizeof descriptors);
    const u8 handler[]{0x8b,0x5c,0x24,4,0x89,0x1d,0,0,0x31,0,
                      0x8b,0x1c,0x24,0x89,0x1d,4,0,0x31,0,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x6000,handler,sizeof handler);
    const u8 write[]{0x45,0x0f,0x30,0x45,0xeb,0xfe};
    const u8 read[]{0x45,0x0f,0x32,0x45,0xeb,0xfe};
    const u8 cpuid[]{0x0f,0xa2,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x19000,write,sizeof write);
    std::memcpy(b.ram_at(0)+0x19100,read,sizeof read);
    std::memcpy(b.ram_at(0)+0x19200,cpuid,sizeof cpuid);
    // Warm a data translation, replace its PTE, then WRMSR and read it again.
    const u8 remap[]{0xa1,0,0,0x30,0,
        0xc7,5,0,0x2c,0,0,7,0x10,0x30,0,
        0xb9,0xff,2,0,0,0xb8,6,8,0,0,0x31,0xd2,0x0f,0x30,
        0x8b,0x1d,0,0,0x30,0,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x19300,remap,sizeof remap);
    // Separate physical pages exercise all eight 4 KiB PAT-index encodings.
    // No conflicting cache-type aliases to the same physical memory.
    for(u32 index=0;index<8;++index) {
        const u32 address=0x302000+index*4096;
        const u32 pte=address|7|((index&3)<<3)|((index&4)<<5);
        const u32 data=0x50607080+index;
        std::memcpy(b.ram_at(0)+0x2000+(address>>12)*4,&pte,4);
        std::memcpy(b.ram_at(0)+address,&data,4);
        u8 code[]{0xa1,0,0,0,0,0x40,0xa3,0,0,0,0,0xeb,0xfe};
        std::memcpy(code+1,&address,4);std::memcpy(code+7,&address,4);
        std::memcpy(b.ram_at(0)+0x19400+index*32,code,sizeof code);
    }
    // Second directory for inactive-context invalidation coverage.
    const u32 second_table=0x9007;
    std::memcpy(b.ram_at(0)+0x8000,&second_table,4);
    std::memcpy(b.ram_at(0)+0x9000,b.ram_at(0)+0x2000,4096);
    const u32 old=0x11111111,new_value=0x22222222;
    std::memcpy(b.ram_at(0)+0x300000,&old,4);
    std::memcpy(b.ram_at(0)+0x301000,&new_value,4);
}

u32 mtrr_test_flushes{}; // Harness-only observer of the cold full-flush callback.
struct mtrr_context { PC::core *board; bool native; u32 checks{},failures{}; };
int mtrr_payload(void *ptr) {
    auto &t=*static_cast<mtrr_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu.pentium.cpu_p3;
    cpu.set_native_enabled(t.native);
    mtrr_test_flushes=0;
    cpu.host_mmu_flush_all=[](void *) { ++mtrr_test_flushes;X86::host_mmu::flush_all(); };
    const auto initial=cpu.regs;
    const auto check=[&](bool value) { ++t.checks;if(!value)++t.failures;return value; };
    const auto setup=[&](u32 entry,bool user=false) {
        cpu.regs=initial;cpu.regs.EIP=entry;cpu.regs.CS=user?0x1b:8;
        cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=user?0x23:0x10;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=14*8-1;
        cpu.regs.EBP=7;cpu.regs.F.unpack(2);cpu.rf_pending_clear=false;
        cpu.halted=false;cpu.shutdown=false;
        for(auto &d:cpu.segd)d.pl=user?3:0;
        const u64 gate=(u64(user?0x1b:8)<<16)|0x00008e0000006000ull;
        std::memcpy(b.ram_at(0)+0x5000+13*8,&gate,8);
        std::memset(b.ram_at(0)+0x310000,0xff,8);
        cpu.native_mask_refresh();
    };
    const auto access=[&](u32 msr,u64 value,bool write,bool valid,bool user=false) {
        const u32 entry=write?0x19000:0x19100;
        setup(entry,user);cpu.regs.ECX=msr;cpu.regs.EAX=u32(value);cpu.regs.EDX=value>>32;
        const auto before=cpu.mtrr;const auto before_pat=cpu.pat;const auto epoch=mtrr_test_flushes;
        run_cycles(b,20'000);
        u32 saved{},error{};std::memcpy(&saved,b.ram_at(0)+0x310000,4);
        std::memcpy(&error,b.ram_at(0)+0x310004,4);
        const bool good=!cpu.shutdown && !cpu.halted &&
            cpu.regs.EBP==(valid?9:8) && saved==(valid?0xffffffff:entry+1) &&
            error==(valid?0xffffffff:0) &&
            (valid || (cpu.mtrr==before && cpu.pat==before_pat && cpu.regs.EAX==u32(value) && cpu.regs.EDX==u32(value>>32))) &&
            ((!valid || !write)?mtrr_test_flushes==epoch:mtrr_test_flushes!=epoch);
        if(!check(good))std::printf("MTRR msr=%x value=%llx write=%u user=%u valid=%u ip=%x saved=%x error=%x retired=%u FAIL\n",
            msr,(unsigned long long)value,write,user,valid,cpu.regs.EIP,saved,error,cpu.regs.EBP);
        return good;
    };
    const auto read=[&](u32 msr,u64 expected) {
        return access(msr,0xdeadbeef12345678ull,false,true) &&
            check((u64(cpu.regs.EDX)<<32|cpu.regs.EAX)==expected);
    };
    setup(0x19200);cpu.regs.EAX=1;run_cycles(b,20'000);
    if(!check((cpu.regs.EDX&(1u<<12)) && (cpu.regs.EDX&(1u<<16))))return 1;
    if(!read(0xfe,0x508) || !access(0xfe,0,true,false))return 1;
    if(!read(0x2ff,0))return 1;
    for(u32 msr=0x200;msr<=0x20f;++msr)if(!read(msr,0))return 1;
    for(u32 msr:X86::mtrr_state::fixed_msr)if(!read(msr,0))return 1;
    // Each variable pair retains its full 36-bit address independently.
    for(u32 n=0;n<8;++n) {
        const u64 base=(u64(n+1)<<32)|0x00600006ull,mask=0x0000000fffe00800ull;
        if(!access(0x200+2*n,base,true,true) || !read(0x200+2*n,base) ||
           !access(0x201+2*n,mask,true,true) || !read(0x201+2*n,mask))return 1;
    }
    for(u32 msr:X86::mtrr_state::fixed_msr) {
        constexpr u64 mixed=0x0605040100060504ull;
        if(!access(msr,mixed,true,true) || !read(msr,mixed))return 1;
        for(u32 byte=0;byte<8;++byte) {
            const u64 bad=(mixed&~(0xffull<<(byte*8)))|(7ull<<(byte*8));
            if(!access(msr,bad,true,false) || !read(msr,mixed))return 1;
        }
    }
    for(u32 type=0;type<256;++type) {
        // Oracle from Intel's encoding table, independent of the implementation predicate.
        const bool valid=type==0 || type==1 || type==4 || type==5 || type==6;
        if(!access(0x200,type,true,valid) || !access(0x250,type,true,valid) ||
           !access(0x2ff,type|0xc00,true,valid))return 1;
    }
    for(u32 bit=0;bit<64;++bit) {
        if((bit>=8 && bit<12) || bit>=36)
            if(!access(0x20e,(1ull<<bit)|6,true,false))return 1;
        if(bit<11 || bit>=36)
            if(!access(0x20f,1ull<<bit,true,false))return 1;
        if(bit==8 || bit==9 || bit>=12)
            if(!access(0x2ff,(1ull<<bit)|6,true,false))return 1;
    }
    for(u32 msr:{0xfdu,0xffu,0x1ffu,0x210u,0x251u,0x257u,0x25au,0x267u,0x270u,0x2feu,0x300u})
        if(!access(msr,0,true,false) || !access(msr,0,false,false))return 1;
    for(u32 msr:{0xfeu,0x200u,0x201u,0x250u,0x2ffu,0x277u})
        if(!access(msr,0,false,false,true) || !access(msr,0,true,false,true))return 1;
    static_assert(!(X86::cpuid_leaf<X86::v80686_p2>(1).edx & (1u<<16)));
    if(!read(0x277,0x0007040600070406ull))return 1;
    // Every encoding in each byte: illegal writes must preserve the entire PAT.
    for(u32 byte=0;byte<8;++byte)for(u32 type=0;type<256;++type) {
        const u64 baseline=0x0007040600070406ull;
        const u64 value=(baseline&~(0xffull<<(8*byte)))|(u64(type)<<(8*byte));
        const bool valid=type==0 || type==1 || type==4 || type==5 || type==6 || type==7;
        const u64 expected=valid?value:cpu.pat.value;
        if(!access(0x277,value,true,valid) || !read(0x277,expected))return 1;
    }
    if(!access(0x277,0x0007010600070106ull,true,true) ||
       !read(0x277,0x0007010600070106ull))return 1;
    for(u32 index=0;index<8;++index) {
        setup(0x19400+index*32,true);run_cycles(b,20'000);
        const u32 address=0x302000+index*4096;
        u32 data{},pte{};std::memcpy(&data,b.ram_at(0)+address,4);
        std::memcpy(&pte,b.ram_at(0)+0x2000+(address>>12)*4,4);
        if(!check(!cpu.shutdown && !cpu.halted && data==0x50607081+index &&
                  pte==(address|0x67|((index&3)<<3)|((index&4)<<5))))return 1;
    }
    // A full flush must revoke inactive cached address spaces too. Build two
    // ordinary read aliases through the real backend, then execute guest WRMSR.
    auto *first_flags=cpu.host_mmu_mapping_flags;
    if(!check(X86::host_mmu::map_page(0x2f0000,0x2f0000,false)))return 1;
    cpu.regs.CR3=0x8000;X86::host_mmu::flush();
    auto *second_flags=cpu.host_mmu_mapping_flags;
    if(!check(X86::host_mmu::map_page(0x2f0000,0x2f0000,false)))return 1;
    if(X86::host_mmu::context_cache_active() && !check(first_flags!=second_flags))return 1;
    cpu.regs.CR3=initial.CR3;X86::host_mmu::flush();
    if(!access(0x2ff,0x806,true,true) || !check(!first_flags[0x2f0] && !second_flags[0x2f0]))return 1;
    // Successful writes serialize even when rewriting the same register value.
    if(!access(0x2ff,0x806,true,true) || !access(0x2ff,0x806,true,true))return 1;
    setup(0x19300);run_cycles(b,100'000);
    if(!check(!cpu.shutdown && !cpu.halted && cpu.regs.EBX==0x22222222)) {
        std::printf("MTRR translation refresh ebx=%08x ip=%08x FAIL\n",cpu.regs.EBX,cpu.regs.EIP);return 1;
    }
    return 0;
}
