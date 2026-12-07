template<class Check> bool gpu_video_tests(Check check) {
    using namespace NVxx;
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<core>(nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    const auto read=[&](u32 offset){return gpu.read(0x8000+offset,4,value);};
    const auto write=[&](u32 offset,u32 data){return gpu.write(0x8000+offset,4,data);};
    if(!check(read(0x88) && value==0 && read(0x8c) && value==0))return false;
    // Preserve the other bank's fields during the driver's paired RMWs.
    write(0x88,0x400);read(0x88);write(0x88,(value&0xf43fffff)|0x04000000);
    if(!check(read(0x88) && value==0x04000400 && read(0x8c) && value==0))return false;
    write(0x8c,0x400);read(0x8c);write(0x8c,(value&0xf40fffff)|0x04000000);
    if(!check(read(0x8c) && value==0x04000400))return false;
    if(!check(!read(0x910) && write(0x910,0x1000) && read(0x910) && value==0x1000 && !read(0x914)))return false;
    if(!check(write(0x914,0x22001234) && read(0x910) && value==0x1000 && read(0x914) && value==0x22001234))return false;
    if(!check(write(0x928,0xffffffff) && write(0x92c,0x1e00280) && read(0x928) && value==0xffffffff && read(0x92c) && value==0x1e00280))return false;
    if(!check(write(0x938,0x100000) && write(0x93c,0x80000) && read(0x938) && value==0x100000 && read(0x93c) && value==0x80000))return false;
    if(!check(!read(0xb00) && write(0xb00,0xabcdef) && read(0xb00) && value==0xabcdef))return false;
    if(!check(!read(0x960) && !write(0x8fc,1) && !write(0x800,1) && !gpu.write(0x8910,2,7) && !gpu.read(0x8911,4,value)))return false;
    // A bank is submitted only once all of it is written, in a 4:2:2 colour with the neutral colour
    // adjustment; the next vertical blank takes it for display, clears its BUFFER bit and raises
    // its interrupt. STOP ends the display at the following blank.
    write(0x140,~0u);gpu.write(regs::PMC_INTR_ENABLE,4,1);
    if(!check(read(0x140) && value==0x11 && !gpu.irq() && !write(0x700,1) && !write(0x700,0x10) && !write(0x700,2) && read(0x700) && value==0))return false;
    const auto bank=[&](u32 n,u32 format,u32 luminance) {
        const u32 values[12]{0,0x07ffffff,luminance,0x1000,0x100000,0x00020004,0,0x100000,0x100000,0x00010002,0x00020004,format};
        for(u32 field=0;field<12;++field)write(0x900+field*8+n*4,values[field]);
    };
    bank(0,0x10008,0x2000);
    if(!check(!write(0x700,1) && gpu.pvideo.shown<0))return false;
    bank(0,0x10008,0x1000);
    if(!check(write(0x700,1) && read(0x700) && value==1 && gpu.pvideo.shown<0 && !gpu.irq()))return false;
    gpu.vblank();
    if(!check(gpu.pvideo.shown==0 && read(0x700) && value==0 && read(0x100) && value==1 && gpu.irq()))return false;
    write(0x100,1);
    if(!check(write(0x704,1) && read(0x704) && value==1 && !write(0x704,2)))return false;
    gpu.vblank();
    if(!check(gpu.pvideo.shown<0 && !gpu.irq() && write(0x704,0)))return false;
    // The display composites the shown bank: here a 4x2 YUYV image at 0x100000 (pitch 8) shown at
    // (2,1) 4x2, 1:1, over an 8x4 frame, BT.601 studio swing. With DISPLAY (FORMAT bit 20) only
    // pixels holding COLOR_KEY show it.
    std::vector<u8> memory(0x100010);
    const u8 yuyv[16]{235,128,16,128,81,90,145,240,235,128,235,128,16,128,16,128};
    std::memcpy(memory.data()+0x100000,yuyv,sizeof yuyv);
    std::array<u32,32> frame;frame.fill(0xff123456);frame[8*1+3]=0xff00ff00;
    write(0x700,1);gpu.vblank();write(0x100,1);
    gpu.pvideo.composite({memory.data(),memory.size(),frame.data(),8,8,4});
    if(!check(frame[8+2]==0xffffffff && frame[8+3]==0xff000000 && frame[8+4]==0xffff0000 && frame[8+5]==0xffff4a4a &&
              frame[16+2]==0xffffffff && frame[16+5]==0xff000000 && frame[0]==0xff123456 && frame[8+6]==0xff123456))return false;
    bank(0,0x110008,0x1000);write(0xb00,0x00ff00);write(0x700,1);gpu.vblank();write(0x100,1);
    frame.fill(0xff123456);frame[8*1+3]=0xff00ff00;
    gpu.pvideo.composite({memory.data(),memory.size(),frame.data(),8,8,4});
    if(!check(frame[8+3]==0xff000000 && frame[8+2]==0xff123456 && frame[16+2]==0xff123456))return false;
    write(0x704,1);gpu.vblank();write(0x704,0);
    // Inject the future producer's event latch to exercise masking and W1C.
    gpu.pvideo.pending=0x11;
    if(!check(gpu.irq() && gpu.interrupt_status()==regs::pmc_pvideo && write(0x100,1) && read(0x100) && value==0x10 && gpu.irq()))return false;
    write(0x140,1);if(!check(!gpu.irq() && gpu.pvideo.pending==0x10))return false;
    write(0x140,0x10);write(0x100,0x10);if(!check(!gpu.irq() && !gpu.pvideo.pending))return false;
    if(!check(gpu.read(regs::PCRTC_RASTER,4,value) && value==0 && gpu.read(regs::PCRTC_RASTER,4,value) && value==1 && gpu.write(regs::PCRTC_START,4,0x00112233) && gpu.read(regs::PCRTC_START,4,value) && value==0x00112233)){std::printf("DBG pv A\n");return false;}
    {
        const bool w1=gpu.write(regs::PCRTC_START,4,0xffffffff);
        const bool s1=gpu.pcrtc.start==0x07ffffff;
        const bool w2=gpu.write(regs::PCRTC_START,2,1);
        const bool s2=gpu.pcrtc.start==0x07ff0001;
        gpu.write(regs::PCRTC_START,4,0xffffffff);
        if(!check(w1 && s1 && w2 && s2))return false;
    }
    gpu.pvideo.pending=0x11;gpu.set_engines(gpu.engines&~regs::engine_video);
    if(!check(read(0x88) && value==0 && !write(0x88,3) && !gpu.pvideo.pending && !gpu.pvideo.buffers[0].configured && gpu.pcrtc.start==0x07ffffff))return false;
    gpu.set_engines(regs::engine_mask);if(!check(read(0x88) && value==0 && !read(0x910)))return false;
    write(0x88,0xff);gpu.reset();
    return check(read(0x88) && value==0 && !gpu.pcrtc.start && !gpu.pcrtc.raster && !gpu.irq());
}
