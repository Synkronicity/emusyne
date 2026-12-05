template<class Check> bool gpu_graph_control_tests(Check check) {
    using namespace NVxx;
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<core>(nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    if(!check(!gpu.read(0x400080,4,value) && !gpu.read(0x400084,4,value)))return false;
    gpu.write(0x400780,4,0x110a);
    if(!check(gpu.write(0x400080,4,0) && gpu.read(0x400080,4,value) && value==0 && gpu.pgraph.table_offset()==0x110a0))return false;
    gpu.write(0x400084,4,0x00118700);gpu.write(0x40008c,4,0xf3de0479);
    // DEBUG_0 bits 16-18: the context-switch handlers' selective resets, read back until zero is written again.
    if(!check(gpu.write(0x400080,4,0x70000) && gpu.read(0x400080,4,value) && value==0x70000 && gpu.write(0x400080,4,0) && gpu.read(0x400080,4,value) && value==0))return false;
    if(!check(!gpu.write(0x400080,4,0x80000) && !gpu.write(0x400080,4,0xffffffff) && gpu.pgraph.control.values[graphics_control::debug1]==0x00118700 && gpu.pgraph.control.values[graphics_control::debug3]==0xf3de0479 && gpu.pgraph.table_offset()==0x110a0))return false;
    // DEBUG_1 bit 24 invalidates the vertex cache and reads back clear.
    if(!check(gpu.write(0x400084,4,0x01118700) && gpu.read(0x400084,4,value) && value==0x00118700 && !gpu.write(0x40008c,2,0)))return false;
    gpu.write(0x400b80,4,0x45ead10e);gpu.write(0x400b84,4,0);gpu.write(0x400b88,4,0);
    if(!check(gpu.read(0x400b80,4,value) && value==0x45ead10e && gpu.read(0x400b84,4,value) && value==0 && gpu.read(0x400b8c,4,value) && value==0 && !gpu.read(0x400880,4,value))){std::printf("DBG gc11: %d %d %d\n",gpu.read(0x400b80,4,value),gpu.read(0x400b84,4,value),gpu.read(0x400b8c,4,value));return false;}
    if(!check(gpu.read(0x400700,4,value) && value==0 && gpu.read(0x400720,4,value) && value==0 && gpu.write(0x400720,4,1) && gpu.pgraph.fifo_access==1 && !gpu.write(0x400720,4,3) && !gpu.write(0x400788,4,1)))return false;
    gpu.write(regs::PMC_INTR_ENABLE,4,1);gpu.pgraph.pending=0x00101000;
    if(!check(!gpu.irq() && gpu.read(0x400100,4,value) && value==0x00101000))return false;
    gpu.write(0x400140,4,0x1000);
    if(!check(gpu.irq() && gpu.interrupt_status()==regs::pmc_pgraph))return false;
    gpu.write(regs::PMC_INTR,4,regs::pmc_pgraph);
    if(!check(gpu.pgraph.pending==0x00101000 && gpu.irq()))return false;
    gpu.write(0x400100,4,0x1000);
    if(!check(gpu.pgraph.pending==0x00100000 && !gpu.irq()))return false;
    gpu.write(0x400140,4,~0u);
    if(!check(gpu.read(0x400140,4,value) && value==graphics::interrupt_mask && gpu.irq()))return false;
    gpu.write(0x400140,4,0);if(!check(!gpu.irq() && gpu.pgraph.pending==0x00100000))return false;
    gpu.write(0x400140,4,0x00100000);gpu.write(0x400100,4,0x00100000);
    if(!check(!gpu.irq() && !gpu.pgraph.pending))return false;
    gpu.pgraph.pending=0x1000;gpu.pvideo.pending=1;gpu.pvideo.enable=1;
    gpu.pfifo.cache.dma_get=0x123400;gpu.set_engines(gpu.engines&~regs::engine_graph);
    if(!check(!gpu.pgraph.pending && !gpu.pgraph.enable && !gpu.pgraph.control.written && !gpu.pgraph.control.reset_released && !gpu.pgraph.table_written && gpu.pfifo.cache.dma_get==0x123400 && gpu.irq() && gpu.interrupt_status()==regs::pmc_pvideo))return false;
    gpu.set_engines(regs::engine_mask);
    if(!check(!gpu.read(0x400084,4,value) && !gpu.read(0x400080,4,value) && gpu.read(0x400100,4,value) && value==0))return false;
    gpu.write(0x400080,4,0);gpu.write(0x400084,4,0x118700);gpu.reset();
    return check(!gpu.pgraph.control.written && !gpu.pgraph.control.reset_released && !gpu.irq());
}
