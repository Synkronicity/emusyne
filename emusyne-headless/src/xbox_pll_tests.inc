template<class Check> bool gpu_pll_tests(Check check) {
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<NVxx::core>(NVxx::nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    const auto read=[&](u32 offset){return gpu.read(offset,4,value);};
    const auto write=[&](u32 offset,u32 data){return gpu.write(offset,4,data);};
    if(!check(read(0x680504) && value==0 && !gpu.mpll.written && gpu.memory_clock_hz()==0))return false;
    write(0x680500,0x11c01);write(0x68050c,0x400);write(0x680504,0x11801);
    if(!check(gpu.core_clock_hz()==233333333 && gpu.memory_clock_hz()==0 && read(0x680504) && value==0x11801))return false;
    write(0x68050c,0x500);
    if(!check(gpu.memory_clock_hz()==200000000 && gpu.core_clock_hz()==233333333))return false;
    write(0x680504,0x21801);
    if(!check(gpu.memory_clock_hz()==100000000 && gpu.core_clock_hz()==233333333))return false;
    write(0x680504,0x10c01);if(!check(gpu.memory_clock_hz()==100000000))return false;
    write(0x680504,0x11802);if(!check(gpu.memory_clock_hz()==100000000))return false;
    write(0x680504,0x11800);if(!check(gpu.memory_clock_hz()==0))return false;
    write(0x680504,0x10001);if(!check(gpu.memory_clock_hz()==0))return false;
    write(0x680504,0x11801);
    if(!check(!write(0x680504,0x80000000) && read(0x680504) && value==0x11801 && gpu.memory_clock_hz()==200000000))return false;
    if(!check(!gpu.write(0x680507,2,0) && !gpu.read(0x680505,4,value) && read(0x680510) && value==0))return false;
    if(!check(gpu.read(0x680505,1,value) && value==24 && gpu.read(0x680505,2,value) && value==0x118))return false;
    if(!check(gpu.write(0x680505,1,12) && read(0x680504) && value==0x10c01 && gpu.memory_clock_hz()==100000000))return false;
    if(!check(gpu.write(0x680504,2,0x1801) && read(0x680504) && value==0x11801 && gpu.memory_clock_hz()==200000000))return false;
    if(!check(!gpu.write(0x680507,1,1) && read(0x680504) && value==0x11801))return false;
    if(!check(gpu.write(0x68050d,1,4) && gpu.core_clock_hz()==233333333 && !gpu.memory_clock_hz()))return false;
    write(0x68050c,0x400);if(!check(gpu.memory_clock_hz()==0 && gpu.core_clock_hz()==233333333))return false;
    write(0x200,0);if(!check(read(0x680504) && value==0x11801 && gpu.core_clock_hz()==233333333))return false;
    if(!check(read(0x680508) && value==0x3c20d && gpu.read(0x680509,1,value) && value==0xc2))return false;
    if(!check(gpu.write(0x680509,1,0x54) && read(0x680508) && value==0x3540d))return false;
    if(!check(gpu.write(0x680508,2,0x1801) && read(0x680508) && value==0x31801))return false;
    if(!check(!write(0x680508,0x80000) && !gpu.write(0x68050b,2,0) && read(0x680508) && value==0x31801))return false;
    if(!check(read(0x680504) && value==0x11801 && gpu.core_clock_hz()==233333333))return false;
    gpu.reset();if(!check(read(0x680504) && value==0 && !gpu.mpll.written && !gpu.memory_clock_hz() && !gpu.core_clock_hz()))return false;
    if(!check(read(0x680508) && value==0x3c20d))return false;
    return true;
}
