template<class Check> bool ptimer_tests(XBOX::core &b,Check check) {
    using Timer=NVxx::timer;
    constexpr u64 source=100000000,host=1000000000,period=1ull<<27;
    Timer t;u32 value=0;
    if(!check(!t.read(0x400,value) && !t.write(0x200,0) && !t.write(0x210,1)))return false;
    t.write(0x200,3);t.write(0x210,2);t.write(0x420,5*32+31);
    if(!check(t.deadline(source,host)==75 && t.alarm==160))return false;
    for(u64 now=1;now<75;++now)t.advance(now,source,host);
    if(!check(t.counter==4 && !t.pending && t.deadline(source,host)==75))return false;
    t.advance(75,source,host);
    if(!check(t.counter==5 && t.pending && t.deadline(source,host)==u64(std::numeric_limits<i64>::max())))return false;
    t.write(0x100,0);if(!check(t.pending==1))return false;
    t.write(0x100,1);
    if(!check(!t.pending && t.deadline(source,host)==75+period*15))return false;
    // Catch up over multiple wraps in one operation, with one latched event.
    t.advance(75+(period*3+7)*15,source,host);
    if(!check(t.counter==5+period*3+7 && t.pending && t.remaining==period-7))return false;
    t.write(0x100,1);t.write(0x400,u32((period-2)<<5));t.write(0x410,0);t.write(0x420,32);
    if(!check(t.deadline(source,host)==t.observed+45))return false;
    t.advance(t.observed+45,source,host);
    if(!check(t.counter==period+1 && t.pending && t.read(0x400,value) && value==32 && t.read(0x410,value) && value==1))return false;
    const auto before=t.counter;t.write(0x210,0);t.advance(t.observed+12345,source,host);
    if(!check(t.counter==before && t.deadline(source,host)==u64(std::numeric_limits<i64>::max())))return false;
    t.write(0x210,2);t.write(0x100,1);t.write(0x420,u32(t.counter<<5));t.advance(t.observed,source,host);
    if(!check(t.pending && t.remaining==period))return false;
    Timer whole,parts;whole.write(0x200,56968);whole.write(0x210,7629);parts=whole;
    whole.advance(1000000,233333333,host);for(u32 n=1;n<=1000;++n)parts.advance(n*1000,233333333,host);
    if(!check(whole.counter==parts.counter && whole.fraction==parts.fraction && whole.counter==31247))return false;
    t.write(0x410,0xffffffff);t.write(0x400,0xffffffff);t.advance(t.observed+15,source,host);
    if(!check(t.counter==0 && t.read(0x400,value) && value==0 && t.read(0x410,value) && value==0))return false;
    if(!check(!t.write(0x210,4) && t.multiplier==2 && !t.read(0x404,value)))return false;

    b.reset();
    const auto config=[&](u32 offset,u32 data){b.write_io(0xcf8,0x80000000|offset,4);b.write_io(0xcfc,data,4);};
    const auto write=[&](u32 offset,u32 data){b.write_memory(0xfd000000+offset,data,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    write(0x680500,0x11c01);write(0x68050c,0x400);
    write(0x9200,3);write(0x9210,2);b.next_deadline=100000;write(0x9420,320);write(0x9140,1);write(0x140,1);
    const u64 due=b.gpu_deadline();
    // The alarm is 64.3 ns of board time away: the first board nanosecond at or after it.
    if(!check(due==65 && b.next_deadline==65 && !b.stopped.valid))return false;
    b.advance_gpu(due-1);if(!check(!b.gpu.ptimer.pending && !b.gpu.irq()))return false;
    b.advance_gpu(due);
    if(!check(b.gpu.ptimer.pending && b.gpu.irq() && (b.lpc.pic[0].level&0x20) && b.gpu.interrupt_status()==0x100000))return false;
    b.master_cycles=due;write(0x9100,1);
    if(!check(!b.gpu.irq() && !(b.lpc.pic[0].level&0x20) && b.gpu_deadline()>due))return false;
    b.reset();return true;
}
