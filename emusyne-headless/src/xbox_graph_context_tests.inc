template<class Check> bool gpu_graph_context_tests(Check check) {
    using namespace NVxx;
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<core>(nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    if(!check(!gpu.read(0x400780,4,value) && !gpu.read(0x400784,4,value)))return false;
    if(!check(gpu.write(0x400780,4,0x110a) && gpu.pgraph.table_offset()==0x110a0 && gpu.read(0x400780,4,value) && value==0x110a))return false;
    if(!check(gpu.write(0x400784,4,0x2345) && gpu.pgraph.context_offset()==0x23450 && gpu.pgraph.table_offset()==0x110a0))return false;
    if(!check(!gpu.write(0x400780,4,0x10000) && !gpu.write(0x400784,2,1) && !gpu.write(0x400781,4,1) && gpu.pgraph.table_offset()==0x110a0 && gpu.pgraph.context_offset()==0x23450))return false;
    // The transfer commands load (1) and save (2) the image at the pointer: NV2A's driver switches contexts. Nothing
    // else is a command, and 788h does not read back.
    std::vector<u8> ram(64*1024*1024);gpu.port.context=&ram;gpu.port.memory=[](void *c){return static_cast<std::vector<u8> *>(c)->data();};
    if(!check(gpu.write(0x400788,4,1) && gpu.write(0x400788,4,2) && !gpu.write(0x400788,4,3) && !gpu.read(0x400788,4,value) && gpu.pgraph.context_offset()==0x23450))return false;
    if(!check(gpu.write(0x400720,4,0) && !gpu.pgraph.fifo_access && gpu.write(0x400720,4,1) && gpu.pgraph.fifo_access==1 && !gpu.write(0x400720,4,5) && gpu.read(0x401780,4,value) && value==0 && !gpu.write(0x410780,4,1)))return false;
    gpu.write(0x3210,4,0x20);gpu.pvideo.burst=0x04000400;
    gpu.set_engines(gpu.engines&~regs::engine_graph);
    if(!check(!gpu.pgraph.table_written && !gpu.pgraph.pointer_written && gpu.read(0x400780,4,value) && value==0 && !gpu.write(0x400780,4,1) && gpu.pfifo.cache.put==0x20 && gpu.pvideo.burst==0x04000400))return false;
    gpu.set_engines(regs::engine_mask);gpu.write(0x400780,4,0x110a);gpu.set_engines(regs::engine_mask);
    if(!check(gpu.read(0x400780,4,value) && value==0x110a))return false;
    // CACHE and DMA pointers are distinct. None advances on configuration or reads.
    gpu.write(0x3270,4,0x10);gpu.write(0x3240,4,0x123400);gpu.write(0x3244,4,0x120000);
    gpu.write(0x2504,4,0x80000002);gpu.write(0x250c,4,0x55555555);
    if(!check(gpu.read(0x3210,4,value) && value==0x20 && gpu.read(0x3270,4,value) && value==0x10 && gpu.pfifo.cache.dma_put==0x123400 && gpu.pfifo.cache.dma_get==0x120000 && gpu.pfifo.cache.channel_mode==0x80000002 && gpu.pfifo.cache.channel_size==0x55555555))return false;
    if(!check(!gpu.write(0x3210,4,0x400) && !gpu.write(0x3270,4,3) && !gpu.write(0x3240,4,0x20000000) && !gpu.write(0x3244,2,0) && gpu.pfifo.cache.put==0x20 && gpu.pfifo.cache.get==0x10 && gpu.pfifo.cache.dma_put==0x123400 && gpu.pfifo.cache.dma_get==0x120000))return false;
    gpu.write(0x3058,4,0x12345);gpu.write(0x3258,4,0x1abcd);gpu.write(0x3258,4,0);
    if(!check(gpu.read(0x3058,4,value) && value==0x12345 && gpu.read(0x3258,4,value) && value==0 && !gpu.write(0x3058,4,0x20000)))return false;
    gpu.write(0x2410,4,0x1ff8);gpu.write(0x2420,4,0x2000);
    if(!check(gpu.pfifo.cache.runout_put==0x1ff8 && gpu.pfifo.cache.runout_get==0x2000 && !gpu.write(0x2410,4,1) && !gpu.write(0x2420,4,0x4000)))return false;
    gpu.write(0x3228,4,0x20042001);
    if(!check(gpu.read(0x3228,4,value) && value==0x20042001 && !gpu.write(0x3228,4,2) && !gpu.write(0x3228,4,0x10000)))return false;
    if(!check(gpu.write(0x2508,4,1) && gpu.pfifo.cache.execution==1 && gpu.write(0x3220,4,1) && gpu.pfifo.cache.dma_push==1 && !gpu.write(0x3220,4,0x100000) && gpu.write(0x3250,4,1) && gpu.pfifo.cache.pull0==1 && gpu.write(0x2500,4,1) && gpu.pfifo.cache.caches==1 && !gpu.irq()))return false;
    gpu.set_engines(gpu.engines&~regs::engine_fifo);
    if(!check(!gpu.pfifo.cache.put && !gpu.pfifo.cache.get && !gpu.pfifo.cache.dma_get && !gpu.pfifo.cache.hash0 && !gpu.pfifo.cache.channel_mode && gpu.pgraph.table_offset()==0x110a0))return false;
    gpu.reset();return check(!gpu.pgraph.table_written && !gpu.pgraph.pointer_written && !gpu.pfifo.cache.dma_state);
}
