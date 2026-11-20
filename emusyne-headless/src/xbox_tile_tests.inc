template<class Check> bool gpu_tile_tests(Check check) {
    using namespace NVxx;
    // On the heap: the GPU (~370 KB) and its reset's temporaries overflow the 1 MB main stack.
    const auto owner=std::make_unique<core>(nv2a,64*1024*1024);auto &gpu=*owner;u32 value=0;
    if(!check(gpu.read(0x100244,4,value) && value==0 && gpu.read(0x400904,4,value) && value==0))return false;
    gpu.write(0x100244,4,0x001fffff);gpu.write(0x400904,4,0x002fffff);
    gpu.write(0x400750,4,0x00ea0030);gpu.write(0x400754,4,0x003fffff);
    if(!check(gpu.pfb.tiles.regions[0].limit==0x001fffff && gpu.pgraph.memory.tiles.regions[0].limit==0x002fffff && gpu.pgraph.rdi.memory.tiles.regions[0].limit==0x003fffff && gpu.pgraph.rdi.index==0x00ea0034))return false;
    gpu.write(0x400754,4,0x004fffff);gpu.write(0x400750,4,0x00ea0030);
    if(!check(gpu.read(0x400754,4,value) && value==0x003fffff && gpu.pgraph.rdi.index==0x00ea0034 && gpu.read(0x400754,4,value) && value==0x004fffff && gpu.pgraph.rdi.index==0x00ea0038))return false;
    gpu.write(0x400750,4,0x00ea006c);gpu.write(0x400754,4,0x500);
    if(!check(gpu.pgraph.rdi.memory.tiles.regions[7].pitch==0x500 && !gpu.pgraph.rdi.memory.tiles.regions[6].pitch && gpu.pgraph.rdi.index==0x00ea0070 && !gpu.write(0x400754,4,0) && gpu.pgraph.rdi.index==0x00ea0070))return false;
    gpu.write(0x10031c,4,0x4000000);gpu.write(0x40099c,4,0x8000000);
    gpu.write(0x400750,4,0x00ea00ac);gpu.write(0x400754,4,0x10000000);
    if(!check(gpu.pfb.tiles.compression[7]==0x4000000 && gpu.pgraph.memory.tiles.compression[7]==0x8000000 && gpu.pgraph.rdi.memory.tiles.compression[7]==0x10000000 && !gpu.pfb.tiles.compression[0]))return false;
    gpu.write(0x400750,4,0x00ea0000);gpu.write(0x400754,4,0x12345678);gpu.write(0x400754,4,0xabcdef01);
    gpu.write(0x4009a4,4,0x11111111);gpu.write(0x4009a8,4,0x22222222);
    if(!check(gpu.pgraph.rdi.index==0x00ea0008 && gpu.pgraph.rdi.memory.config0==0x12345678 && gpu.pgraph.rdi.memory.config1==0xabcdef01 && gpu.pgraph.memory.config0==0x11111111 && gpu.pgraph.memory.config1==0x22222222))return false;
    gpu.write(0x400750,4,0x00ea0010);
    // Base-and-flags words retain the raw value; bit0 is the VALID flag the
    // kernel programs and the base field spans bits14-25.
    if(!check(gpu.write(0x400754,4,0x03628001) && gpu.pgraph.rdi.memory.tiles.regions[0].base==0x03628001 &&
              gpu.write(0x100240,4,1) && gpu.pfb.tiles.regions[0].base==1 &&
              gpu.write(0x400900,4,2) && gpu.pgraph.memory.tiles.regions[0].base==2))return false;
    // Compression registers retain raw values (bit31 included); the boot
    // programs 0x84000000 at PFB+0x304. Pitch keeps its 0xff00 field mask.
    if(!check(gpu.write(0x100300,4,0x80000000) && gpu.pfb.tiles.compression[0]==0x80000000 &&
              gpu.write(0x40099c,4,0x80000000) && gpu.pgraph.memory.tiles.compression[7]==0x80000000 &&
              !gpu.write(0x100248,4,7) && !gpu.write(0x400908,2,0)))return false;
    gpu.write(0x400750,4,0x00eb0010);
    if(!check(!gpu.read(0x400754,4,value) && !gpu.write(0x400754,4,0) && gpu.pgraph.rdi.index==0x00eb0010 && !gpu.write(0x400750,4,0x02000000) && !gpu.write(0x400750,4,3) && gpu.pgraph.rdi.index==0x00eb0010))return false;
    if(!check(!gpu.read(0x10024c,4,value) && !gpu.write(0x40090c,4,0) && gpu.read(0x100320,4,value) && value==0 && gpu.write(0x4009ac,4,0x9) && gpu.read(0x4009ac,4,value) && value==0x9))return false;
    // pbkit's startup block copy reaches RDI EA 10Ch: B0h-10Ch retain what it writes; 110h is not modelled.
    gpu.write(0x400750,4,0x00ea00b0);
    if(!check(gpu.write(0x400754,4,0x77) && gpu.pgraph.rdi.index==0x00ea00b4))return false;
    gpu.write(0x400750,4,0x00ea010c);
    if(!check(gpu.write(0x400754,4,0x88) && gpu.pgraph.rdi.index==0x00ea0110 && !gpu.write(0x400754,4,0)))return false;
    gpu.write(0x400750,4,0x00ea00b0);
    if(!check(gpu.read(0x400754,4,value) && value==0x77 && gpu.pgraph.rdi.memory_tail[23]==0x88))return false;
    gpu.write(0x400750,4,0x00ea000c);gpu.write(0x400754,4,0x10003);
    if(!check(gpu.pgraph.rdi.memory.tiles.compression_offset==0x10003 && !gpu.pfb.tiles.compression_offset && !gpu.pgraph.memory.tiles.compression_offset))return false;
    gpu.set_engines(gpu.engines&~regs::engine_fb);
    if(!check(!gpu.pfb.tiles.regions[0].limit && gpu.pgraph.memory.tiles.regions[0].limit==0x002fffff && gpu.pgraph.rdi.memory.tiles.regions[0].limit==0x003fffff))return false;
    gpu.set_engines(regs::engine_mask);gpu.write(0x100244,4,0x5555);
    gpu.set_engines(gpu.engines&~regs::engine_graph);
    if(!check(gpu.pfb.tiles.regions[0].limit==0x5555 && !gpu.pgraph.memory.tiles.regions[0].limit && !gpu.pgraph.rdi.index_written && !gpu.pgraph.rdi.memory.configured))return false;
    gpu.set_engines(regs::engine_mask);gpu.reset();
    return check(!gpu.pfb.tiles.regions[0].limit && !gpu.pgraph.rdi.index_written);
}
