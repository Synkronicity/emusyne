// Shared backing, demand mapping and invalidation through ordinary EL1 CI/JIT.
void prepare_bar1(XBOX::core &b) {
    prepare_mtrr(b); // flat descriptors and exception-reporting handler
    const u64 gate=(u64(0x1b)<<16)|0x00008e0000006000ull;
    std::memcpy(b.ram_data()+0x5000+14*8,&gate,8);
    const auto put=[&](u32 a,u32 v){std::memcpy(b.ram_data()+a,&v,4);};
    put(0x1400,0x3007);
    put(0x3000,0xf0300007);put(0x3004,0xf0301007);
    put(0x3008,0xf001a007);put(0x300c,0xf0002007);
    const u8 hot[]{0xb9,0xe8,3,0,0,0xff,0x06,0x8b,0x06,0x89,0x07,0x49,0x75,0xf7,0xeb,0xfe};
    const u8 store[]{0x89,0x16,0xeb,0xfe};
    const u8 read[]{0x8b,0x1e,0xeb,0xfe};
    const u8 target[]{0xb8,0x44,0x33,0x22,0x11,0x89,0x07,0xeb,0xf7};
    const u8 invalidate[]{0x89,0x16,0x0f,0x01,0x3f,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x17000,hot,sizeof hot);
    std::memcpy(b.ram_data()+0x18000,store,sizeof store);
    std::memcpy(b.ram_data()+0x19000,read,sizeof read);
    std::memcpy(b.ram_data()+0x1a000,target,sizeof target);
    std::memcpy(b.ram_data()+0x1b000,invalidate,sizeof invalidate);
    // Hot loop: select RDI tile limits, read two words, then stop after1000 iterations.
    const u8 rdi_reads[]{0xb9,0xe8,3,0,0,0xc7,0x46,0xfc,0x30,0,0xea,0,0x8b,6,0x89,7,0x8b,6,0x89,0x47,4,0x49,0x75,0xed,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1e000,rdi_reads,sizeof rdi_reads);
    const u8 invalidate_only[]{0x0f,0x01,0x3f,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1d000,invalidate_only,sizeof invalidate_only);
}

struct bar1_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int bar1_payload(void *ptr) {
    auto &t=*static_cast<bar1_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;
    const auto check=[&](bool good,const char *name) {
        ++t.checks;
        if(!good){++t.failures;std::printf("BAR1 %s FAIL ip=%08x stop=%u/%08x\n",name,cpu.regs.EIP,b.stopped.valid,b.stopped.address);}
        return good;
    };
    const auto get=[&](u32 a){u32 v;std::memcpy(&v,b.ram_data()+a,4);return v;};
    const auto config=[&](u32 a,u32 v){b.write_io(0xcf8,0x80000000|a,4);b.write_io(0xcfc,v,4);};
    const auto run=[&](u32 ip,u32 esi=0x40000000,u32 edi=0x300004,u32 edx=0,bool user=true) {
        cpu.regs=initial;cpu.regs.EIP=ip;cpu.regs.ESI=esi;cpu.regs.EDI=edi;cpu.regs.EDX=edx;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=15*8-1;
        cpu.regs.CS=user?0x1b:8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=user?0x23:0x10;
        for(auto &d:cpu.segd)d.pl=user?3:0;
        cpu.native_mask_refresh();b.run_cycles(2'000'000);
    };
    config(0xf018,0x00010100);config(0xf020,0xfd00fd00);config(0xf024,0xf3f0f000);
    config(0x10010,0xfd000000);config(0x10014,0xf0000008);
    config(0xf004,2);config(0x10004,2);
    check(!b.stopped.valid,"configuration");
    // Diagnostic replay substitutes bus_ptr; physical alias identity remains
    // owned by the board rather than following that recording/replay bus.
    void *const bus=cpu.bus_ptr;cpu.bus_ptr=&cpu;
    const u32 resolved=cpu.backing_physical(0xf0300000);cpu.bus_ptr=bus;
    check(resolved==0x300000,"stable physical resolver context");
    b.write_memory(0xf0300000,0,4);
    // The first pass establishes writable aliases and can finish in CI after
    // demand faults. Re-enter the same program to exercise its compiled owner.
    run(0x17000);
    check(get(0x300000)==1000 && get(0x300004)==1000 && !b.stopped.valid,
          "first-touch shared load/store");
    b.write_memory(0xf0300000,0,4);
    run(0x17000);
    check(get(0x300000)==1000 && get(0x300004)==1000 && !b.stopped.valid,"shared hot load/store");
    check((cpu.host_mmu_mapping_flags[0x40000]&3)==3 &&
          cpu.host_mmu_physical_page[0x40000]==0x301,"direct aperture backing");
    check(!t.native || cpu.native_debug().entries_native>0,"native execution");
    run(0x18000,0x40000ffe,0,0x76543210);
    check(get(0x300ffe)==0x76543210 && (cpu.host_mmu_mapping_flags[0x40001]&2),"cross-page store");
    check(b.read_memory(0xf0300ffe,4)==0x76543210,"physical bus coherence");
    run(0x1a000,0,0x310000);
    check(get(0x310000)==0x11223344,"low code initial");
    run(0x18000,0x40002001,0,0x55667788);
    run(0x1a000,0,0x310000);
    check(get(0x310000)==0x55667788,"BAR write invalidates low code");
    run(0x40002000,0,0x310000);
    check(get(0x310000)==0x55667788,"BAR code initial");
    run(0x18000,0x1a001,0,0x12345678);
    run(0x40002000,0,0x310000);
    check(get(0x310000)==0x12345678,"low write invalidates BAR code");
    // Page-table writes through BAR1, followed by architectural INVLPG. The
    // old data TLB entry remains legal until INVLPG; do not demand an early walk.
    b.write_memory(0xf0301000,0xaabbccdd,4);
    run(0x19000,0x300000);
    run(0x1b000,0x40003c00,0x300000,0x301007,false);
    run(0x19000,0x300000);
    check(cpu.regs.EBX==0xaabbccdd && (get(0x2c00)&0xfffff000)==0x301000,"page table via BAR");
    // CPU page-table walks may themselves use the physical BAR alias.
    b.write_memory(0xf0001000,0xf0002007,4);
    cpu.physical_decode_changed();
    cpu.regs=initial;cpu.regs.CR3=0xf0001000;cpu.regs.EIP=0x19000;cpu.regs.ESI=0x40000000;
    cpu.native_mask_refresh();b.run_cycles(100'000);
    X86::host_mmu_page_state probe{};
    check(cpu.host_mmu_probe_page(0x40000000,probe) && probe.directory_page==0x1000 &&
          probe.table_page==0x3000 && probe.physical_page==0x300000 && !b.stopped.valid,"aliased directory/table walk");
    b.write_memory(0xf0001000,0x2007,4);cpu.physical_decode_changed();
    // Canonical backing must not bypass guest page permissions.
    b.write_memory(0xf0003004,0xf0301005,4);cpu.physical_decode_changed();
    run(0x18000,0x40001000,0,0x98765432);
    check(cpu.regs.CR2==0x40001000 && get(0x310000)==0x18000 && get(0x310004)==7 &&
          get(0x301000)==0xaabbccdd,"read-only BAR PTE faults");
    b.write_memory(0xf0003004,0,4);cpu.physical_decode_changed();
    run(0x19000,0x40001000);
    check(cpu.regs.CR2==0x40001000 && get(0x310000)==0x19000 && get(0x310004)==4,"absent BAR PTE faults");
    b.write_memory(0xf0003004,0xf0301007,4);cpu.physical_decode_changed();
    // A 4 MiB guest page still fills ordinary 4 KiB host aliases.
    b.write_memory(0xf0001400,0xf0000087,4);cpu.physical_decode_changed();
    cpu.regs=initial;cpu.regs.CR4|=0x10;cpu.regs.EIP=0x19000;cpu.regs.ESI=0x40300000;
    cpu.native_mask_refresh();b.run_cycles(100'000);
    check(cpu.regs.EBX==get(0x300000) && cpu.host_mmu_physical_page[0x40300]==0x301,"large-page BAR backing");
    b.write_memory(0xf0001400,0x3007,4);cpu.physical_decode_changed();
    // Configuration changes revoke live aliases without changing guest PTEs.
    run(0x19000);check(cpu.host_mmu_mapping_flags[0x40000]&1,"warm before disable");
    config(0x10004,0);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"GPU decode disabled");
    config(0x10004,2);run(0x19000);
    check(cpu.host_mmu_mapping_flags[0x40000]&1,"reenabled mapping");
    config(0xf004,0);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"bridge disabled");
    config(0xf004,2);run(0x19000);
    config(0xf024,0xf7f0f400);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"window revoked");
    config(0xf024,0xf3f0f000);run(0x19000);
    config(0x10014,0xf4000008);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"BAR relocated");
    config(0xf024,0xf7f0f400);
    check(b.read_memory(0xf4301000,4)==0xaabbccdd,"new BAR same backing");
    config(0x10014,0xf0000008);config(0xf024,0xf3f0f000);run(0x19000);
    b.write_memory(0xfd001804,0,2);
    check(!cpu.host_mmu_mapping_flags[0x40000] && !b.gpu_port.pci.command,"PBUS command revokes warm BAR alias");
    config(0x10004,2);run(0x19000);
    b.write_memory(0xfd001814,0xf4000008,4);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"PBUS BAR relocation revokes warm alias");
    b.write_memory(0xfd001814,0xf0000008,4);run(0x19000);
    check(cpu.host_mmu_mapping_flags[0x40000]&1,"PBUS BAR restore permits demand mapping");
    // Audio MMIO must revoke already mapped BAR1 aliases too. No load/store
    // guard is needed; changed decode invalidates the aperture mappings.
    config(0x3018,0xf0300000);config(0x3004,2);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0300000)==0xf0300000,"ACI excludes a warm RAM alias");
    b.write_memory(0xf030012c,2,4);run(0x19000,0x40000130);
    check(cpu.regs.EBX==0x100 && !(cpu.host_mmu_mapping_flags[0x40000]&1),"ACI read faults through to registers");
    config(0x3018,0xfec00000);run(0x19000);
    check(cpu.regs.EBX==get(0x300000) && (cpu.host_mmu_mapping_flags[0x40000]&1),"ACI relocation restores RAM alias");
    config(0x2810,0xf0300000);config(0x2804,2);
    check(!cpu.host_mmu_mapping_flags[0x40000] && b.ram_backing_address(0xf0301000)==0xf0301000,"APU excludes a warm RAM alias");
    run(0x19000,0x40001100);
    check(cpu.regs.EBX==0x70000 && !(cpu.host_mmu_mapping_flags[0x40001]&1),"APU read faults through to registers");
    config(0x2804,0);run(0x19000);
    check(cpu.regs.EBX==get(0x300000) && (cpu.host_mmu_mapping_flags[0x40000]&1),"APU disable restores RAM alias");
    // A front-end input-SGE update is device DMA. It must invalidate compiled
    // guest instructions and cached page-table dependencies like the IDE path.
    const u8 sge_code[]{0x90,0x90,0x90,0xb8,0x11,0x10,0,0,0x89,0x07,0xeb,0xf4};
    std::memcpy(b.ram_data()+0x1c004,sge_code,sizeof sge_code);
    run(0x1c004,0,0x320000);check(get(0x320000)==0x1011,"APU DMA code target initial");
    config(0x2810,0xfe800000);config(0x2804,6);
    b.write_memory(0xfe801100,0x100f,4);
    b.write_memory(0xfe802030,0x1c000,4);b.write_memory(0xfe820804,1,4);
    b.write_memory(0xfe820808,0x55667abc,4);
    run(0x1c004,0,0x320000);
    check(get(0x320000)==0x55667000 && !b.stopped.valid,"APU DMA invalidates compiled code");
    run(0x19000);check(cpu.host_mmu_mapping_flags[0x40000]&1,"warm before APU PTE write");
    b.write_memory(0xfe802030,0x3000,4);b.write_memory(0xfe820804,0,4);
    const u32 old_pte=get(0x3000);
    b.write_memory(0xfe820808,0,4);
    const u64 due=b.apu.fe_deadline;
    check(due>b.master_cycles && get(0x3000)==old_pte,
          "APU DMA waits for front-end retirement");
    if(due>b.master_cycles)b.run_cycles(due-b.master_cycles+1);
    check(get(0x3000)==0,"APU DMA updates PTE backing");
    // A live architectural TLB entry may survive the DMA write. Require the
    // new PTE after guest INVLPG, not an unsolicited hardware TLB snoop.
    run(0x1d000,0,0x40000000,0,false);
    run(0x19000);
    check(cpu.regs.CR2==0x40000000 && get(0x310004)==4,"APU PTE update produces architectural fault");
    b.write_memory(0xf0003000,0xf0300007,4);cpu.physical_decode_changed();run(0x19000);
    config(0xf020,0xfdf0fd00); // include PFB and PRAMIN within the bridge window
    // RDI data reads have side effects. Fault handling in both CPU tiers must
    // perform each access exactly once, including free CPL0 code.
    b.write_memory(0x3010,0xfd400007,4);cpu.physical_decode_changed();
    b.write_memory(0xfd400750,0x00ea0030,4);
    b.write_memory(0xfd400754,0x11223344,4);b.write_memory(0xfd400754,0x55667788,4);
    for(bool user:{true,false}) {
        const auto before=cpu.native_debug().entries_native;
        run(0x1e000,0x40004754,0x330000,0,user);
        check(!b.stopped.valid && get(0x330000)==0x11223344 && get(0x330004)==0x55667788 &&
              cpu.regs.ECX==0 && b.gpu.pgraph.rdi.index==0x00ea0038,"RDI reads advance once per access");
        check((!t.native || cpu.native_debug().entries_native>before) && !(cpu.host_mmu_mapping_flags[0x40004]&1),"RDI native MMIO stays fault-backed");
    }
    // NVM changes must revoke a warmed framebuffer alias. PRAMIN still
    // modifies the very same backing and invalidates compiled CPU code there.
    b.write_memory(0x3000,0xf3ff0007,4);b.write_memory(0x3004,0xfd70f007,4);
    b.write_memory(0x3008,0x03ff0007,4);cpu.physical_decode_changed();
    run(0x18000,0x40000000,0,0x11223344);
    check(get(0x3ff0000)==0x11223344 && (cpu.host_mmu_mapping_flags[0x40000]&2),"warm protected-region alias");
    b.write_memory(0xfd100214,1,4);
    check(!cpu.host_mmu_mapping_flags[0x40000],"NVM revokes warm alias");
    run(0x18000,0x40000000,0,0xaabbccdd);run(0x19000,0x40000000);
    check(get(0x3ff0000)==0x11223344 && cpu.regs.EBX==0x11223344 && !(cpu.host_mmu_mapping_flags[0x40000]&2),"protected write ignored, read retained");
    run(0x18000,0x40001fc0,0,0x12345678);
    check(get(0x3ff0000)==0x12345678,"PRAMIN bypasses framebuffer protection");
    b.write_memory(0xfd100214,0,4);run(0x18000,0x40000000,0,0x87654321);
    check(get(0x3ff0000)==0x87654321 && (cpu.host_mmu_mapping_flags[0x40000]&2),"disable NVM restores native alias");
    b.write_memory(0xfd100214,1,4);
    const u8 instance_code[]{0xb8,0x44,0x33,0x22,0x11,0x89,0x07,0xeb,0xf7};
    for(u32 n=0;n<sizeof instance_code;++n)b.write_memory(0xfd70ffc0+n,instance_code[n],1);
    const auto instance_native_before=cpu.native_debug().entries_native;
    run(0x40002000,0,0x320000);
    check(!t.native || cpu.native_debug().entries_native>instance_native_before,"native instance-backed code execution");
    check(get(0x320000)==0x11223344,"main RAM code shares instance backing");
    b.write_memory(0xfd70ffc1,0x55667788,4);run(0x40002000,0,0x320000);
    check(get(0x320000)==0x55667788,"PRAMIN write invalidates compiled code");
    // BAR0 wins an overlapping decode: register pages must never become RAM.
    config(0xf020,0xf000f000);config(0x10010,0xf0000000);
    check(b.ram_backing_address(0xf0001000)==0xf0001000 && !cpu.host_mmu_mapping_flags[0x40000],"BAR0 excluded");
    check(!b.stopped.valid && !cpu.halted && !cpu.shutdown,"no unexpected stop");
    return 0;
}
