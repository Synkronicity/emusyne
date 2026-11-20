// Architectural permission matrix across already-warm aperture domains. These
// checks apply to the shared PC CPU/MMU too; the board supplies RAM and BAR1.
struct cpl0_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int cpl0_payload(void *ptr) {
    auto &t=*static_cast<cpl0_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;
    const auto get=[&](u32 a){u32 v;std::memcpy(&v,b.ram_data()+a,4);return v;};
    const auto put=[&](u32 a,u32 v){b.write_memory(0xf0000000+a,v,4);};
    const auto config=[&](u32 a,u32 v){b.write_io(0xcf8,0x80000000|a,4);b.write_io(0xcfc,v,4);};
    const auto check=[&](bool good,const char *name){
        ++t.checks;if(!good){++t.failures;std::printf("CPL0 %s FAIL ip=%08x cr2=%08x data=%08x saved=%08x error=%x\n",
            name,cpu.regs.EIP,cpu.regs.CR2,get(0x300000),get(0x310000),get(0x310004));}
        return good;
    };
    config(0xf018,0x00010100);config(0xf024,0xf3f0f000);
    config(0x10014,0xf0000008);config(0xf004,2);config(0x10004,2);
    const auto state=[&](bool user,bool wp,u32 ip) {
        cpu.regs=initial;cpu.regs.CR0|=wp?0x10000:0;cpu.regs.EIP=ip;
        cpu.regs.CS=user?0x1b:8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=user?0x23:0x10;
        cpu.regs.ESI=0x40000000;cpu.regs.EDI=0x300004;cpu.regs.EDX=0x55667788;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=15*8-1;
        cpu.rf_pending_clear=false;cpu.halted=cpu.shutdown=false;
        for(auto &d:cpu.segd)d.pl=user?3:0;
        const u64 gate=(u64(user?0x1b:8)<<16)|0x00008e0000006000ull;
        std::memcpy(b.ram_data()+0x5000+14*8,&gate,8);
        cpu.native_mask_refresh();
    };
    // Each group keeps the same PTE/PDE and TLB across kernel -> user -> kernel
    // and WP transitions. A writable kernel alias must never leak into user/WP.
    for(bool directory:{false,true})for(u32 flags:{1u,3u,5u,7u,0u}) {
        put(0x1400,0x3000|(directory?flags:7));put(0x3000,0x00300000|(directory?7:flags));
        cpu.physical_decode_changed();
        for(u32 mode:{0u,1u,2u,3u,0u})for(bool write:{false,true}) {
            const bool user=mode&1,wp=mode&2;
            put(0x300000,0x11223344);put(0x310000,0xffffffff);put(0x310004,0xffffffff);
            state(user,wp,write?0x18000:0x19000);
            b.run_cycles(200'000);
            const bool fault=!(flags&1) || (user && !(flags&4)) ||
                (write && !(flags&2) && (user || wp));
            const u32 error=((flags&1)?1:0)|(write?2:0)|(user?4:0);
            bool good=!b.stopped.valid && !cpu.halted && !cpu.shutdown;
            if(fault)good &= cpu.regs.CR2==0x40000000 && get(0x310000)==(write?0x18000u:0x19000u) &&
                           get(0x310004)==error && get(0x300000)==0x11223344;
            else good &= get(0x310000)==0xffffffff &&
                (write?get(0x300000)==0x55667788:cpu.regs.EBX==0x11223344) &&
                // The alias of the view this access ran in: the user R/W pair, or on Windows
                // the supervisor views behind them (host_mmu_projection).
                (cpu.host_mmu_mapping_flags[0x40000]&cpu.host_mmu_alias_bit(write));
            if(!check(good,"warmed permission matrix"))
                std::printf("directory=%u flags=%x user=%u wp=%u write=%u ebx=%08x alias=%02x\n",directory,flags,user,wp,write,
                            cpu.regs.EBX,cpu.host_mmu_mapping_flags[0x40000]);
        }
    }
    put(0x1400,0x3003);put(0x3000,0xf0300003);cpu.physical_decode_changed();
    put(0x300000,0);state(false,true,0x17000);
    const auto before=cpu.native_debug().entries_native;
    b.run_cycles(2'000'000);
    check(get(0x300000)==1000 && get(0x300004)==1000 &&
        (cpu.host_mmu_mapping_flags[0x40000]&cpu.host_mmu_alias_bit(false)) &&
        (cpu.host_mmu_mapping_flags[0x40000]&cpu.host_mmu_alias_bit(true)),"CPL0 hot raw RMW");
    check(!t.native || cpu.native_debug().entries_native>before,"CPL0 native execution");
    // Warm the native owner with one RAM page, then use the same whole-cell
    // REP OUTSB callout on a cold page. The service is outside chained execution;
    // ordinary RAM must be prepared there, not reflected as an unrepresentable
    // raw access. All transfers and the final REP registers must still retire.
    put(0x1400,0x3007);put(0x3000,0xf0300007);cpu.physical_decode_changed();
    state(false,true,0x1f000);cpu.regs.ESI=0x300000;cpu.regs.EDX=0x80;
    b.run_cycles(500'000);
    const auto reflects=cpu.native_checked_memory_bails;
    state(false,true,0x1f000);cpu.regs.ESI=0x40000000;cpu.regs.EDX=0x80;
    b.run_cycles(500'000);
    check(cpu.regs.EAX==0x12345678 && cpu.regs.ECX==0 && cpu.regs.ESI==0x40000080 &&
          !b.stopped.valid,"cold CPL0 REP OUTSB callout retirement");
    check(!t.native || cpu.native_checked_memory_bails==reflects,
          "whole-cell RAM callout does not reflect");
    // A write fault on a decoded code page installs an exact-CI retry alias.
    // That alias needs the same PTE dependency as an ordinary RAM mapping:
    // rewriting the PTE and reloading CR3 must move the next store to the new page.
    put(0x3000,0xf001a007);cpu.physical_decode_changed();
    state(false,true,0x1a000);b.run_cycles(100'000);
    state(false,true,0x18000);cpu.regs.EDX=0x11223344;b.run_cycles(100'000);
    check(get(0x1a000)==0x11223344 && (cpu.host_mmu_mapping_flags[0x40000]&cpu.host_mmu_alias_bit(true)),
          "code-page retry alias established");
    put(0x320000,0x88776655);
    state(false,true,0x20000);b.run_cycles(100'000);
    check(get(0x1a000)==0x11223344 && get(0x320000)==0x55667788 && !b.stopped.valid,
          "code-page retry alias follows PTE edit and CR3 reload");
    // The same POPFD owner can select different IOPL values on later entries.
    // A warmed successor must keep the correct mode and exact fault owner when
    // a subsequent raw memory instruction first reaches MMIO.
    config(0xf020,0xfd00fd00);config(0x10010,0xfd000000);
    put(0x1400,0x3007);put(0x3000,0xf0300007);put(0x3004,0xfd000003);
    cpu.physical_decode_changed();put(0x300000,0x11223344);
    state(false,true,0x21000);cpu.regs.EDX=2;b.run_cycles(100'000);
    check(cpu.regs.EBX==0x11223344 && cpu.regs.F.IOPL==0 && !b.stopped.valid,
          "warm POPFD successor at IOPL0");
    state(false,true,0x21000);cpu.regs.EDX=0x3002;cpu.regs.ESI=0x40001000;
    b.run_cycles(100'000);
    check(cpu.regs.EBX==0x02a000a3 && cpu.regs.F.IOPL==3 && !b.stopped.valid,
          "changed IOPL successor retains MMIO fault owner");
    // Populate SLOW with a native target reached through an ordinary branch.
    // Re-enter the same CS/address space at another IOPL, then first touch MMIO
    // in that target. CS and permission capabilities alone cannot identify it.
    state(false,true,0x22007);cpu.regs.ECX=100;cpu.regs.F.IOPL=3;
    cpu.native_mask_refresh();b.run_cycles(100'000);
    state(false,true,0x22007);cpu.regs.ECX=100;b.run_cycles(100'000);
    check(cpu.regs.EBX==0x11223344 && cpu.regs.EAX==0x76543210 && !b.stopped.valid,
          "warm SLOW directory at IOPL0");
    state(false,true,0x22007);cpu.regs.ECX=100;cpu.regs.F.IOPL=3;
    cpu.regs.ESI=0x40001000;cpu.native_mask_refresh();
    b.run_cycles(100'000);
    check(cpu.regs.EBX==0x02a000a3 && cpu.regs.F.IOPL==3 && cpu.regs.EAX==0x76543210 &&
          !b.stopped.valid,"SLOW directory distinguishes IOPL MMIO fault owner");
    // Real MOV CR0 must change the view before the immediately following store.
    // Source code and output remain user R/W; target is supervisor read-only.
    put(0x3000,0xf0300001);cpu.physical_decode_changed();
    put(0x300000,0x11223344);put(0x310000,0xffffffff);put(0x310004,0xffffffff);
    state(false,false,0x1c000);b.run_cycles(200'000);
    check(get(0x300000)==0x55667788 && get(0x310000)==0x1c00d && get(0x310004)==3 &&
        (cpu.regs.CR0&0x10000) && cpu.regs.CR2==0x40000000,"MOV CR0 WP revokes warm write");
    // Disable WP in guest code, allowing that same read-only target again.
    put(0x300000,0x11223344);state(false,true,0x1c100);b.run_cycles(200'000);
    check(get(0x300000)==0x55667788 && !(cpu.regs.CR0&0x10000),"MOV CR0 WP release");
    // INVLPG is architectural, not local to the currently selected permission
    // aperture. Warm all three views, then invalidate from supervisor WP mode.
    put(0x1400,0x3007);put(0x3000,0xf0300007);cpu.physical_decode_changed();
    std::array<u8 *,3> views{};
    for(u32 n=0;n<3;++n) {
        state(n==0,n==1,0x19000);b.run_cycles(100'000);
        views[n]=cpu.host_mmu_mapping_flags;
        check(views[n][0x40000]&cpu.host_mmu_alias_bit(false),"warm INVLPG permission view");
    }
    state(false,true,0x1e000);b.run_cycles(100'000);
    check(!views[0][0x40000] && !views[1][0x40000] && !views[2][0x40000],
          "INVLPG revokes every permission view");
    // Real privilege changes: IRETD to CPL3, #PF/INT back to CPL0 on a
    // TSS-provided stack, and IRETD back to the user. No harness refresh occurs
    // between these guest instructions.
    put(0x1400,0x3007);put(0x3000,0xf0300003);cpu.physical_decode_changed();
    put(0x300000,0x11223344);put(0x310000,0xffffffff);put(0x310004,0xffffffff);
    state(false,false,0x1d000);cpu.regs.GDTR.limit=0x2f;
    b.run_cycles(500'000);
    check(get(0x310000)==0x1d100 && get(0x310004)==5 && cpu.regs.CR2==0x40000000 &&
          cpu.regs.CS==8,"IRETD user cannot consume warm supervisor mapping");
    put(0x3000,0xf0300007);cpu.physical_decode_changed();
    // LTR is repeated, so return the descriptor from busy to available.
    b.write_memory(0xf000402d,0x89,1);
    put(0x310000,0xffffffff);put(0x310004,0xffffffff);
    state(false,false,0x1d000);cpu.regs.GDTR.limit=0x2f;cpu.regs.IDTR.limit=0x407;
    b.run_cycles(500'000);
    check(cpu.regs.CS==0x1b && cpu.regs.EBX==0x55667788 && cpu.regs.ECX==0x12345678 &&
          get(0x300000)==0x12345678 && get(0x310000)==0xffffffff,
          "INT TSS stack and IRETD return select permission views");
    check(!b.stopped.valid,"no board stop");
    return 0;
}

void prepare_cpl0(XBOX::core &b) {
    prepare_bar1(b);
    const u8 outs[]{0xbd,32,0,0,0,0xb9,4,0,0,0,0xf3,0x6e,0x4d,0x75,0xf6,
                    0xb8,0x78,0x56,0x34,0x12,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1f000,outs,sizeof outs);
    const u8 remap_code[]{0xc7,0x05,0,0x30,0,0,7,0,0x32,0xf0,
        0x0f,0x20,0xd8,0x0f,0x22,0xd8,0x89,0x16,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x20000,remap_code,sizeof remap_code);
    const u8 iopl[]{0x52,0x9d,0x8b,0x1e,0xeb,0xfe}; // PUSH EDX; POPFD; MOV EBX,[ESI]
    std::memcpy(b.ram_data()+0x21000,iopl,sizeof iopl);
    const u8 slow_entry[]{0x52,0x9d,0xb9,100,0,0,0,0xe9,0xf4,0,0,0};
    const u8 slow_target[]{0x8b,0x1e,0x49,0x75,0xfb,0xb8,0x10,0x32,0x54,0x76,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x22000,slow_entry,sizeof slow_entry);
    std::memcpy(b.ram_data()+0x22100,slow_target,sizeof slow_target);
    const u8 enable[]{0x89,0x16,0x0f,0x20,0xc0,0x0d,0,0,1,0,0x0f,0x22,0xc0,0x89,0x16,0xeb,0xfe};
    const u8 invlpg[]{0x0f,0x01,0x3e,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1e000,invlpg,sizeof invlpg);
    const u8 disable[]{0x0f,0x20,0xc0,0x25,0xff,0xff,0xfe,0xff,0x0f,0x22,0xc0,0x89,0x16,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1c000,enable,sizeof enable);
    std::memcpy(b.ram_data()+0x1c100,disable,sizeof disable);
    const u64 tss=0x0000890070000067ull, gate=(u64(8)<<16)|0x0001ee000000d200ull;
    std::memcpy(b.ram_data()+0x4028,&tss,8);
    std::memcpy(b.ram_data()+0x5000+0x80*8,&gate,8);
    const u32 esp0=0x90000,ss0=0x10;
    std::memcpy(b.ram_data()+0x7004,&esp0,4);std::memcpy(b.ram_data()+0x7008,&ss0,4);
    const u8 enter[]{0xb8,0x28,0,0,0,0x0f,0,0xd8,0x89,0x16,0xb8,0x23,0,0,0,0x8e,0xd8,0x8e,0xc0,
        0x6a,0x23,0x68,0,0,8,0,0x6a,2,0x6a,0x1b,0x68,0,0xd1,1,0,0xcf};
    const u8 user[]{0x8b,0x1e,0xcd,0x80,0x8b,0x0e,0xeb,0xfe};
    const u8 handler[]{0xc7,6,0x78,0x56,0x34,0x12,0xcf};
    std::memcpy(b.ram_data()+0x1d000,enter,sizeof enter);
    std::memcpy(b.ram_data()+0x1d100,user,sizeof user);
    std::memcpy(b.ram_data()+0x1d200,handler,sizeof handler);
}
