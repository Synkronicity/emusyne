// Exercise the board's ROM switch through normal EL1 CI/JIT-enabled execution.
// Synthetic instruction expectations are independent of the supplied firmware.
struct rom_context { XBOX::core *board; bool native; unsigned checks{}, failures{}; };
int rom_payload(void *ptr) {
    auto &t=*static_cast<rom_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    const auto check=[&](bool good) { ++t.checks;if(!good)++t.failures;return good; };
    const auto put=[&](u32 a,u32 v) { b.write_memory(a,v,4); };
    for(unsigned mapping=0;mapping<3;++mapping)for(bool self:{false,true}) {
        b.reset();cpu.set_native_enabled(t.native);
        // Two linear aliases of the same physical ROM page, plus identity RAM.
        put(0x1000,0x2007);
        for(u32 n=0;n<1024;++n)put(0x2000+n*4,(n<<12)|7);
        put(0x2040,0xfffff007);put(0x2044,0xfffff007);
        const u32 entry=(mapping?0x10e00+(mapping-1)*0x1000:0xfffffe00)+(self?0x40:0);
        cpu.regs=X86::REGS{};cpu.regs.CR0=mapping?0x80010001:1;
        cpu.regs.CR3=0x1000;cpu.regs.CR4=0x600;cpu.regs.EIP=entry;
        cpu.regs.CS=8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=16;cpu.regs.ESP=0x80000;
        for(auto &d:cpu.segd) { d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=0; }
        cpu.native_mask_refresh();X86::host_mmu::flush_all();
        for(u32 n=0;n<512;++n)
            if(!check(b.read_memory(0xfffffe00+n,1)==b.mcpx[n]))return 1;
        if(!check(b.read_memory(0xfffffdff,2)==(u32(b.flash[0x3fdff])|(u32(b.mcpx[0])<<8))))return 1;
        if(!self) {
            // Cache the old ROM instructions before switching from a RAM block.
            b.run_cycles(100'000);
            if(!check(cpu.regs.EBX==0x11111111 && b.mcpx_visible && !b.stopped.valid))return 1;
            cpu.regs.EIP=0x20000;
            put(0x20000+21,entry); // MOV EAX,target after the disable OUT
            cpu.native_mask_refresh();
        }
        b.run_cycles(100'000);
        if(!check(!b.stopped.valid && !cpu.halted && !cpu.shutdown && !b.mcpx_visible &&
                  cpu.regs.EBX==0x22222222))return 1;
        for(u32 n=0;n<512;++n)
            if(!check(b.read_memory(0xfffffe00+n,1)==b.flash[0x3fe00+n]))return 1;
        if(!check(b.read_memory(0xfffffdff,2)==(u32(b.flash[0x3fdff])|(u32(b.flash[0x3fe00])<<8))))return 1;
        // Reset restores the overlay and retires decoded owners from the old boot.
        b.reset();
        if(!check(b.mcpx_visible && b.read_memory(0xfffffe00,1)==b.mcpx[0]))return 1;
    }
    return 0;
}

int rom_test(bool native) {
    auto b=std::make_unique<XBOX::core>(system_config{});
    b->cpu.set_native_enabled(false);b->cpu.set_native_async(false);
    std::vector<u8> flash(256*1024,0xcc);std::array<u8,512> rom{};
    const std::vector<u8> hide{
        0xba,0xf8,0x0c,0,0, 0xb8,0x80,0x08,0,0x80, 0xef,
        0x83,0xc2,4, 0xb8,2,0,0,0, 0xee};
    const u8 old_tail[]{0xbb,0x11,0x11,0x11,0x11,0xeb,0xfe};
    const u8 new_tail[]{0xbb,0x22,0x22,0x22,0x22,0xeb,0xfe};
    std::copy(std::begin(old_tail),std::end(old_tail),rom.begin());
    std::copy(std::begin(new_tail),std::end(new_tail),flash.begin()+0x3fe00);
    std::copy(hide.begin(),hide.end(),rom.begin()+0x40);
    std::copy(hide.begin(),hide.end(),flash.begin()+0x3fe40);
    std::copy(std::begin(old_tail),std::end(old_tail),rom.begin()+0x40+hide.size());
    std::copy(std::begin(new_tail),std::end(new_tail),flash.begin()+0x3fe40+hide.size());
    if(!b->load_firmware(flash,rom) || !b->install_aperture() || !el1::install_pc_memory())return 3;
    std::copy(hide.begin(),hide.end(),b->ram_data()+0x20000);
    const u8 jump[]{0xb8,0,0,0,0,0xff,0xe0};
    std::copy(std::begin(jump),std::end(jump),b->ram_data()+0x20000+hide.size());
    rom_context t{b.get(),native};const int status=el1::enter(rom_payload,&t);
    std::printf("Xbox ROM switch jit-enabled=%u checks=%u failures=%u\n",native,t.checks,t.failures);
    if(status || t.failures)dump(*b);
    const bool shutdown=el1::shutdown();el1::remove_pc_memory();
    return status || !shutdown || t.failures?1:0;
}
