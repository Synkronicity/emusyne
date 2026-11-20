template<class Check> bool gpu_crtc_tests(Check check) {
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<NVxx::core>(NVxx::nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    gpu.pcrtc.pending=1;
    if(!check(gpu.read(NVxx::regs::PCRTC_INTR,1,value)))return false;
    if(!check(value==1))return false;
    if(!check(gpu.write(NVxx::regs::PCRTC_INTR,1,1) && !gpu.pcrtc.pending))return false;
    if(!check(gpu.write(NVxx::regs::PCRTC_START,4,0x01234567)))return false;
    if(!check(gpu.write(NVxx::regs::PCRTC_START+1,1,0xab)))return false;
    if(!check(gpu.read(NVxx::regs::PCRTC_START,4,value) && value==0x0123ab67))return false;
    if(!check(gpu.read(NVxx::regs::PCRTC_START+1,2,value) && value==0x23ab))return false;
    if(!check(!gpu.read(NVxx::regs::PCRTC_INTR+3,2,value)))return false;
    gpu.pcrtc={};
    const auto select=[&](u8 index){return gpu.write(0x6013d4,1,index);};
    const auto read=[&](){return gpu.read(0x6013d5,1,value);};
    const auto write=[&](u8 byte){return gpu.write(0x6013d5,1,byte);};
    select(0x1f);if(!check(read() && value==0))return false;
    write(0x57);if(!check(read() && value==3 && gpu.prmcio.unlocked))return false;
    select(0x52);if(!check(read() && value==0 && write(4) && read() && value==4))return false;
    if(!check(gpu.read(0x6013b4,1,value) && value==0x52 && gpu.read(0x6013b4,2,value) && value==0x452))return false;
    if(!check(gpu.write(0x6013b4,2,0x991f) && !gpu.prmcio.unlocked && read() && value==0))return false;
    select(0x52);write(0xff);if(!check(!read() && gpu.prmcio.tv_latency==4))return false;
    if(!check(gpu.write(0x6013d4,2,0x571f) && gpu.write(0x6013d4,2,0x291b)))return false;
    select(0x20);if(!check(!read() && write(0x35) && read() && value==0x35 && gpu.prmcio.fifo_control==0x29))return false;
    select(0x21);if(!check(write(0xff) && read() && value==0xff && gpu.prmcio.extended[0x21]==0xff))return false;
    select(0x28);if(!check(write(0x00) && read() && value==0x00 && gpu.prmcio.extended[0x28]==0x00))return false;
    select(0x52);if(!check(read() && value==4))return false;
    select(0x1f);if(!check(!write(0x75) && read() && value==3))return false;
    const u8 old_index=gpu.prmcio.index;
    if(!check(!gpu.write(0x6013d4,2,0x751f) && gpu.prmcio.index==old_index && !gpu.write(0x6013d4,4,0x571f) && !gpu.write(0x6013d5,2,0x99)))return false;
    if(!check(!gpu.read(0x6013d6,1,value) && !gpu.write(0x6013d6,1,0) && !gpu.read(0x6013d4,4,value)))return false;
    // CRTC reset must not reset other engines or synthesize scanout events.
    gpu.write(0x680500,4,0x11c01);gpu.write(0x68050c,4,0x400);gpu.pcrtc.pending=1;
    gpu.set_engines(gpu.engines&~NVxx::regs::engine_crtc);
    if(!check(!gpu.prmcio.unlocked && !gpu.prmcio.tv_latency && !gpu.pcrtc.pending &&
              gpu.read(0x6013d4,1,value) && value==0 && gpu.core_clock_hz()==233333333))return false;
    gpu.set_engines(NVxx::regs::engine_mask);
    select(0x1f);if(!check(read() && value==0 && !gpu.prmcio.fifo_control_written))return false;
    write(0x57);select(0x52);write(7);gpu.reset();
    return check(!gpu.prmcio.unlocked && !gpu.prmcio.index && !gpu.prmcio.tv_latency);
}
