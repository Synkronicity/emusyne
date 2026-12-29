template<class Check> bool gpu_engine_tests(XBOX::core &b,Check check) {
    b.reset();
    using namespace NVxx::regs;
    const auto config=[&](u32 offset,u32 data){b.write_io(0xcf8,0x80000000|offset,4);b.write_io(0xcfc,data,4);};
    const auto write=[&](u32 offset,u32 data){b.write_memory(0xfd000000+offset,data,4);};
    const auto read=[&](u32 offset){return b.read_memory(0xfd000000+offset,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    if(!check(read(PMC_ENABLE)==engine_mask && !b.refusal.valid))return false;
    write(0x680500,0x11c01);write(0x68050c,0x400);
    write(0x9200,3);write(0x9210,2);write(0x9420,320);write(0x9140,1);write(PMC_INTR_ENABLE,1);
    b.master_cycles=5000;b.advance_gpu(5000);
    if(!check(b.gpu.ptimer.pending && b.gpu.irq() && (b.lpc.pic[0].level&0x20)))return false;
    b.gpu.pcrtc.pending=1;write(PCRTC_INTR_ENABLE,1);
    write(PMC_ENABLE,engine_mask&~engine_timer);
    if(!check(!b.gpu.ptimer.counter && !b.gpu.ptimer.pending && !b.gpu.ptimer.divisor && !b.gpu.ptimer.alarm_written &&
              b.gpu_deadline()==u64(XBOX::core::timing_hz*1001/60000) && b.gpu.irq() && read(PMC_INTR)==pmc_pcrtc))return false;
    if(!check(b.gpu.core_clock_hz()==233333333 && b.gpu.timer_clock_hz()==0 && read(PCRTC_INTR)==1))return false;
    read(0x9400);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={}; // no timer clock: TIME_0 is refused
    write(0x9200,3);if(!check(b.refusal.valid && !b.gpu.ptimer.divisor))return false;b.stopped=b.refusal={};
    b.master_cycles+=XBOX::core::timing_hz;b.advance_gpu(b.master_cycles); // a second of board time
    write(PMC_ENABLE,engine_mask);
    if(!check(!b.gpu.ptimer.counter && b.gpu.ptimer.observed==b.master_cycles && b.gpu.pcrtc.pending==1))return false;
    write(0x9200,3);write(0x9210,2);write(0x9420,320);
    const u64 due=b.gpu_deadline();
    if(!check(due==b.master_cycles+65))return false; // the 64.3 ns alarm, at the next board nanosecond
    // Rewriting an already-enabled bit must not reset the engine.
    write(PMC_ENABLE,engine_mask);
    if(!check(b.gpu_deadline()==due && b.gpu.ptimer.divisor==3))return false;
    write(PCRTC_START,0x032a4000);
    write(PMC_ENABLE,engine_mask&~engine_crtc);
    if(!check(!b.gpu.pcrtc.pending && !b.gpu.pcrtc.enable && !b.gpu.irq() && b.gpu_deadline()==due && !(b.lpc.pic[0].level&0x20)))return false;
    if(!check(read(PCRTC_INTR)==0 && read(PCRTC_START)==0x032a4000 && !b.refusal.valid))return false;
    write(PMC_ENABLE,engine_mask);write(0x100200,0x12345678);b.write_memory(0x300000,0xabcdef12,4);
    write(PMC_ENABLE,engine_mask&~engine_fb);
    if(!check(!b.gpu.pfb.written && b.read_memory(0x300000,4)==0xabcdef12 && b.gpu.ptimer.divisor==3))return false;
    // A switched-off engine's register reads 0 (unmeasured; the console does not stop there); its writes stop.
    if(!check(read(PFB_MEM_AMOUNT)==0 && !b.refusal.valid))return false;
    write(PMC_ENABLE,0xffffffff);
    // The NV2A keeps 13111113h of FFFFFFFFh (console, probe v36); its engines are engine_mask's.
    if(!check(read(PMC_ENABLE)==0x13111113u && b.gpu.engines==engine_mask && read(PFB_MEM_AMOUNT)==XBOX::core::ram_size && !b.refusal.valid))return false;
    read(0x100200);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={}; // no fabricated post-reset configuration
    write(PMC_INTR_ENABLE,2);write(PMC_INTR,pmc_software);write(PMC_ENABLE,0);
    if(!check(b.gpu.irq() && read(PMC_INTR)==pmc_software && b.gpu_port.pci.mmio_bar==0xfd000000 && b.gpu.core_clock_hz()==233333333))return false;
    b.reset();if(!check(b.gpu.engines==engine_mask && !b.gpu.irq() && !b.gpu.ptimer.counter))return false;
    return true;
}
