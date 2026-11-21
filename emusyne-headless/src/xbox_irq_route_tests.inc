int irq_route_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks;if(!ok){++failures;std::printf("IRQ ROUTE FAIL: %s\n",label);}
    };
    auto b=std::make_unique<XBOX::core>(system_config{});
    using source=XBOX::irq_source;
    const auto init=[&] {
        b->reset();
        for(u16 port:{0x20,0xa0}) {
            b->write_io(port,0x11,1);b->write_io(port+1,port==0x20?0x30:0x38,1);
            b->write_io(port+1,port==0x20?4:2,1);b->write_io(port+1,1,1);
        }
        b->write_io(0x4d0,0xfb,1);b->write_io(0x4d1,0xff,1);
    };
    const auto write=[&](u8 offset,u32 value,u8 width=4) {
        b->write_io(0xcf8,0x80000800|(offset&0xfc),4);b->write_io(0xcfc+(offset&3),value,width);
    };
    const auto read=[&](u8 offset) {
        b->write_io(0xcf8,0x80000800|offset,4);return b->read_io(0xcfc,4);
    };
    const auto eoi=[&] {b->write_io(0xa0,0x20,1);b->write_io(0x20,0x20,1);};
    const auto pins=[&] {return (u16(b->lpc.pic[1].level)<<8)|(b->lpc.pic[0].level&~4u);};
    init();
    check(read(0x64)==0 && read(0x68)==0 && read(0x6c)==0,"explicit disabled reset profile");
    write(0x68,0x00001000);write(0x6a,3,1);
    check(read(0x68)==0x00031000,"kernel byte write preserves neighboring route selectors");
    write(0x6c,0x0e065491);write(0x64,0x00000b0c);
    // Hardware dump + independent Xbox drivers: GPU3, USB1/9, NIC4, APU5,
    // ACI6, IDE14, SCI12 and SMBus11. Route fields are not PCI Line bytes.
    const u8 expected[]{3,1,9,4,5,6,14,12,11};
    for(u8 n=0;n<9;++n) {
        b->lpc.set_device_irq(source(n),true);
        check(pins()==(1u<<expected[n]),"producer reaches its configured PIC pin");
        check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x30+expected[n],"routed interrupt vector");
        eoi();check(b->cpu.pin_INTR,"held level reasserts after EOI");
        b->lpc.acknowledge_irq();b->lpc.set_device_irq(source(n),false);eoi();
        check(!b->cpu.pin_INTR && !pins(),"producer withdrawal releases both cascade levels");
    }
    // Share all nine sources on IRQ3. No order of assertion/withdrawal may
    // erase another owner's request or produce a low glitch on a held line.
    init();write(0x6a,3,1);write(0x6c,0x03033333);write(0x64,0x0303);
    for(u16 mask=0;mask<512;++mask) {
        for(u8 n=0;n<9;++n)b->lpc.set_device_irq(source(n),bool(mask&(1u<<n)));
        check(pins()==(mask?8u:0u) && b->cpu.pin_INTR==bool(mask),"all source-sharing combinations");
    }
    b->lpc.set_irq(3,true);
    for(u8 n=0;n<9;++n)b->lpc.set_device_irq(source(n),false);
    check(pins()==8 && b->cpu.pin_INTR,"direct owner survives routed-source withdrawal");
    b->lpc.set_device_irq(source::gpu,true);b->lpc.set_irq(3,false);
    check(pins()==8 && b->cpu.pin_INTR,"routed owner survives direct-source withdrawal");
    write(0x6a,5,1);
    check(pins()==32 && b->lpc.acknowledge_irq()==0x35,"live route change moves an asserted source");
    b->lpc.set_device_irq(source::gpu,false);eoi();
    write(0x6a,0x10,1);b->lpc.set_device_irq(source::gpu,true);
    check(!pins() && !b->cpu.pin_INTR,"external disconnected selector suppresses source");
    write(0x6a,3,1);check(pins()==8 && b->cpu.pin_INTR,"reenabling retains live source level");
    write(0x6a,0,1);check(!pins() && !b->cpu.pin_INTR,"zero disabled profile");
    const auto prior=b->lpc.irq_routes;
    write(0x6a,2,1);check(b->stopped.valid && b->lpc.irq_routes.external==prior.external,"cascade routing stops before mutation");
    init();write(0x6a,0x80,1);check(b->stopped.valid && !b->lpc.irq_routes.external,"unknown external encoding stops");
    init();write(0x64,0x01000b0c);check(b->stopped.valid && !b->lpc.irq_routes.system,"unknown system control bits stop");
    init();b->write_io(0xcf8,0x8000103c,4);b->write_io(0xcfc,7,1);
    write(0x6c,1);b->lpc.set_device_irq(source::usb0,true);
    check(pins()==2,"PCI Interrupt Line byte does not change routing");
    init();b->write_io(0x4d0,0,1);write(0x6a,3,1);write(0x6c,3);
    b->lpc.set_device_irq(source::gpu,true);
    check(b->lpc.acknowledge_irq()==0x33,"combined source creates one PIC edge");eoi();
    b->lpc.set_device_irq(source::usb0,true);b->lpc.set_device_irq(source::gpu,false);
    write(0x6c,3);
    check(!b->cpu.pin_INTR && pins()==8,"shared handoff and route rewrite do not create another edge");
    b->lpc.set_device_irq(source::usb0,false);b->lpc.set_device_irq(source::usb0,true);
    check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x33,"only a fresh low-to-high pin transition rearms edge");
    b->reset();check(!b->lpc.device_irqs.IF && !pins(),"board reset clears sources and route outputs");
    std::printf("Xbox IRQ routing checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}
