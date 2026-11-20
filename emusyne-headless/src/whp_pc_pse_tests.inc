// Ported from upstream Xbox CPU tests to the Windows PC scheduler/WHP fixture.
// Architectural large-page tests through ordinary CI/JIT EL1 dispatch.
void prepare_pse(PC::core &b) {
    prepare_mtrr(b); // shared flat descriptors and scratch RAM
    // Preserve the interrupted accumulator while recording the exception frame,
    // so RMW recovery checks observe the guest state rather than handler scratch.
    const u8 handler[]{0xa3,8,0,0x31,0,
                      0x8b,0x44,0x24,4,0xa3,0,0,0x31,0,
                      0x8b,0x04,0x24,0xa3,4,0,0x31,0,
                      0xa1,8,0,0x31,0,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x6000,handler,sizeof handler);
    // All Group 2 widths/subops, immediate and CL counts which mask to zero.
    // Keep distinct immutable code identities for warm permission-recheck runs.
    unsigned group2_index=0;
    for(unsigned width:{8u,16u,32u})for(unsigned sub=0;sub<8;++sub)
    for(bool variable:{false,true})for(unsigned count:{0u,32u}) {
        u8 code[16]{};unsigned n=0;code[n++]=0x45;
        if(width==16)code[n++]=0x66;
        code[n++]=(variable?0xd2:0xc0)+(width!=8);code[n++]=(sub<<3)|6;
        if(!variable)code[n++]=count;
        code[n++]=0x45;code[n++]=0xeb;code[n++]=0xfe;
        std::memcpy(b.ram_at(0)+0x20000+group2_index++*32,code,n);
    }
    unsigned dshift_index=0;
    for(unsigned width:{16u,32u})for(bool left:{false,true})
    for(bool variable:{false,true})for(unsigned count:{0u,32u}) {
        u8 code[16]{};unsigned n=0;code[n++]=0x45;
        if(width==16)code[n++]=0x66;
        code[n++]=0x0f;code[n++]=(left?0xa4:0xac)+variable;code[n++]=0x16; // [ESI],EDX
        if(!variable)code[n++]=count;
        code[n++]=0x45;code[n++]=0xeb;code[n++]=0xfe;
        std::memcpy(b.ram_at(0)+0x22000+dshift_index++*32,code,n);
    }
    unsigned atomic_index=0;
    for(unsigned kind=0;kind<3;++kind)for(unsigned width:{8u,16u,32u})for(bool locked:{false,true}) {
        u8 code[16]{};unsigned n=0;code[n++]=0x45;
        if(locked)code[n++]=0xf0;if(width==16)code[n++]=0x66;
        code[n++]=0x0f;code[n++]=(kind==2?0xc0:0xb0)+(width!=8);code[n++]=0x16;
        code[n++]=0x45;code[n++]=0xeb;code[n++]=0xfe;
        std::memcpy(b.ram_at(0)+0x23000+atomic_index++*32,code,n);
    }
    unsigned cmp8_index=0;
    for(bool equal:{false,true})for(bool locked:{false,true}) {
        u8 code[12]{};unsigned n=0;code[n++]=0x45;
        if(locked)code[n++]=0xf0;
        code[n++]=0x0f;code[n++]=0xc7;code[n++]=0x0e;
        code[n++]=0x45;code[n++]=0xeb;code[n++]=0xfe;
        std::memcpy(b.ram_at(0)+0x24000+cmp8_index++*32,code,n);
    }
    const u8 reload[]{0x0f,0x20,0xd8,0x0f,0x22,0xd8,0x89,0xf8,0x0f,0x22,0xe0,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x1f000,reload,sizeof reload);
    for(bool write:{false,true}) {
        const u8 code[]{0x45,0x8b,0x1e,0x45,0xeb,0xfe};
        const u8 store[]{0x45,0x89,0x16,0x45,0xeb,0xfe};
        for(u32 base:{0u,0x400000u})
            std::memcpy(b.ram_at(0)+base+0x1c000+write*256,write?store:code,sizeof code);
    }
    const u8 hot[]{0xb9,0x10,0x27,0,0,0xff,0x06,0x49,0x75,0xfb,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x41c800,hot,sizeof hot);
    const u8 remap[]{0x8b,0x06,0x8b,0x1a,0x89,0x3d,0,0x14,0,0,
                     0x0f,0x01,0x3e,0x8b,0x1a,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x1d000,remap,sizeof remap);
    const u8 reload_remap[]{0x8b,0x06,0x8b,0x1a,0x89,0x3d,0,0x14,0,0,
        0x0f,0x20,0xd8,0x0f,0x22,0xd8,0x8b,0x1a,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x1d100,reload_remap,sizeof reload_remap);
    const u8 toggle[]{0x8b,0x1e,0x0f,0x20,0xe0,0x83,0xf0,0x10,
                      0x0f,0x22,0xe0,0x8b,0x16,0xeb,0xfe};
    std::memcpy(b.ram_at(0)+0x1e000,toggle,sizeof toggle);
}

struct pse_context { PC::core *board; bool native; u32 checks{},failures{}; };
int pse_payload(void *ptr) {
    auto &t=*static_cast<pse_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu.pentium.cpu_p3;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;
    const auto check=[&](bool good,const char *name) {
        ++t.checks;
        if(!good) { ++t.failures;std::printf("PSE %s ip=%08x cr2=%08x ebx=%08x ebp=%u FAIL\n",
            name,cpu.regs.EIP,cpu.regs.CR2,cpu.regs.EBX,cpu.regs.EBP); }
        return good;
    };
    const auto put=[&](u32 a,u32 v) { put32(b,a,v); };
    const auto get=[&](u32 a) { u32 v;std::memcpy(&v,b.ram_at(0)+a,4);return v; };
    const auto context=[&](bool user,u32 entry,bool wp) {
        cpu.regs=initial;cpu.regs.CR0=0x80000001u|(wp?0x10000:0);
        cpu.regs.CR4=0x610;cpu.regs.EIP=entry;cpu.regs.EBP=7;
        cpu.regs.CS=user?0x1b:8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=user?0x23:0x10;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=15*8-1;
        cpu.regs.F.unpack(2);cpu.rf_pending_clear=false;cpu.halted=cpu.shutdown=false;
        for(auto &d:cpu.segd) { d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=user?3:0; }
        const u64 gate=(u64(user?0x1b:8)<<16)|0x00008e0000006000ull;
        std::memcpy(b.ram_at(0)+0x5000+14*8,&gate,8);
        put(0x310000,0xffffffff);put(0x310004,0xffffffff);
        cpu.native_mask_refresh();
    };
    const auto setup=[&](u32 pde,bool user=false,bool wp=false,u32 entry=0x1c000,u32 cr4=0x610,u32 code_pde=0x400087) {
        X86::host_mmu::flush_all();
        put(0x1400,pde);put(0x1804,code_pde); // high code alias
        context(false,0x1f000,false);cpu.regs.EDI=cr4;
        run_cycles(b,20'000); // actual MOV CR3/CR4 clears CPU translation state
        const bool cr4_written=cpu.regs.CR4==cr4 && !cpu.halted && !cpu.shutdown;
        context(user,entry,wp);cpu.regs.CR4=cr4;
        return check(cr4_written,"setup CR4");
    };
    const auto access=[&](u32 flags,bool user,bool wp,bool write,u32 offset=0x123456,bool high=false) {
        const u32 entry=(high?0x80400000:0)+0x1c000+write*256;
        const u32 pde=0x400080|flags;
        if(!setup(pde,user,wp,entry))return false;
        put(0x400000+offset,0x12345678);
        cpu.regs.ESI=0x40000000+offset;cpu.regs.EDX=0x89abcdef;cpu.regs.EBX=0x76543210;
        run_cycles(b,300'000);
        const bool present=flags&1,reserved=present && (flags&0x3fe000);
        const bool fault=!present || reserved || (user && !(flags&4)) ||
            (write && !(flags&2) && (user || wp));
        const u32 error=(present?1:0)|(write?2:0)|(user?4:0)|(reserved?8:0);
        bool good=!cpu.halted && !cpu.shutdown && cpu.regs.EBP==(fault?8:9) &&
            get(0x310000)==(fault?entry+1:0xffffffff) &&
            get(0x310004)==(fault?error:0xffffffff);
        if(fault)good &= cpu.regs.CR2==0x40000000+offset && get(0x400000+offset)==0x12345678;
        else good &= get(0x400000+offset)==(write?0x89abcdef:0x12345678) &&
            (write || cpu.regs.EBX==0x12345678) &&
            (get(0x1400)&0x60)==(write?0x60:0x20);
        if(!check(good,"access"))std::printf("flags=%x user=%u wp=%u write=%u offset=%x high=%u saved=%x err=%x\n",
            flags,user,wp,write,offset,high,get(0x310000),get(0x310004));
        return good;
    };
    for(u32 flags=0;flags<8;++flags)for(bool user:{false,true})
        for(bool wp:{false,true})for(bool write:{false,true})
            if(!access(flags,user,wp,write))return 1;
    for(u32 bit=13;bit<22;++bit)for(bool write:{false,true})
        if(!access(7|(1u<<bit),true,true,write))return 1;
    const u64 native_before=cpu.native_debug().entries_native;
    for(u32 offset:{0u,0xfffu,0x1000u,0x1fffffu,0x200000u,0x3ffffcu})
        for(bool write:{false,true})if(!access(0x1007,true,true,write,offset,true))return 1;
    if(t.native && !check(cpu.native_debug().entries_native>native_before,"native large fetch/data"))return 1;
    if(!setup(0x400087,true,true,0x8041c800))return 1;
    put(0x401000,0);cpu.regs.ESI=0x40001000;
    const u64 hot_before=cpu.native_debug().entries_native;
    run_cycles(b,8'000'000);
    if(!check(!cpu.halted && !cpu.shutdown && get(0x401000)==10000 &&
        (!t.native || cpu.native_debug().entries_native>hot_before),"hot large-page RMW"))return 1;
    unsigned group2_index=0;
    for(unsigned width:{8u,16u,32u})for(unsigned sub=0;sub<8;++sub)
    for(bool variable:{false,true})for(unsigned count:{0u,32u}) {
        const u32 entry=0x20000+group2_index++*32;
        for(bool readonly:{false,true}) {
            if(!setup(readonly?0x400085:0x400087,true,true,entry))return 1;
            put(0x401000,0x817f1234);cpu.regs.ESI=0x40001000;cpu.regs.ECX=count;
            run_cycles(b,100'000);
            const bool good=!cpu.halted && !cpu.shutdown && get(0x401000)==0x817f1234 &&
                cpu.regs.EBP==(readonly?8u:9u) &&
                get(0x310000)==(readonly?entry+1:0xffffffff) &&
                get(0x310004)==(readonly?7u:0xffffffff) &&
                (!readonly || cpu.regs.CR2==0x40001000);
            if(!check(good,"zero-count Group 2 write permission")) {
                std::printf("width=%u sub=%u variable=%u count=%u readonly=%u saved=%x error=%x\n",
                    width,sub,variable,count,readonly,get(0x310000),get(0x310004));return 1;
            }
        }
    }
    unsigned dshift_index=0;
    for(unsigned width:{16u,32u})for(bool left:{false,true})
    for(bool variable:{false,true})for(unsigned count:{0u,32u}) {
        const u32 entry=0x22000+dshift_index++*32;
        for(bool readonly:{false,true}) {
            if(!setup(readonly?0x400085:0x400087,true,true,entry))return 1;
            put(0x401000,0x817f1234);cpu.regs.ESI=0x40001000;cpu.regs.ECX=count;cpu.regs.EDX=0xfedc9876;
            run_cycles(b,100'000);
            const bool good=!cpu.halted && !cpu.shutdown && get(0x401000)==0x817f1234 &&
                cpu.regs.EBP==(readonly?8u:9u) &&
                get(0x310000)==(readonly?entry+1:0xffffffff) &&
                get(0x310004)==(readonly?7u:0xffffffff) &&
                (!readonly || cpu.regs.CR2==0x40001000);
            if(!check(good,"zero-count double-shift write permission")) {
                std::printf("width=%u left=%u variable=%u count=%u readonly=%u saved=%x error=%x\n",
                    width,left,variable,count,readonly,get(0x310000),get(0x310004));return 1;
            }
        }
    }
    unsigned atomic_index=0;
    for(unsigned kind=0;kind<3;++kind)for(unsigned width:{8u,16u,32u})for(bool locked:{false,true}) {
        const u32 entry=0x23000+atomic_index++*32,mask=width==32?0xffffffffu:(1u<<width)-1;
        const u32 seed=0x817f1234,source=0xfedc9876;
        const u32 acc=(0x9abcdef0&~mask)|((seed^(kind==1?1u:0u))&mask);
        for(bool readonly:{false,true}) {
            if(!setup(readonly?0x400085:0x400087,true,true,entry))return 1;
            put(0x401000,seed);cpu.regs.ESI=0x40001000;cpu.regs.EAX=acc;cpu.regs.EDX=source;
            run_cycles(b,100'000);
            const u32 result=readonly || kind==1?seed:(seed&~mask)|((kind==0?source:seed+source)&mask);
            const u32 expect_acc=!readonly && kind==1?(acc&~mask)|(seed&mask):acc;
            const u32 expect_src=!readonly && kind==2?(source&~mask)|(seed&mask):source;
            const bool good=!cpu.halted && !cpu.shutdown && get(0x401000)==result &&
                cpu.regs.EAX==expect_acc && cpu.regs.EDX==expect_src && cpu.regs.EBP==(readonly?8u:9u) &&
                get(0x310000)==(readonly?entry+1:0xffffffff) && get(0x310004)==(readonly?7u:0xffffffff) &&
                (!readonly || cpu.regs.CR2==0x40001000);
            if(!check(good,"CMPXCHG/XADD write permission and precise recovery")) {
                std::printf("kind=%u width=%u locked=%u readonly=%u saved=%x error=%x\n",
                    kind,width,locked,readonly,get(0x310000),get(0x310004));return 1;
            }
        }
    }
    unsigned cmp8_index=0;
    for(bool equal:{false,true})for(bool locked:{false,true}) {
        const u32 entry=0x24000+cmp8_index++*32;
        const u32 lo=0x817f1234,hi=0x12345678,src_lo=0xfedc9876,src_hi=0x76543210;
        const u32 acc_lo=lo^(equal?0u:1u);
        for(bool readonly:{false,true}) {
            if(!setup(readonly?0x400085:0x400087,true,true,entry))return 1;
            put(0x401000,lo);put(0x401004,hi);cpu.regs.ESI=0x40001000;
            cpu.regs.EAX=acc_lo;cpu.regs.EDX=hi;cpu.regs.EBX=src_lo;cpu.regs.ECX=src_hi;
            run_cycles(b,100'000);
            const bool written=!readonly && equal;
            const bool good=!cpu.halted && !cpu.shutdown &&
                get(0x401000)==(written?src_lo:lo) && get(0x401004)==(written?src_hi:hi) &&
                cpu.regs.EAX==(readonly?acc_lo:lo) && cpu.regs.EDX==hi &&
                cpu.regs.EBX==src_lo && cpu.regs.ECX==src_hi && cpu.regs.EBP==(readonly?8u:9u) &&
                get(0x310000)==(readonly?entry+1:0xffffffff) && get(0x310004)==(readonly?7u:0xffffffff) &&
                (!readonly || cpu.regs.CR2==0x40001000);
            if(!check(good,"CMPXCHG8B write permission and precise recovery")) {
                std::printf("equal=%u locked=%u readonly=%u saved=%x error=%x\n",
                    equal,locked,readonly,get(0x310000),get(0x310004));return 1;
            }
        }
    }
    // Faulting instruction fetches must report the target, before INC EBP retires.
    for(u32 flags:{0u,3u,0x2007u}) {
        // Install before guest MOV CR3, so no previously cached code translation
        // can legally retain the old permissions.
        if(!setup(0x400087,true,false,0x8041c000,0x610,0x400080|flags))return 1;
        run_cycles(b,100'000);
        const u32 error=!flags?4:flags==3?5:13;
        if(!check(!cpu.halted && !cpu.shutdown && cpu.regs.EBP==7 &&
            cpu.regs.CR2==0x8041c000 && get(0x310000)==0x8041c000 && get(0x310004)==error,
            "large instruction fetch fault"))return 1;
    }
    // The same cached-owner permission rule applies to ordinary 4 KiB code.
    for(u32 flags:{0u,3u}) {
        put(0x2070,0x1c000|flags);
        if(!setup(0x400087,true,false,0x1c000))return 1;
        run_cycles(b,100'000);
        if(!check(!cpu.halted && !cpu.shutdown && cpu.regs.EBP==7 &&
            cpu.regs.CR2==0x1c000 && get(0x310000)==0x1c000 &&
            get(0x310004)==(flags?5u:4u),"4 KiB cached fetch permission"))return 1;
    }
    put(0x2070,0x1c007);
    for(bool write:{false,true}) {
        if(!setup(0x400087,true,true,0x1c000+write*256))return 1;
        put(0x1404,0x800087);put(0x7fffff,0x11223344);
        cpu.regs.ESI=0x403fffff;cpu.regs.EDX=0x89abcdef;run_cycles(b,100'000);
        if(!check(!cpu.halted && !cpu.shutdown &&
            (write?get(0x7fffff)==0x89abcdef:cpu.regs.EBX==0x11223344) &&
            (get(0x1400)&0x60)==(write?0x60:0x20) &&
            (get(0x1404)&0x60)==(write?0x60:0x20),"4 MiB boundary"))return 1;
        put(0x1404,0);
    }
    // Host-assisted EL1 walk uses the same leaf and reports full #PF error bits.
    if(!setup(0x402087,true))return 1;
    const auto reserved_read=cpu.el1_prepare_read_page(0x40012345);
    if(!check(!reserved_read.mapped && reserved_read.fault_error==13,"EL1 reserved fault"))return 1;
    if(!setup(0x401087,true))return 1;
    const auto valid_read=cpu.el1_prepare_read_page(0x40012345);
    if(!check(valid_read.mapped && valid_read.physical_page==0x412000 &&
        get(0x1400)==0x4010a7,"EL1 large A-bit"))return 1;
    // Passive translation and retention metadata do not access a fictitious PTE.
    if(!setup(0x401087))return 1;
    for(u32 offset:{0u,0xfffu,0x1fffffu,0x3fffffu}) {
        u32 physical=0;X86::host_mmu_page_state state{};
        const u32 before=get(0x1400);
        if(!check(cpu.peek_translate(0x40000000+offset,physical) && physical==0x400000+offset &&
            cpu.host_mmu_probe_page(0x40000000+offset,state) &&
            state.physical_page==((0x400000+offset)&~0xfffu) &&
            state.pte_address==0x1400 && state.table_page==0x1000 && get(0x1400)==before,
            "passive large leaf"))return 1;
    }
    // One INVLPG must discard another 4 KiB piece of the same old large mapping,
    // even when the PDE has already changed between large and small formats.
    for(bool cr3:{false,true})for(u32 mode=0;mode<3;++mode) {
        if(!setup(mode==2?0x3007:0x400087,false,false,cr3?0x1d100:0x1d000))return 1;
        put(0x3004,mode==2?0x401007:0x801007);put(0x3008,mode==2?0x402007:0x802007);
        put(0x401000,0x11111111);put(0x402000,0x11111111);
        put(0x801000,0x22222222);put(0x802000,0x22222222);
        cpu.regs.ESI=0x40001000;cpu.regs.EDX=0x40002000;
        cpu.regs.EDI=mode==1?0x3007:0x800087;run_cycles(b,100'000);
        if(!check(!cpu.halted && !cpu.shutdown && cpu.regs.EBX==0x22222222,cr3?"CR3 remap":"INVLPG remap"))return 1;
    }
    for(bool initially_large:{false,true}) {
        if(!setup(0x400087,false,false,0x1e000,initially_large?0x610:0x600))return 1;
        put(0x40008c,0x900007);put(0x900456,0x11111111);put(0x423456,0x22222222);
        cpu.regs.ESI=0x40023456;run_cycles(b,100'000);
        if(!check(!cpu.halted && !cpu.shutdown &&
            cpu.regs.EBX==(initially_large?0x22222222:0x11111111) &&
            cpu.regs.EDX==(initially_large?0x11111111:0x22222222),"PSE toggle"))return 1;
    }
    return 0;
}
