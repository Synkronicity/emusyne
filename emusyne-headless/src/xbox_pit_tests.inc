int pit_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks;if(!ok){++failures;std::printf("PIT FAIL: %s\n",label);}
    };
    PIT8254::core p;
    auto &c=p.ch[0];
    const auto init=[&](u8 mode,u16 count,bool bcd=false) {
        p.reset();p.write(3,0x30|(mode<<1)|bcd);p.write(0,count);p.write(0,count>>8);
    };
    const auto read16=[&](){const u16 lo=p.read(0);return u16(lo|(u16(p.read(0))<<8));};
    for(u8 mode=0;mode<6;++mode)for(bool bcd:{false,true}) {
        init(mode,4,bcd);
        check(c.null_count && c.out==(mode!=0),"control output and null-count before load");
        if(mode==1 || mode==5) {
            check(c.tick(20)==0 && c.null_count,"hardware trigger waits for gate");
            c.set_gate(false);c.set_gate(true);
        }
        check(c.tick(1)==0 && !c.null_count && c.counter_value()==4,"next-clock load without decrement");
        const u8 expected_counts[6][6]={{3,2,1,0,0xff,0xfe},{3,2,1,0,0xff,0xfe},
            {3,2,1,4,3,2},{2,4,2,4,2,4},{3,2,1,0,0xff,0xfe},{3,2,1,0,0xff,0xfe}};
        const bool expected_out[6][6]={{0,0,0,1,1,1},{0,0,0,1,1,1},
            {1,1,0,1,1,1},{1,0,0,1,1,0},{1,1,1,0,1,1},{1,1,1,0,1,1}};
        for(u8 n=0;n<6;++n) {
            const bool old=c.out;const u64 edges=c.tick(1);
            const u16 expected=expected_counts[mode][n]>=0xfe?
                (bcd?(n==4?0x9999:0x9998):(n==4?0xffff:0xfffe)):expected_counts[mode][n];
            check(c.counter_value()==expected && c.out==expected_out[mode][n] &&
                  edges==u64(!old && expected_out[mode][n]),"documented mode 0-5 count/output sequence");
        }
    }
    init(3,5);c.tick(1);
    const u16 odd_count[]{4,2,0,4,2,4,2,0,4,2,4};
    const bool odd_out[]{1,1,1,0,0,1,1,1,0,0,1};
    check(c.counter_value()==odd_count[0],"odd square wave loads N-1");
    for(u32 n=1;n<11;++n){c.tick(1);check(c.counter_value()==odd_count[n] && c.out==odd_out[n],"odd square-wave high/low length and count");}
    for(u8 mode:{2,3,6,7})for(u16 count:{2,3,4,5,17,65535}) {
        init(mode,count);c.tick(1);
        check(c.tick(u64(count)*10000)==10000 && c.out,"batched periodic rising edges, including aliases");
        check(c.counter_value()==((mode&1)?u16(count&~1):count),"stable cycle readback after batching");
    }
    for(bool bcd:{false,true}) {
        init(0,0,bcd);c.tick(1);const u32 max=bcd?10000:65536;
        check(c.counter_value()==0 && !c.out && c.next_transition()==max,"zero encodes maximum reload");
        check(!c.tick(max-1) && c.counter_value()==1 && !c.out,"maximum reload is not early");
        check(c.tick(1)==1 && c.out && c.counter_value()==0,"maximum reload terminal edge");
    }
    init(2,0x1234);c.tick(1);p.write(3,0);check(p.read(0)==0x34,"latched low byte");
    p.write(0,0x78);c.tick(4);p.write(3,0);
    check(p.read(0)==0x12,"interleaved write and relatch do not disturb saved high byte");
    p.write(0,0x56);check(c.reload==0x5678 && c.null_count,"independent write byte phase");
    p.write(3,0xc2);const u8 status=p.read(0);
    check(status==0xf4 && read16()==0x1230,"status precedes count and preserves both latches");
    c.tick(0x1230);check(c.reload==0x5678 && !c.null_count && c.counter_value()==0x5678,"mode2 count replacement deferred to period boundary");
    init(3,6);c.tick(2);p.write(0,4);p.write(0,0);c.tick(2);
    check(!c.out && c.counter_value()==4 && !c.null_count,"mode3 replacement at half-cycle boundary");
    p.reset();p.write(3,0x10);p.write(0,0xaa);c.tick(1);
    check(c.counter_value()==0xaa,"LSB-only zeroes high byte");
    p.write(3,0x20);p.write(0,0x12);c.tick(1);
    check(c.counter_value()==0x1200,"MSB-only zeroes low byte");
    init(0,9);c.tick(3);p.write(0,2);
    check(!c.out && c.tick(20)==0 && c.count==7,"mode0 first byte stops old countdown");
    p.write(0,0);check(c.tick(2)==0 && c.tick(1)==1,"mode0 second byte restarts load and count");
    init(4,9);c.tick(3);p.write(0,2);c.tick(2);
    check(c.count==5,"mode4 first byte leaves old countdown running");
    p.write(0,0);c.tick(1);check(c.count==2,"mode4 second byte reloads next clock");
    for(u8 mode:{0,4}) {
        init(mode,3);c.set_gate(false);c.tick(20);
        check(c.count==3 && !c.null_count,"gate low permits load but freezes software countdown");
        c.set_gate(true);c.tick(2);check(c.count==1,"gate high resumes without reloading");
    }
    for(u8 mode:{1,5}) {
        init(mode,5);c.set_gate(false);c.set_gate(true);c.tick(3);c.set_gate(false);c.tick(1);
        check(c.count==2,"gate low does not pause hardware one-shot");
        p.write(0,7);p.write(0,0);c.set_gate(true);c.tick(1);
        check(c.count==7 && !c.null_count,"gate retriggers with newest count");
    }
    for(u8 mode:{2,3}) {
        init(mode,4);c.tick(mode==2?4:3);check(!c.out,"periodic low phase reached");
        c.set_gate(false);check(c.out && c.tick(50)==0,"gate low forces high and inhibits periodic output");
        c.set_gate(true);c.tick(1);check(c.count==4 && c.out,"gate rise reloads periodic counter");
    }
    p.reset();for(u8 n=0;n<3;++n){p.write(3,(n<<6)|0x30);p.write(n,n+2);p.write(n,0);p.ch[n].tick(1);}
    p.write(3,0xce);for(u8 n=0;n<3;++n){check(p.read(n)==0x30,"multi-counter status selection");check(p.read(n)==n+2 && p.read(n)==0,"multi-counter count selection");}

    auto b=std::make_unique<XBOX::core>(system_config{});
    const auto fresh=[&] {
        b->reset();b->write_io(0x20,0x11,1);b->write_io(0x21,0x30,1);
        b->write_io(0x21,4,1);b->write_io(0x21,1,1);b->write_io(0x21,0xff,1);
    };
    const auto at=[&](u64 clocks) {
        const u64 now=u64((static_cast<unsigned __int128>(clocks)*XBOX::core::timing_hz+XBOX::PIT::hz-1)/XBOX::PIT::hz);
        b->master_cycles=now;b->cpu.cycles=now;b->pit.advance(now);return now;
    };
    // The board time of PIT clock edge n (board time is nanoseconds; the PIT runs at 1.125 MHz).
    const auto edge=[](u64 clocks) {
        return u64((static_cast<unsigned __int128>(clocks)*XBOX::core::timing_hz+XBOX::PIT::hz-1)/XBOX::PIT::hz);
    };
    fresh();b->write_io(0x43,0x34,1);b->write_io(0x40,5,1);b->write_io(0x40,0,1);
    check(b->pit.deadline()==edge(1),"first load deadline at 1.125MHz");
    at(1);check(b->pit.chip.ch[0].count==5 && !b->cpu.pin_INTR,"loaded PIT under masked PIC");
    at(5);check(!b->pit.chip.ch[0].out,"mode2 low pulse before terminal rise");
    b->lpc.pic[0].irr=0; // remove the programming transition, independently test timed edge
    b->write_io(0x21,0xfe,1);const u64 due=at(6);
    check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x30 && due==edge(6),"IRQ0 at exact rational deadline");
    b->write_io(0x20,0x20,1);at(11);
    check(b->cpu.pin_INTR && b->lpc.acknowledge_irq()==0x30,"next timed IRQ0 edge");
    b->write_io(0x43,0,1);check(b->read_io(0x40,1)==5 && b->read_io(0x40,1)==0,"board latch/read path");
    for(u8 control:{0x74,0xb4}) {fresh();b->write_io(0x43,control,1);check(b->refusal.valid,"unconnected channel enable stops");}
    fresh();b->write_io(0x43,0x34,1);b->write_io(0x40,1,1);b->write_io(0x40,0,1);
    check(b->refusal.valid && !b->pit.chip.ch[0].valid_reload,"illegal periodic count1 stops before mutation");
    fresh();b->write_io(0x43,0x31,1);b->write_io(0x40,0xfa,1);b->write_io(0x40,0,1);
    check(b->refusal.valid && !b->pit.chip.ch[0].valid_reload,"invalid BCD reload stops");
    fresh();b->write_io(0x43,0x34,2);check(b->refusal.valid && !b->pit.chip.ch[0].configured,"wide access rejected");
    fresh();b->read_io(0x43,1);check(b->refusal.valid,"write-only control port read stops");
    std::printf("Xbox/shared PIT checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}


void prepare_pit(XBOX::core &b) {
    prepare_pic(b);
    // Preserve registers, timestamp/count IRQ0, EOI and return to real guest work.
    const u8 handler[]{0x50,0x52,0x0f,0x31,0xa3,4,0,0x31,0,
        0x89,0x15,8,0,0x31,0,0xff,5,0,0,0x31,0,
        0xb0,0x20,0xe6,0x20,0x5a,0x58,0xcf};
    std::memcpy(b.ram_data()+0x6000,handler,sizeof handler);
    const u8 halt[]{0xfb,0xf4,0xeb,0xfd};
    std::memcpy(b.ram_data()+0x1b000,halt,sizeof halt);
}

struct pit_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int pit_payload(void *ptr) {
    auto &t=*static_cast<pit_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;const auto segments=std::to_array(cpu.segd);
    const auto check=[&](bool ok,const char *label) {
        ++t.checks;if(!ok){++t.failures;std::printf("PIT CPU FAIL: %s eip=%x clock=%llu due=%llu\n",
            label,cpu.regs.EIP,(unsigned long long)b.master_cycles,(unsigned long long)b.pit.deadline());}return ok;
    };
    for(u8 mode:{2,3})for(bool halted:{false,true}) {
        b.pit.chip.reset();b.pit.advance(b.master_cycles);
        cpu.regs=initial;std::copy(segments.begin(),segments.end(),cpu.segd);
        cpu.regs.CS=halted?8:0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=halted?0x10:0x23;
        for(auto &d:cpu.segd)d.pl=halted?0:3;
        cpu.regs.EIP=halted?0x1b000:0x1a000;cpu.regs.ESP=0x80000;cpu.regs.F.unpack(0x3002);
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x1ff;
        const u64 gate=(u64(cpu.regs.CS)<<16)|0x00008e0000006000ull;
        std::memcpy(b.ram_data()+0x5000+0x30*8,&gate,8);
        cpu.halted=cpu.shutdown=cpu.pin_INTR=false;cpu.interrupt_inhibit=0;cpu.rf_pending_clear=false;
        b.stopped=b.refusal={};std::memset(b.ram_data()+0x310000,0,32);
        for(u16 port:{0x20,0xa0}) {
            b.lpc.pic[port==0xa0].reset();
            b.write_io(port,0x11,1);b.write_io(port+1,port==0x20?0x30:0x38,1);
            b.write_io(port+1,port==0x20?4:2,1);b.write_io(port+1,1,1);
        }
        b.write_io(0x70,11,1);b.write_io(0x71,2,1); // RTC sources masked
        cpu.native_mask_refresh();
        const auto before=cpu.native_debug().entries_native;
        b.run_cycles(1'000'000);
        if(!check(!b.refusal.valid && bool(cpu.halted)==halted,"prepare running or halted guest"))return 1;
        if(t.native && !halted && !check(cpu.native_debug().entries_native>before,"native work before IRQ"))return 1;
        cpu.regs.F.IF=0;
        const u32 count=mode==2?100:101; // odd mode3 must keep the full period
        b.write_io(0x43,0x30|(mode<<1),1);
        b.write_io(0x40,count,1);b.write_io(0x40,0,1);
        // The mode word itself raises OUT. Acknowledge that real initial edge
        // separately so the measurement contains only clock-generated edges.
        if(!check(b.lpc.acknowledge_irq()==0x30,"programming OUT edge acknowledged"))return 1;
        b.write_io(0x20,0x20,1);
        const u64 load_clock=b.pit.observed[0]+1;
        const auto due=[&](u32 n){return u64((static_cast<unsigned __int128>(load_clock+n*count)*
            XBOX::core::timing_hz+XBOX::PIT::hz-1)/XBOX::PIT::hz);};
        cpu.regs.F.IF=1;
        // The accesses above were charged to the CPU (960 ns a legacy port's byte) with the machine at rest: its clock is ahead by them.
        const u64 ahead=cpu.timestamp_cycles(cpu.cycles)*1000/733-b.master_cycles;
        b.run_cycles(due(4)+1'400-b.master_cycles); // the fourth handler's run, under one period
        u32 data[5];std::memcpy(data,b.ram_data()+0x310000,sizeof data);
        // The handler's TSC (733 MHz) as board time (ns): the CPU's clock and board time start
        // together at reset. The latency bound is about 100 cycles.
        const u64 last=(u64(data[1])|(u64(data[2])<<32))*1000/733-ahead;
        if(data[0]!=4 || last<due(4) || last-due(4)>=137)
            std::printf("PIT CPU mode=%u halted=%u irqs=%u last=%llu due=%llu late=%lld\n",mode,halted,data[0],
                (unsigned long long)last,(unsigned long long)due(4),(long long)(last-due(4)));
        if(!check(data[0]==4 && last>=due(4) && last-due(4)<137 &&
            !b.lpc.pic[0].isr && !cpu.pin_INTR && !b.refusal.valid,
            "four autonomous IRQ0 edges with bounded latency, EOI and IRET"))return 1;
        if(!check(halted?cpu.halted:data[4]>100,"guest resumes work or returns to HLT"))return 1;
    }
    return 0;
}


int pit_pc_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks;if(!ok){++failures;std::printf("PC PIT FAIL: %s\n",label);}return ok;
    };
    system_config cfg{};cfg.pc_cpu=6;cfg.pc_cpu_mhz=600;cfg.pc_ram_mb=4;cfg.pc_sound=0;
    auto b=std::make_unique<PC::core>(cfg);
    // Exercise the PC's real port handlers, event prediction and callback,
    // without executing a CPU or other devices. Expected edges are calculated
    // independently in the board clock domain, including fractional phase.
    for(u64 hz:{25'000'000ull,600'000'000ull})for(u8 mode:{0,2,3}) {
        b->scheduler.clear();b->ev_irq0_live=false;b->ev_irq0_id=0;
        b->clock.set_cpu_hz(hz);b->clock.master_cycles=0;
        b->pit.reset();b->pic[0].reset();
        for(u8 n=0;n<3;++n){b->io.pit_last[n]=0;b->io.pit_phase[n]=0;}
        b->io_write8(0x20,0x11);b->io_write8(0x21,0x30);
        b->io_write8(0x21,4);b->io_write8(0x21,1);
        b->io_write8(0x43,0x30|(mode<<1));
        check(!b->ev_irq0_live,"no countdown before complete reload");
        b->io_write8(0x40,7);b->io_write8(0x40,0);
        // Board time (nanoseconds, whatever the CPU's clock) of PIT clock edge n.
        const auto due=[&](u64 clock){return (clock*b->clock.timing_hz()+1'193'181)/1'193'182;};
        u32 edges=0;
        for(u32 step=0;step<12 && b->ev_irq0_live;++step) {
            auto *event=b->scheduler.first_event;
            while(event && event->id!=b->ev_irq0_id)event=event->next;
            if(!check(event!=nullptr,"predicted IRQ0 event exists"))return 1;
            const auto saved=*event;
            if(!step)check(u64(saved.timecode)==due(1),"next-clock load uses PC oscillator");
            b->clock.master_cycles=saved.timecode;b->scheduler.delete_if_exist(saved.id);
            saved.bound_func.func[0](saved.bound_func.ptr,saved.key,saved.timecode,0);
            if(b->pic[0].irr&1) {
                ++edges;
                check(b->clock.master_cycles==due(1+edges*7),"PC IRQ edges retain rational phase");
                b->pic[0].irr=0; // emulate serviced IRQ for this scheduler-only fixture
            }
        }
        check(mode==0?(edges==1 && !b->ev_irq0_live):(edges==5 && b->ev_irq0_live),
            "one-shot stops; both periodic modes continue");
        b->io_write8(0x43,0x30);
        check(!b->ev_irq0_live,"reprogramming cancels old periodic event");
    }
    b->io_write8(0x61,0);b->io_write8(0x43,0xb6);
    b->io_write8(0x42,4);b->io_write8(0x42,0);
    b->clock.master_cycles+=10000;b->pit_catchup(1u<<2);
    check(!b->pit.ch[2].gate && b->pit.ch[2].count==4,"PC speaker gate inhibits channel2");
    b->io_write8(0x61,1);b->clock.master_cycles+=1000;b->pit_catchup(1u<<2);
    check(b->pit.ch[2].gate && !b->pit.ch[2].pending_load,"PC gate rise reloads channel2");
    std::printf("PC PIT scheduling checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}
