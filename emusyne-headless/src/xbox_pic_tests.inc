// Register expectations follow Intel 8259A 231468-003, independent of either
// guest CPU tier. The board tests also exercise the public I/O and INTA wiring.
int pic_test() {
    u32 checks=0, failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks;if(!ok){++failures;std::printf("PIC FAIL: %s\n",label);}
    };
    const auto init=[](PIC8259::core &p,u8 first=0x11,u8 last=1) {
        p.reset();p.write(0,first);p.write(1,0x30);
        if(!(first&2))p.write(1,4);
        if(first&1)p.write(1,last);
    };
    PIC8259::core p;
    p.raise(0,true);check(!p.pending(),"reset suppresses delivery before initialization");
    for(u8 first:{0x10,0x11,0x12,0x13}) {
        init(p,first);check(p.initialized && !p.icw_step && p.vector_base==0x30,"ICW sequence length");
        p.write(1,0x55);check(p.imr==0x55,"first post-init data is IMR");
    }
    // Exhaust every IRR/IMR pair, every rotated priority, and each single ISR.
    // The reference resolves priorities by ranking input numbers, not PIC APIs.
    for(u8 base=0;base<8;++base)for(u32 bits=0;bits<256;++bits)for(u32 mask=0;mask<256;++mask) {
        init(p);p.write(0,0xc0|((base+7)&7));p.irr=bits;p.imr=mask;
        u8 expected=0xff;
        for(u8 n=0;n<8;++n) {const u8 bit=(base+n)%8;if((bits&~mask)&(1<<bit)){expected=bit;break;}}
        check(p.highest()==expected,"rotated priority and mask");
    }
    for(u8 base=0;base<8;++base)for(u8 active=0;active<8;++active) {
        init(p);p.write(0,0xc0|((base+7)&7));p.isr=1<<active;p.irr=0xff;
        u8 expected=0;for(u8 n=base;n!=active;n=(n+1)%8)expected|=1<<n;
        check(p.pending()==expected,"in-service priority barrier");
    }
    init(p);p.raise(3,true);p.raise(3,false);
    check(p.ack()==0x33 && p.isr==8,"latched edge acknowledged");
    p.raise(5,true);p.raise(1,true);check(p.ack()==0x31 && p.isr==10,"higher request nests");
    p.write(0,0x20);check(p.isr==8 && !p.pending(),"non-specific EOI highest ISR");
    p.write(0,0x63);check(p.ack()==0x35,"specific EOI releases lower request");
    p.write(0,0x20);check(!p.pending(),"held edge does not retrigger");
    p.raise(5,false);p.raise(5,true);check(p.ack()==0x35,"new edge retriggers");
    p.write(0,0xa0);check(p.priority_base==6 && !p.isr,"rotate on non-specific EOI");
    p.isr=0x81;p.write(0,0xe7);check(p.isr==1 && p.priority_base==0,"rotate on specific EOI");
    init(p,0x13,3);p.write(0,0x80);p.raise(4,true);
    check(p.ack()==0x34 && !p.isr && p.priority_base==5,"rotating automatic EOI");
    p.write(0,0);p.raise(6,true);p.ack();check(p.priority_base==5,"disable automatic rotation");
    init(p);p.set_level_mask(2);p.raise(1,true);
    check(p.ack()==0x31 && !p.pending(),"level ISR prevents reentry");
    p.write(0,0x20);check(p.pending()==2,"held level reasserts after EOI");
    p.raise(1,false);check(!p.pending(),"level withdrawal clears request");
    check(p.ack()==0x37 && !p.isr,"spurious vector does not set ISR");
    init(p,0x19);p.raise(6,true);p.ack();p.write(0,0x20);
    check(p.pending()==0x40,"ICW1 global level mode");
    init(p);p.isr=2;p.irr=0x10;p.write(1,2);check(!p.pending(),"normal mask preserves ISR blocking");
    p.write(0,0x68);check(p.pending()==0x10,"special mask releases masked ISR priority");
    p.write(0,0x20);check(p.isr==2,"special mask excludes masked ISR from non-specific EOI");
    p.write(0,0x61);check(!p.isr,"specific EOI clears masked ISR");
    p.isr=4;p.irr=0x40;p.write(0,0x0b);check(p.read(0)==4,"read ISR");
    p.write(0,0x08);check(p.read(0)==4,"OCW3 RR=0 preserves read selection");
    p.write(0,0x0a);check(p.read(0)==0x40,"read IRR");
    init(p);p.raise(3,true);p.write(0,0x0c);
    check(p.read(0)==0x83 && p.isr==8,"poll acknowledges request");
    check(p.read(0)==0,"poll consumed once");
    p.write(0,0x0c);check(p.read(0)==0,"empty poll");
    p.write(0,0x11);check(!p.initialized && !p.pending() && !p.special_mask && !p.ocw3_read_isr,"reinitialization resets control");
    p.write(1,0x38);p.write(1,4);p.write(1,1);p.raise(3,true);
    check(!p.pending(),"high edge input must transition after initialization");
    p.raise(3,false);p.raise(3,true);check(p.ack()==0x3b,"edge rearmed after initialization");
    p.reset();check(!p.icw[0] && !p.level_mask && !p.level && !p.initialized,"full reset");

    auto b=std::make_unique<XBOX::core>(system_config{});
    const auto board_init=[&](bool automatic=false) {
        b->reset();
        for(u16 port:{0x20,0xa0}) {
            b->write_io(port,0x11,1);b->write_io(port+1,port==0x20?0x30:0x38,1);
            b->write_io(port+1,port==0x20?4:2,1);b->write_io(port+1,automatic?3:1,1);
        }
    };
    board_init();b->write_io(0x21,0xff,1);b->lpc.set_irq(14,true);
    check(!b->cpu.pin_INTR && b->lpc.pic[0].irr==4,"master mask blocks cascade");
    b->write_io(0x21,0xfb,1);check(b->cpu.pin_INTR,"unmask cascade asserts CPU INTR");
    check(b->lpc.acknowledge_irq()==0x3e && b->lpc.pic[0].isr==4 && b->lpc.pic[1].isr==0x40,"slave vector and both ISR bits");
    b->lpc.set_irq(15,true);b->write_io(0xa0,0x20,1);
    check(!b->cpu.pin_INTR,"slave EOI still blocked by master ISR");
    b->write_io(0x20,0x20,1);check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x3f,"both EOIs release next slave");
    board_init(true);b->lpc.set_irq(15,true);b->lpc.set_irq(14,true);
    check(b->lpc.acknowledge_irq()==0x3e && b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x3f,"AEOI cascade rearms edge for next slave");
    board_init();b->write_io(0x4d1,0x80,1);b->lpc.set_irq(15,true);b->lpc.set_irq(15,false);
    check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x3f && b->lpc.pic[0].isr==4 && !b->lpc.pic[1].isr,"spurious slave retains master cascade ISR only");
    board_init();check(b->lpc.acknowledge_irq()==0x37 && !b->lpc.pic[0].isr,"spurious master");
    b->write_io(0x4d0,2,1);b->lpc.set_irq(1,true);b->lpc.acknowledge_irq();b->write_io(0x20,0x20,1);
    check(b->cpu.pin_INTR && b->read_io(0x4d0,1)==2,"Xbox IRQ1 can be level sensitive");
    b->lpc.set_irq(1,false);check(!b->cpu.pin_INTR,"Xbox level deassertion");
    for(u16 port:{0x20,0x21,0xa0,0xa1,0x4d0,0x4d1}) {
        board_init();const auto before=b->lpc.pic;
        b->write_io(port,0,2);check(b->refusal.valid && std::memcmp(before.data(),b->lpc.pic.data(),sizeof before)==0,"unsupported width stops without PIC mutation");
    }
    for(u8 unsupported:{0x00,0x09,0x11}) {
        board_init();b->write_io(0x20,0x11,1);b->write_io(0x21,0x30,1);b->write_io(0x21,4,1);
        b->write_io(0x21,unsupported,1);check(b->refusal.valid && b->lpc.pic[0].icw_step==3,"unsupported ICW4 stops before mutation");
    }
    std::printf("Xbox/shared PIC checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}

void prepare_pic(XBOX::core &b) {
    const u64 descriptors[]{0,0x00cf9a000000ffffull,0x00cf92000000ffffull,
        0x00cffa000000ffffull,0x00cff2000000ffffull};
    std::memcpy(b.ram_data()+0x4000,descriptors,sizeof descriptors);
    // Same-level interrupt handler: preserve EAX, capture the return address
    // and visible work, issue both EOIs, then return through the guest IRET.
    const u8 handler[]{0x50,0xff,0x05,0,0,0x31,0,0x8b,0x44,0x24,4,
        0xa3,4,0,0x31,0,0xa1,0x10,0,0x31,0,0xa3,8,0,0x31,0,
        0xa1,0x18,0,0x31,0,0xa3,0x0c,0,0x31,0,
        0xb0,0x20,0xe6,0xa0,0xe6,0x20,0x58,0xcf};
    std::memcpy(b.ram_data()+0x6000,handler,sizeof handler);
    const u8 loop[]{0xff,5,0x10,0,0x31,0,0xeb,0xf8};
    const u8 enable[]{0xfb,0xff,5,0x10,0,0x31,0,0xeb,0xfe};
    const u8 unmask[]{0xb0,0xfe,0xe6,0x21,0xc7,5,0x18,0,0x31,0,0xef,0xbe,0xad,0xde,0xeb,0xfe};
    const u8 route[]{0x66,0xba,0xfe,0x0c,0xb0,3,0xee,0xc7,5,0x18,0,0x31,0,0xef,0xbe,0xad,0xde,0xeb,0xfe};
    const u8 halt[]{0xfb,0xf4,0xff,5,0x10,0,0x31,0,0xf4,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x1a000,loop,sizeof loop);
    std::memcpy(b.ram_data()+0x1a100,enable,sizeof enable);
    std::memcpy(b.ram_data()+0x1a200,unmask,sizeof unmask);
    std::memcpy(b.ram_data()+0x1a300,halt,sizeof halt);
    std::memcpy(b.ram_data()+0x1a400,route,sizeof route);
    const u8 pm_unmask[]{0x66,0xba,2,0x80,0xb0,1,0xee,
        0xc7,5,0x18,0,0x31,0,0xef,0xbe,0xad,0xde,0xeb,0xfe};
    const u8 pm_handler[]{0x50,0x52,0xff,5,0,0,0x31,0,
        0x8b,0x44,0x24,8,0xa3,4,0,0x31,0,
        0xa1,0x18,0,0x31,0,0xa3,0x0c,0,0x31,0,
        0x66,0xba,0,0x80,0x66,0xb8,1,0,0x66,0xef,
        0xb0,0x20,0xe6,0xa0,0xe6,0x20,0x5a,0x58,0xcf};
    std::memcpy(b.ram_data()+0x1a500,pm_unmask,sizeof pm_unmask);
    std::memcpy(b.ram_data()+0x6100,pm_handler,sizeof pm_handler);
    const u8 smbus_unmask[]{0x66,0xba,2,0xc0,0xb0,0x12,0xee,
        0xc7,5,0x18,0,0x31,0,0xef,0xbe,0xad,0xde,0xeb,0xfe};
    const u8 smbus_handler[]{0x50,0x52,0xff,5,0,0,0x31,0,
        0x8b,0x44,0x24,8,0xa3,4,0,0x31,0,
        0xa1,0x18,0,0x31,0,0xa3,0x0c,0,0x31,0,
        0x66,0xba,0,0xc0,0xec,0x0f,0xb6,0xc0,0xa3,0x1c,0,0x31,0,0xee,
        0xb0,0x20,0xe6,0xa0,0xe6,0x20,0x5a,0x58,0xcf};
    std::memcpy(b.ram_data()+0x1a600,smbus_unmask,sizeof smbus_unmask);
    std::memcpy(b.ram_data()+0x6200,smbus_handler,sizeof smbus_handler);
}

struct pic_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int pic_payload(void *ptr) {
    auto &t=*static_cast<pic_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;const auto segments=std::to_array(cpu.segd);
    const auto get=[&](u32 offset) {u32 value;std::memcpy(&value,b.ram_data()+0x310000+offset,4);return value;};
    const auto check=[&](bool ok,const char *label) {
        ++t.checks;if(!ok){++t.failures;std::printf("PIC CPU FAIL: %s eip=%x intr=%u isr=%x/%x count=%u return=%x work=%u\n",
            label,cpu.regs.EIP,cpu.pin_INTR,b.lpc.pic[0].isr,b.lpc.pic[1].isr,get(0),get(4),get(8));}return ok;
    };
    const auto setup=[&](u32 entry,bool user=true) {
        cpu.regs=initial;std::copy(segments.begin(),segments.end(),cpu.segd);
        cpu.regs.CS=user?0x1b:8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=user?0x23:0x10;
        for(auto &d:cpu.segd)d.pl=user?3:0;
        cpu.regs.EIP=entry;cpu.regs.ESP=0x80000;cpu.regs.F.unpack(0x3002);
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x1ff;
        const u64 gate=(u64(cpu.regs.CS)<<16)|0x00008e0000006000ull;
        for(u32 n=0x30;n<0x40;++n)std::memcpy(b.ram_data()+0x5000+n*8,&gate,8);
        cpu.halted=cpu.shutdown=cpu.pin_INTR=false;cpu.interrupt_inhibit=0;cpu.rf_pending_clear=false;
        b.stopped=b.refusal={};b.lpc.irq_routes={};b.lpc.device_irqs.reset();b.gpu.pmc={};
        for(auto &pin:b.lpc.irq_pins)pin.mux.reset();
        std::memset(b.ram_data()+0x310000,0,32);
        for(u16 port:{0x20,0xa0}) {
            b.lpc.pic[port==0xa0].reset();
            b.write_io(port,0x11,1);b.write_io(port+1,port==0x20?0x30:0x38,1);
            b.write_io(port+1,port==0x20?4:2,1);b.write_io(port+1,1,1);
        }
        cpu.native_mask_refresh();
    };
    setup(0x1a000);
    const auto before=cpu.native_debug().entries_native;
    b.run_cycles(1'000'000);
    if(!check(!b.refusal.valid && get(0x10)>10,"ordinary loop warmup"))return 1;
    if(t.native && !check(cpu.native_debug().entries_native>before,"native loop executed"))return 1;
    // IF=0 retains a real slave IRQ without invoking its handler.
    b.lpc.set_irq(14,true);b.run_cycles(100'000);
    if(!check(!get(0) && cpu.pin_INTR,"IF masks pending slave"))return 1;
    cpu.regs.EIP=0x1a100;cpu.native_mask_refresh();
    const u32 work=get(0x10);b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a107 && get(8)==work+1 &&
        !b.lpc.pic[0].isr && !b.lpc.pic[1].isr && !b.refusal.valid,"STI shadow, slave vector, EOI and IRET"))return 1;
    // An I/O instruction can open the PIC mask while IF was already enabled. The CPU takes the
    // IRQ where it tests its deadline, at the end of the block: the following store retires first.
    setup(0x1a200);cpu.regs.F.IF=1;b.write_io(0x21,0xff,1);b.lpc.set_irq(0,true);
    b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a20e && get(0x0c)==0xdeadbeef && get(0x18)==0xdeadbeef &&
        !b.refusal.valid,"OUT unmask interrupts at the block end"))return 1;
    // Connecting an already asserted PCI source takes the same block-end boundary
    // as unmasking the PIC itself.
    setup(0x1a400);cpu.regs.F.IF=1;
    b.write_io(0xcf8,0x80000868,4);
    b.gpu.pmc.enable=2;b.gpu.pmc.software=0x80000000;b.advance_gpu(b.master_cycles);
    b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a411 && get(0x0c)==0xdeadbeef && get(0x18)==0xdeadbeef &&
        !b.refusal.valid,"OUT routing interrupts at the block end"))return 1;
    // HLT is privileged; this checks CPL0 CI/JIT-enabled dispatch, separately
    // from the genuinely native ring-three loop above.
    setup(0x1a300,false);b.run_cycles(100'000);
    if(!check(cpu.halted && cpu.regs.EIP==0x1a302 && !get(0),"HLT retires without interrupt"))return 1;
    b.lpc.set_irq(0,true);b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a302 && get(0x10)==1 && cpu.halted &&
        cpu.regs.EIP==0x1a309 && !b.refusal.valid,"IRQ wakes HLT and IRET resumes after HLT"))return 1;
    const auto configure_pm=[&] {
        b.write_io(0xcf8,0x80000810,4);b.write_io(0xcfc,0x8001,4);
        b.write_io(0xcf8,0x80000804,4);b.write_io(0xcfc,1,2);
        b.write_io(0xcf8,0x80000864,4);b.write_io(0xcfc,12,1);
        b.write_io(0x4d1,0x10,1);
        const u64 gate=(u64(cpu.regs.CS)<<16)|0x00008e0000006100ull;
        std::memcpy(b.ram_data()+0x5000+0x3c*8,&gate,8);
    };
    setup(0x1a500);configure_pm();cpu.regs.F.IF=1;
    b.acpi.latch_fixed_event(1);b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a511 && get(0x0c)==0xdeadbeef &&
        get(0x18)==0xdeadbeef && !(b.lpc.pic[1].level&0x10) && !b.refusal.valid,
        "PM timer unmask interrupts at the block end and guest W1C clears SCI"))return 1;
    setup(0x1a300,false);configure_pm();
    // Start just before a real bit31 transition; do not execute hundreds of
    // seconds of guest busy work merely to reach a timer boundary.
    b.write_io(0x70,10,1);b.write_io(0x71,0x60,1); // stop unrelated RTC divider
    const u64 due=u64(((static_cast<unsigned __int128>(1)<<31)*XBOX::core::timing_hz+
                       XBOX::ACPI::pm_timer_hz-1)/XBOX::ACPI::pm_timer_hz);
    b.skip_board_time(due-100'000);b.acpi.advance(b.master_cycles);
    b.write_io(0x8002,1,2);cpu.native_mask_refresh();b.run_cycles(50'000);
    if(!check(cpu.halted && get(0)==0 && b.acpi.deadline()==due,
        "HLT stays asleep before PM timer deadline"))return 1;
    b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a302 && get(0x10)==1 && cpu.halted &&
        cpu.regs.EIP==0x1a309 && !b.refusal.valid && !(b.read_io(0x8000,2)&1) &&
        b.acpi.deadline()>b.master_cycles,
        "PM deadline wakes HLT once, guest acks event, IRET resumes after HLT"))return 1;
    const auto configure_smbus=[&] {
        b.smbus.io={};
        b.write_io(0xcf8,0x80000914,4);b.write_io(0xcfc,0xc001,4);
        b.write_io(0xcf8,0x80000904,4);b.write_io(0xcfc,1,2);
        b.write_io(0xcf8,0x80000864,4);b.write_io(0xcfd,11,1);
        b.write_io(0x4d1,8,1);
        const u64 gate=(u64(cpu.regs.CS)<<16)|0x00008e0000006200ull;
        std::memcpy(b.ram_data()+0x5000+0x3b*8,&gate,8);
        b.write_io(0xc004,0x21,1);b.write_io(0xc008,1,1);
    };
    setup(0x1a600);configure_smbus();
    b.write_io(0xc002,0xa,1);
    b.skip_board_time(b.smbus.io.due);b.advance_devices(b.master_cycles);
    cpu.regs.F.IF=1;b.run_cycles(100'000);
    if(!check(get(0)==1 && get(4)==0x1a611 && get(0x0c)==0xdeadbeef && get(0x18)==0xdeadbeef &&
        get(0x1c)==0x10 && !b.smbus.io.status && !(b.lpc.pic[1].level&8) && !b.refusal.valid,
        "SMBus unmask interrupts at the block end; guest reads and clears completion"))return 1;
    setup(0x1a300,false);configure_smbus();b.write_io(0xc002,0x1a,1);
    const u64 transfer_due=b.smbus.io.due;b.run_cycles(50'000);
    if(!check(cpu.halted && !get(0) && b.smbus.io.pending && !b.smbus.io.transactions,
        "HLT waits for in-flight SMBus transfer"))return 1;
    b.run_cycles(transfer_due-b.master_cycles+100'000);
    if(!check(get(0)==1 && get(4)==0x1a302 && get(0x10)==1 && get(0x1c)==0x10 &&
        cpu.halted && cpu.regs.EIP==0x1a309 && !b.refusal.valid && !b.smbus.io.pending &&
        !b.smbus.io.status && b.smbus.io.transactions==1 && b.smbus.io.completed_at==transfer_due,
        "SMBus deadline wakes HLT, handler acks completion and IRET resumes"))return 1;
    b.run_cycles(100'000);
    if(!check(get(0)==1 && cpu.halted && b.smbus.io.transactions==1,
        "completed SMBus request creates no repeated callbacks or IRQs"))return 1;
    return 0;
}
