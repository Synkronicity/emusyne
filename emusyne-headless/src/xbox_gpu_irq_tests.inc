template<class Check> bool gpu_irq_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto config=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80000000|offset,4);b.write_io(0xcfc,value,4);};
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfd000000+offset,value,4);};
    const auto read=[&](u32 offset){return b.read_memory(0xfd000000+offset,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    if(!check(read(0x100)==0 && read(0x140)==0 && read(0x600100)==0 && read(0x600140)==0 && !b.gpu.irq()))return false;
    // Inject a vblank source independently of the unfinished scanout producer.
    b.gpu.pcrtc.pending=1;write(0x140,1);
    if(!check(read(0x600100)==1 && read(0x100)==0 && !b.gpu.irq() && !(b.lpc.pic[0].level&0x20)))return false;
    write(0x600140,1);
    if(!check(read(0x100)==0x1000000 && b.gpu.irq() && (b.lpc.device_irqs.IF&1) && (b.lpc.pic[0].level&0x20)))return false;
    write(0x100,0x1000000);write(0x600100,0);
    if(!check(read(0x600100)==1 && b.gpu.irq()))return false;
    write(0x140,0);
    if(!check(read(0x100)==0x1000000 && !b.gpu.irq() && !(b.lpc.pic[0].level&0x20)))return false;
    write(0x140,1);write(0x600140,0);
    if(!check(read(0x600100)==1 && read(0x100)==0 && !b.gpu.irq()))return false;
    write(0x600140,1);config(0x868,7u<<16);
    if(!check(!(b.lpc.pic[0].level&0x20) && (b.lpc.pic[0].level&0x80)))return false;
    // A shared physical source keeps the PIC pin high after GPU acknowledgement.
    b.lpc.set_irq(7,true);write(0x600100,1);
    if(!check(!b.gpu.irq() && !(b.lpc.device_irqs.IF&1) && (b.lpc.pic[0].level&0x80) && read(0x100)==0))return false;
    b.lpc.set_irq(7,false);if(!check(!(b.lpc.pic[0].level&0x80)))return false;
    write(0x100,0x80000000);
    if(!check(read(0x100)==0x80000000 && !b.gpu.irq()))return false;
    write(0x140,2);
    if(!check(b.gpu.irq() && (b.lpc.pic[0].level&0x80)))return false;
    b.gpu.pcrtc.pending=1;write(0x600140,1);write(0x100,0);
    if(!check(read(0x100)==0x1000000 && !b.gpu.irq() && !(b.lpc.pic[0].level&0x80)))return false;
    write(0x140,1);if(!check(b.gpu.irq()))return false;
    write(0x600100,0xfffffffe);if(!check(b.gpu.irq() && read(0x600100)==1))return false;
    write(0x600100,0xffffffff);if(!check(!b.gpu.irq() && !read(0x600100)))return false;
    write(0x600140,0xffffffff);write(0x140,0xffffffff);
    if(!check(read(0x600140)==1 && read(0x140)==3 && !b.refusal.valid))return false;
    for(u32 offset:{0x101u,0x144u,0x600104u,0x600144u}) {
        read(offset);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={};
    }
    b.write_memory(0xfd600140,0,1);
    if(!check(!b.refusal.valid && b.gpu.pcrtc.enable==0 &&
              b.read_memory(0xfd600140,1)==0))return false;
    b.reset();if(!check(!b.gpu.irq() && !b.gpu.interrupt_status() && !b.lpc.device_irqs.IF))return false;
    // Free-running vblank producer: one latch per NTSC frame (60000/1001 Hz), delivered on
    // the PCRTC line once enabled, without masking the latch itself.
    const auto frame=[](u64 n){return XBOX::core::timing_hz*1001*n/60000;};
    b.reset();if(!check(!b.gpu_vblank_at))return false;
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    b.advance_devices(frame(1)-1);
    if(!check(b.gpu_vblank_at==frame(1) && !b.gpu.pcrtc.pending))return false;
    b.advance_devices(frame(1));
    if(!check(b.gpu_vblank_at==frame(2) && b.gpu.pcrtc.pending==1 && !b.gpu.irq()))return false;
    write(0x140,1);
    b.gpu.pcrtc.enable=1;b.advance_gpu(frame(1));
    if(!check(b.gpu.irq() && (b.lpc.device_irqs.IF&1)))return false;
    write(0x600100,1);
    if(!check(!b.gpu.pcrtc.pending && !b.gpu.irq()))return false;
    b.advance_devices(frame(2));
    if(!check(b.gpu.pcrtc.pending==1 && b.gpu.irq()))return false;
    b.gpu.pcrtc.enable=0;b.advance_gpu(frame(2));
    if(!check(b.gpu.pcrtc.pending==1 && !b.gpu.irq() && b.gpu_vblank_at==frame(3)))return false;
    b.reset();if(!check(!b.gpu_vblank_at && !b.gpu.pcrtc.pending))return false;
    return true;
    return true;
}
