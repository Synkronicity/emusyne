int rtc_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks;if(!ok){++failures;std::printf("RTC FAIL: %s\n",label);}
    };
    MC146818::core r;
    const auto write=[&](u8 index,u8 value){r.write(0,index);r.write(1,value);};
    const auto read=[&](u8 index){r.write(0,index);return r.read(1);};
    r.reset();
    const auto date=[&](u8 mode,u8 year,u8 month,u8 day,u8 hour,u8 minute,u8 second) {
        r.reset();write(11,mode);
        const auto enc=[&](u8 v){return u8((mode&4)?v:v/10*16+v%10);};
        r.ram[0]=enc(second);r.ram[2]=enc(minute);
        r.ram[4]=(mode&2)?enc(hour):u8(enc(hour%12?hour%12:12)|(hour>=12?0x80:0));
        r.ram[6]=7;r.ram[7]=enc(day);r.ram[8]=enc(month);r.ram[9]=enc(year);
    };
    for(u8 mode:{0,2,4,6})for(u8 year=0;year<100;++year)for(u8 month=1;month<=12;++month) {
        const auto enc=[&](u8 v){return u8((mode&4)?v:v/10*16+v%10);};
        const u8 end=month==2?(year%4?28:29):(month==4||month==6||month==9||month==11)?30:31;
        date(mode,year,month,end,23,59,59);r.tick_second();
        check(r.ram[0]==0 && r.ram[2]==0 && r.ram[4]==((mode&2)?0:enc(12)) &&
              r.ram[6]==1 && r.ram[7]==1 && r.ram[8]==enc(month==12?1:month+1) &&
              r.ram[9]==enc(month==12?(year+1)%100:year),"calendar month/year/leap rollover all formats");
    }
    for(u8 mode:{0,2,4,6})for(u8 hour=0;hour<24;++hour) {
        date(mode,24,6,12,hour,59,59);r.tick_second();
        const u8 next=(hour+1)%24;
        const auto enc=[&](u8 v){return u8((mode&4)?v:v/10*16+v%10);};
        const u8 expected=(mode&2)?enc(next):u8(enc(next%12?next%12:12)|(next>=12?0x80:0));
        check(r.ram[4]==expected && r.ram[7]==enc(hour==23?13:12),"AM/PM and midnight carry");
    }
    for(u8 enables=0;enables<8;++enables)for(u8 flags=0;flags<8;++flags) {
        r.reset();write(11,2|(enables<<4));r.ram[12]=flags<<4;
        check(r.irq_active()==bool(enables&flags),"independent interrupt enable/flag truth table");
        check(read(12)==((flags<<4)|((flags&enables)?0x80:0)) && !r.irq_active() && !read(12),"read-clear register C");
    }
    date(2,24,2,28,23,59,59);write(1,0xc0);write(3,0xff);write(5,0xc1);
    r.tick_second();check(read(12)==0x30,"alarm wildcard matches after update with interrupts masked");
    date(2,24,2,28,11,59,59);write(1,0);write(3,0);write(5,0x12);write(11,0x22);
    r.tick_second();check(read(12)==0xb0,"exact alarm match asserts IRQ");
    r.uip=true;write(11,0x92);check(read(11)==0x82 && !(read(10)&0x80),"SET clears UIE and UIP");
    const u8 second=r.ram[0];r.tick_second();r.periodic_tick();
    check(r.ram[0]==second && read(12)==0x40,"SET freezes calendar but not periodic source");
    r.uip=true;write(10,0xff);check(r.ram[10]==0x7f,"UIP is read-only");
    r.periodic_tick();write(12,0);write(13,0);
    check(read(12)==0x40 && read(13)==0x80,"status C/D writes ignored");
    write(11,0xf6);write(10,0x2f);r.ram[9]=24;r.reset_control();
    check(read(11)==0x86 && read(10)==0x2f && !read(12) && r.ram[9]==24,"reset preserves calendar, format and divider");
    bool dirty=false;u8 store[128]{};r.bind_ram(store,&dirty);dirty=false;
    write(0x40,0xa5);check(store[0x40]==0xa5 && dirty,"existing PC bound CMOS store");
    dirty=false;write(0x40,0xa5);check(!dirty,"unchanged CMOS write avoids dirty flag");

    auto b=std::make_unique<XBOX::core>(system_config{});
    const auto bw=[&](u8 index,u8 value){b->write_io(0x70,index,1);b->write_io(0x71,value,1);};
    const auto br=[&](u8 index){b->write_io(0x70,index,1);return b->read_io(0x71,1);};
    const auto at=[&](u64 ticks){b->master_cycles=ticks;b->cpu.cycles=ticks;b->rtc.advance(ticks);};
    const auto fresh=[&] {
        b->reset();b->rtc.chip.reset();b->rtc.chip.ram[6]=7;b->rtc.chip.ram[7]=b->rtc.chip.ram[8]=1;
        b->rtc.chip.ram[0]=b->rtc.chip.ram[2]=b->rtc.chip.ram[4]=b->rtc.chip.ram[9]=0;
        for(u16 port:{0x20,0xa0}) {
            b->write_io(port,0x11,1);b->write_io(port+1,port==0x20?0x30:0x38,1);
            b->write_io(port+1,port==0x20?4:2,1);b->write_io(port+1,1,1);
        }
    };
    const u64 hz=XBOX::core::timing_hz;
    const auto ceil_tick=[&](u64 oscillator){return u64((static_cast<unsigned __int128>(oscillator)*hz+32767)/32768);};
    for(u8 rate=1;rate<16;++rate) {
        fresh();bw(10,0x20|rate);bw(11,0x42);
        const u32 clocks=rate==1?128:rate==2?256:1u<<(rate-1);
        for(u32 n=1;n<=17;++n) {
            const u64 due=ceil_tick(u64(clocks)*n);
            check(b->rtc.deadline()==std::min(due,hz*((due-1)/hz+1)),"periodic deadline keeps exact fractional phase");
            at(due-1);check(!(b->rtc.chip.ram[12]&0x40),"periodic flag not early");
            at(due);check((b->rtc.chip.ram[12]&0x40) && b->cpu.pin_INTR,"periodic deadline asserts cascade");
            check(b->lpc.acknowledge_irq()==0x38,"IRQ8 vector");
            const auto flags=br(12);check((flags&0xc0)==0xc0 && !b->rtc.chip.irq_active(),"guest C read deasserts RTC");
            b->write_io(0xa0,0x20,1);b->write_io(0x20,0x20,1);
            check(!b->cpu.pin_INTR,"EOIs do not retrigger cleared RTC");
        }
    }
    fresh();at(ceil_tick(32760)-1);check(!(br(10)&0x80),"UIP before warning window");
    at(ceil_tick(32760));check((br(10)&0x80) && !b->rtc.chip.ram[0],"UIP warns before calendar transfer");
    at(hz);check(!(br(10)&0x80) && b->rtc.chip.ram[0]==1 && (br(12)&0x10),"one-second update");
    fresh();at(ceil_tick(32));check((b->rtc.chip.ram[12]&0x40) && !b->cpu.pin_INTR,"masked PF still latches");
    bw(11,0x42);check(b->cpu.pin_INTR,"enabling latched PF asserts immediately");
    bw(11,2);check(!b->rtc.chip.irq_active(),"interrupt disable drops RTC output");
    fresh();bw(10,0x60);at(2*hz);check(!b->rtc.chip.ram[0] && !(br(10)&0x80),"divider reset stops updates");
    bw(10,0x20);at(2*hz+hz/2-1);check(!b->rtc.chip.ram[0],"divider release first update not early");
    at(2*hz+hz/2);check(b->rtc.chip.ram[0]==1,"divider release half-second update");
    bw(11,0x82);at(6*hz);check(b->rtc.chip.ram[0]==1 && !(br(10)&0x80),"SET suspends calendar across time");
    bw(11,2);at(6*hz+hz/2);check(b->rtc.chip.ram[0]==2,"SET release resumes existing divider phase");
    fresh();b->write_io(0x70,0x8b,1);check(b->rtc.chip.index==11 && b->rtc.clock.nmi_disabled,"NMI mask is separate from index");
    bw(0x40,0xa5);b->reset();check(br(0x40)==0xa5,"board reset retains CMOS bytes");
    for(u8 value:{0x03,0x0a}) {
        fresh();bw(11,value);check(b->refusal.valid && b->rtc.chip.ram[11]==2,"unsupported DSE/SQWE stops before mutation");
    }
    fresh();b->write_io(0x70,10,2);check(b->refusal.valid && b->rtc.chip.index==0,"unsupported wide index write");
    fresh();b->read_io(0x70,1);check(b->refusal.valid,"unverified chipset index read stops");
    fresh();b->write_io(0x72,0x10,1);b->write_io(0x73,0xa5,1);
    check(!b->refusal.valid && b->rtc.chip.index==0x10 && br(0x10)==0xa5,"72/73 pair aliases the CMOS index/data registers");
    b->write_io(0x70,0x10,1);check(b->read_io(0x73,1)==0xa5,"reads through either data port share CMOS bytes");
    // The kernel writes and checks its clock-valid pattern (55h/AAh over 10h-6Fh and 80h-FFh) by
    // index through 72h, all eight bits, and data through 71h: 8Bh is a CMOS byte, not register B.
    fresh();b->write_io(0x70,0x0b,1);b->write_io(0x72,0x8b,1);b->write_io(0x71,0x55,1);
    check(!b->refusal.valid && b->rtc.chip.index==0x8b && b->rtc.chip.ram[0x8b]==0x55 && b->rtc.chip.ram[11]==2,"72h selects any of the 256 bytes");
    check(b->read_io(0x71,1)==0x55 && !b->rtc.clock.nmi_disabled,"71h reads it back; 72h leaves the NMI mask");
    b->write_io(0x72,0x0b,1);check(b->read_io(0x71,1)==2,"72h below 80h reaches the registers");
    // Setting the clock sets the century in 7Fh too, BCD like the rest: 2026-10-10 14:25:40 UTC.
    fresh();b->rtc.chip.ram[0x7f]=0;
    check(b->set_current_rtc_epoch(1791642340) && b->rtc.chip.ram[9]==0x26 && b->rtc.chip.ram[8]==0x10 &&
          b->rtc.chip.ram[7]==0x10 && b->rtc.chip.ram[4]==0x14 && b->rtc.chip.ram[0x7f]==0x20,"setting the clock writes the century");
    std::printf("Xbox/shared RTC checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}

void prepare_rtc(XBOX::core &b) {
    prepare_pic(b);
    // Timestamp and count each RTC interrupt, read C to release its output,
    // acknowledge both PIC levels, and resume the interrupted guest.
    const u8 handler[]{0x50,0x52,0x0f,0x31,0xa3,4,0,0x31,0,
        0x89,0x15,8,0,0x31,0,0xff,5,0,0,0x31,0,
        0xb0,0x0c,0xe6,0x70,0xe4,0x71,0xa2,0x0c,0,0x31,0,
        0xb0,0x20,0xe6,0xa0,0xe6,0x20,0x5a,0x58,0xcf};
    std::memcpy(b.ram_data()+0x6000,handler,sizeof handler);
    const u8 halt[]{0xfb,0xf4,0xeb,0xfd};
    std::memcpy(b.ram_data()+0x1b000,halt,sizeof halt);
}

struct rtc_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int rtc_payload(void *ptr) {
    auto &t=*static_cast<rtc_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;const auto segments=std::to_array(cpu.segd);
    const auto check=[&](bool ok,const char *label) {
        ++t.checks;if(!ok){++t.failures;std::printf("RTC CPU FAIL: %s eip=%x clock=%llu due=%llu\n",
            label,cpu.regs.EIP,(unsigned long long)b.master_cycles,(unsigned long long)b.rtc.deadline());}return ok;
    };
    for(bool halted:{false,true}) {
        cpu.regs=initial;std::copy(segments.begin(),segments.end(),cpu.segd);
        cpu.regs.CS=halted?8:0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=halted?0x10:0x23;
        for(auto &d:cpu.segd)d.pl=halted?0:3;
        cpu.regs.EIP=halted?0x1b000:0x1a000;cpu.regs.ESP=0x80000;cpu.regs.F.unpack(0x3002);
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x27;
        cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x1ff;
        const u64 gate=(u64(cpu.regs.CS)<<16)|0x00008e0000006000ull;
        std::memcpy(b.ram_data()+0x5000+0x38*8,&gate,8);
        cpu.halted=cpu.shutdown=cpu.pin_INTR=false;cpu.interrupt_inhibit=0;cpu.rf_pending_clear=false;
        b.stopped=b.refusal={};std::memset(b.ram_data()+0x310000,0,32);
        for(u16 port:{0x20,0xa0}) {
            b.lpc.pic[port==0xa0].reset();
            b.write_io(port,0x11,1);b.write_io(port+1,port==0x20?0x30:0x38,1);
            b.write_io(port+1,port==0x20?4:2,1);b.write_io(port+1,1,1);
        }
        const auto bw=[&](u8 index,u8 value){b.write_io(0x70,index,1);b.write_io(0x71,value,1);};
        bw(11,2);bw(10,0x60); // hold divider while warming/halting
        cpu.native_mask_refresh();
        const auto before=cpu.native_debug().entries_native;
        b.run_cycles(1'000'000);
        if(!check(!b.refusal.valid && bool(cpu.halted)==halted,"prepare running or halted guest"))return 1;
        if(t.native && !halted && !check(cpu.native_debug().entries_native>before,"native work before IRQ"))return 1;
        b.write_io(0x70,12,1);b.read_io(0x71,1);
        bw(10,0x23);bw(11,0x42);cpu.regs.F.IF=1;
        const u64 start=b.rtc.clock.epoch;
        const auto due=[&](u32 n){return start+u64((static_cast<unsigned __int128>(4*n)*XBOX::core::timing_hz+32767)/32768);};
        const u64 target=due(4)+1'400+2*960; // the fourth handler's run with its two RTC port accesses, under one period
        // The accesses above were charged to the CPU (960 ns a legacy port's byte) with the machine at rest: its clock is ahead by them.
        const u64 ahead=cpu.timestamp_cycles(cpu.cycles)*1000/733-b.master_cycles;
        b.run_cycles(target-b.master_cycles);
        u32 data[5];std::memcpy(data,b.ram_data()+0x310000,sizeof data);
        const u64 last_tsc=u64(data[1])|(u64(data[2])<<32);
        // Deadline quantization is bounded by a short real guest owner/handler;
        // expected wall-clock period comes directly from 32768/4 = 8192 Hz.
        // The TSC (733 MHz) as board time (ns), from the shared start at reset; about 100 cycles.
        const u64 last=last_tsc*1000/733-ahead;
        if(data[0]!=4 || last<due(4) || last-due(4)>=137)
            std::printf("RTC CPU halted=%u irqs=%u last=%llu due=%llu late=%lld\n",halted,data[0],
                (unsigned long long)last,(unsigned long long)due(4),(long long)(last-due(4)));
        if(!check(data[0]==4 && (data[3]&0xff)==0xc0 && last>=due(4) && last-due(4)<137 &&
            !b.lpc.pic[0].isr && !b.lpc.pic[1].isr && !cpu.pin_INTR && !b.refusal.valid,
            "four autonomous periodic IRQs with C read, EOIs and IRET"))return 1;
        if(!check(halted?cpu.halted:data[4]>100,"guest resumes work or returns to HLT"))return 1;
    }
    return 0;
}
