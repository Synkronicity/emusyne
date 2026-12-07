template<class Check> bool gpu_fifo_tests(XBOX::core &b,Check check) {
    b.reset();
    using namespace NVxx::regs;
    const auto config=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80000000|offset,4);b.write_io(0xcfc,value,4);};
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfd000000+offset,value,4);};
    const auto read=[&](u32 offset){return b.read_memory(0xfd000000+offset,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0x10010,0xfd000000);
    config(0xf004,2);config(0x10004,2);config(0x868,5u<<16);
    auto &fifo=b.gpu.pfifo;
    u32 value=0;
    if(!check(!b.gpu.read(0x2210,4,value) && !b.gpu.read(0x2214,4,value) && !b.gpu.read(0x2218,4,value)))return false;
    write(0x2210,0x03000100);write(0x2214,0x00890110);write(0x2218,0x00010120);
    if(!check(read(0x2210)==0x03000100 && fifo.hash_base()==0x10000 && fifo.hash_bytes()==4096 && fifo.hash_search()==128))return false;
    if(!check(read(0x2214)==0x00890110 && fifo.context_base()==0x11000 && read(0x2218)==0x10120 && fifo.runout_base()==0x12000 && fifo.runout_bytes()==8192))return false;
    for(u32 n=0;n<4;++n) {
        write(0x2210,(n<<24)|(n<<16)|0x1f0);
        if(!check(fifo.hash_base()==0x1f000 && fifo.hash_bytes()==(4096u<<n) && fifo.hash_search()==(16u<<n)))return false;
    }
    write(0x2214,0x008a0104);write(0x2218,0x1fe);
    if(!check(fifo.context_base()==0x10400 && fifo.runout_base()==0x1fe00 && fifo.runout_bytes()==512))return false;
    if(!check(!b.gpu.write(0x2210,4,0x04000000) && !b.gpu.write(0x2214,4,2) && !b.gpu.write(0x2218,4,1) && fifo.ramht==0x030301f0 && fifo.ramfc==0x008a0104 && fifo.ramro==0x1fe))return false;
    if(!check(!b.gpu.write(0x2210,1,0) && !b.gpu.read(0x2211,4,value) && !b.gpu.write(0x3218,4,0) && b.gpu.write(0x2500,4,1) && fifo.cache.caches==1 && fifo.ramht==0x030301f0))return false;
    // Inject real event classes to test routing independently of the pending
    // command engine. Enabling or masking events must not erase their latches.
    fifo.pending=0x1001;write(0x140,1);
    if(!check(read(0x2100)==0x1001 && !b.gpu.irq()))return false;
    write(0x2140,0x1000);
    if(!check(read(0x100)==pmc_pfifo && b.gpu.irq() && (b.lpc.pic[0].level&0x20)))return false;
    write(0x100,pmc_pfifo);write(0x2100,1);
    if(!check(read(0x2100)==0x1000 && b.gpu.irq()))return false;
    write(0x2140,0);if(!check(!b.gpu.irq() && !(b.lpc.pic[0].level&0x20) && read(0x2100)==0x1000))return false;
    write(0x2140,0xffffffff);write(0x2100,0xffffefff);
    if(!check(read(0x2140)==0x01111111 && b.gpu.irq()))return false;
    b.gpu.pcrtc.pending=1;write(0x600140,1);write(0x2100,0x1000);
    if(!check(read(0x100)==pmc_pcrtc && b.gpu.irq() && !fifo.pending))return false;
    fifo.pending=1;write(0x200,engine_mask&~engine_fifo);
    if(!check(!fifo.configured && !fifo.pending && !fifo.enable && b.gpu.irq() && read(0x100)==pmc_pcrtc))return false;
    // Off: its registers read 0 (pbkit's interrupt handler reads DEBUG_0 there), its writes are refused.
    if(!check(b.gpu.read(0x2100,4,value) && value==0 && !b.gpu.write(0x2210,4,0) && !b.gpu.write(0x3210,4,0)))return false;
    write(0x200,engine_mask);
    if(!check(read(0x2100)==0 && !b.gpu.read(0x2210,4,value) && !b.stopped.valid))return false;
    write(0x2210,0x03000100);write(0x200,engine_mask);
    if(!check(read(0x2210)==0x03000100))return false;
    b.reset();if(!check(!fifo.configured && !fifo.pending && !fifo.enable && !b.gpu.irq()))return false;
    return true;
}
