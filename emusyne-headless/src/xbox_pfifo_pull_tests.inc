template<class Check> bool gpu_pfifo_pull_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto config=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80000000|offset,4);b.write_io(0xcfc,value,4);};
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfd000000+offset,value,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    auto &f=b.gpu.pfifo.cache;
    b.agp.command=2;b.agp.memory=0xfdf0fd00;
    b.gpu.set_engines(NVxx::regs::engine_mask);
    // RAMIN DMA object at instance 0x100: 4 KiB buffer at RAM 0x00200000.
    write(0x700100,0x00000002);
    write(0x700104, 0xfff);write(0x700108, 0x00200003);    // Context image at instance 0x200: class 0x97 plus opaque words.
    write(0x700200, 0x97);write(0x700204, 0x11111111);
    write(0x700208, 0x22222222);write(0x70020c, 0x33333333);
    // Push program: SET_OBJECT, then an increasing NOTIFY-sized passage.
    const u32 push=0x00200000;
    b.write_memory(push+0x0,(1u<<18)|0,4);          // count=1, method=0, subch=0
    b.write_memory(push+0x4,0x00000200,4);          // bind instance 0x200
    b.write_memory(push+0x8,(1u<<18)|0x1810,4);     // count=1, method=0x1810
    b.write_memory(push+0xc,0x12345678,4);          // notify data
    b.write_memory(push+0x10,(1u<<18)|0x1814,4);    // count=1, method=0x1814
    b.write_memory(push+0x14,0xfeedbeef,4);
    // Enable CACHE1 DMA pushing on channel 0, and PGRAPH's FIFO access as the kernel does.
    write(0x400720,1);
    // Channel 0's graphics context current, as the kernel's context-switch handler leaves it once it has loaded it.
    write(0x400148,0);write(0x400144,0x10010100);
    write(0x2500,1);write(0x2504,1);write(0x2508,1);
    write(0x3200,1);write(0x3204,0x00000100);write(0x3220,1);
    write(0x322c,0x00000010); // dma instance 0x100 >> 4
    if(!check(!f.dma_get && !f.dcount && !b.gpu.pgraph.evidence.methods))return false;
    write(0x3240,0x18);
    if(!check(f.dma_get==0x18 && f.dcount==1 && b.gpu.pgraph.evidence.methods==3 &&
              b.gpu.pgraph.context_cache[0][0]==0x97 && b.gpu.pgraph.context_cache[0][4]==0x200 &&
              b.gpu.pgraph.evidence.last_subchannel==0))return false;
    // A low-mark command stalls the pusher between MMIO kicks.
    write(0x3214,0x10);write(0x3240,0x1c);
    if(!check(f.dma_get==0x18 && f.dcount==1))return false;
    write(0x3214,0);write(0x3240,0x1c);
    if(!check(f.dma_get==0x1c && f.dcount==0 && b.gpu.pgraph.evidence.methods==3))return false;
    if(!check((b.read_memory(0xfd003214,4)&0x10)!=0))return false;
    // An out-of-range PUT latches a protection error and halts dispatch.
    write(0x3240,0x2000);
    if(!check(f.dma_get==0x1c && (f.dma_state&0xe0000000u)==(6u<<29)))return false;
    f.dma_state&=~0xe0000000u;
    // CALL stores the return address; RETURN resumes past it.
    b.write_memory(push+0x1c,0x00000102,4);         // CALL 0x100
    b.write_memory(push+0x100,0x00020000,4);        // RETURN
    b.write_memory(push+0x20,(1u<<18)|0x1818,4);    // next passage
    b.write_memory(push+0x24,0xabcdef01,4);
    write(0x3240,0x28);
    if(!check(f.dma_get==0x28 && b.gpu.pgraph.evidence.methods==4 && f.dcount==1 && f.subroutine==0))return false;
    // JUMP rewinds the stream and records the shadow address.
    b.write_memory(push+0x28,0x00000101,4);         // JUMP 0x100
    b.write_memory(push+0x100,(1u<<18)|0x1820,4);
    b.write_memory(push+0x104,0x13579bdf,4);
    write(0x3240,0x108);
    if(!check(f.dma_get==0x108 && b.gpu.pgraph.evidence.methods==5 && b.read_memory(0xfd0032a4,4)==0x2c))return false;
    // Documented PRAMDAC surface: cold-zero retention, immediate PLL lock
    // profile, and the undocumented 6A0 read documented as reference zero.
    const auto pr=[&](u32 offset){return b.read_memory(0xfd680000+offset,4);};
    if(!check(pr(0x6a0)==0 && pr(0x600)==0 && pr(0x800)==0 && !b.refusal.valid))return false;
    if(!check((pr(0x514)&0xf8000000u)==0xf8000000u))return false;
    const auto pw=[&](u32 offset,u32 value){b.write_memory(0xfd680000+offset,value,4);};
    pw(0x600,0x1000);pw(0x800,0x019f017f);pw(0x818,0x01930193);pw(0x838,0x07fffffb);
    if(!check(pr(0x600)==0x1000 && pr(0x800)==0x019f017f && pr(0x818)==0x01930193 && pr(0x838)==0x07fffffb && !b.refusal.valid))return false;
    pw(0x514,0);pw(0x500,0x00000001);
    if(!check(pr(0x514)!=0 && pr(0x600)==0x1000 && !b.refusal.valid))return false;
    pw(0x880,0x21121111);
    if(!check(pr(0x880)==0 && pr(0x884)==0 && !b.refusal.valid))return false;
    b.write_memory(0xfd0c03c3,1,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03c3,1)==1 && b.gpu.video_subsystem==1))return false;
    b.write_memory(0xfd0c03c3,0,1);
    if(!check(!b.refusal.valid && !b.gpu.video_subsystem))return false;
    b.stopped=b.refusal={};b.write_memory(0xfd0c03c3,2,1);
    if(!check(b.refusal.valid && !b.gpu.video_subsystem))return false;
    b.stopped=b.refusal={};
    b.write_memory(0xfd0c03c2,0xe3,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03cc,1)==0xe3))return false;
    b.write_memory(0xfd0c03c2,0xf3,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03cc,1)==0xe3))return false;
    b.write_memory(0xfd0c03c4,0,1);b.write_memory(0xfd0c03c5,0x37,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03c5,1)==0x03 && b.gpu.vga.seq[0]==0x03))return false;
    b.write_memory(0xfd0c03ce,4,1);b.write_memory(0xfd0c03cf,0x1f,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03cf,1)==0x03 && b.gpu.vga.gfx[4]==0x03))return false;
    b.write_memory(0xfd0c03c0,0x10,1);b.write_memory(0xfd0c03c0,0x61,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03c1,1)==0x61 && b.gpu.vga.attr[0x10]==0x61))return false;
    b.write_memory(0xfd6013c0,0x10,1);b.write_memory(0xfd6013c0,0x61,1);
    if(!check(!b.refusal.valid && b.gpu.vga.attr_index==0x30 && b.gpu.vga.attr[0x10]==0x61))return false;
    b.write_memory(0xfd6013c0,0x01,1);
    if(!check(!b.refusal.valid && b.gpu.vga.attr_flip_flop==1 && b.read_memory(0xfd6013da,1)==1 && b.gpu.vga.attr_flip_flop==0))return false;
    b.gpu.vga.retrace_flip=0;u32 sr=0;
    if(!check(b.gpu.read(0x6013da,1,sr) && sr==1))return false;
    if(!check(b.gpu.read(0x6013da,1,sr) && sr==9))return false;
    if(!check(b.gpu.read(0x6013da,1,sr) && sr==1))return false;
    b.write_memory(0xfd0c03c8,2,1);b.write_memory(0xfd0c03c9,0xaa,1);b.write_memory(0xfd0c03c9,0x55,1);b.write_memory(0xfd0c03c9,0xff,1);
    b.write_memory(0xfd0c03c7,2,1);
    if(!check(!b.refusal.valid && b.read_memory(0xfd0c03c9,1)==0xaa && b.read_memory(0xfd0c03c9,1)==0x55 && b.read_memory(0xfd0c03c9,1)==0xff && b.gpu.vga.palette[6]==0xaa && b.gpu.vga.palette[8]==0xff))return false;
    // Semaphore completion plumbing: RAMHT-resolved DMA object plus offset;
    // the release stores its parameter into guest RAM.
    b.stopped=b.refusal={};
    write(0x2210,0x20);                          // RAMHT: base field -> RAMIN 0x2000, 4K
    write(0x702918,0x123);write(0x70291c,0x80000018); // handle 0x123 -> instance 0x180
    write(0x700180,0x2);write(0x700184,0xfff);  // DMA object: class 2, local target; limit
    write(0x700188,0x00400003);                 // page entry: frame 0x00400000, present, writable
    b.write_memory(push+0x110,(1u<<18)|0x1a4,4);b.write_memory(push+0x114,0x123,4);
    b.write_memory(push+0x118,(1u<<18)|0x1d6c,4);b.write_memory(push+0x11c,0x10,4);
    b.write_memory(push+0x120,(1u<<18)|0x1d70,4);b.write_memory(push+0x124,0xdeadbeef,4);
    write(0x3240,0x128);
    if(!check(!b.refusal.valid && f.dma_get==0x128 && b.gpu.pgraph.dma_semaphore==0x180 &&
              b.gpu.pgraph.semaphore_offset==0x10 && b.read_memory(0x400010,4)==0xdeadbeef))return false;
    b.write_memory(push+0x128,(1u<<18)|0x100,4);b.write_memory(push+0x12c,5,4);
    write(0x3240,0x130);
    if(!check(!b.refusal.valid && (b.gpu.pgraph.pending&NVxx::graphics::intr_error)))return false;
    b.reset();if(!check(!b.gpu.pfifo.cache.caches && !b.gpu.pgraph.evidence.methods))return false;
    return true;
}