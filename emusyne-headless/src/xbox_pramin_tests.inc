template<class Check> bool gpu_instance_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto config=[&](u32 a,u32 v){b.write_io(0xcf8,0x80000000|a,4);b.write_io(0xcfc,v,4);};
    config(0xf018,0x10100);config(0xf020,0xfdf0fd00);config(0xf024,0xf3f0f000);
    config(0x10010,0xfd000000);config(0x10014,0xf0000008);config(0xf004,2);config(0x10004,2);
    const auto read=[&](u32 a){return b.read_memory(a,4);};
    const auto write=[&](u32 a,u32 v){b.write_memory(a,v,4);};
    if(!check(read(0xfd100214)==0 && b.gpu.framebuffer_write_allowed(0x3ffffff)))return false;
    write(0xfd700000,0x11223344);write(0xfd700040,0xaabbccdd);write(0xfd7ffffc,0x98765432);
    if(!check(read(0x3ffffc0)==0x11223344 && read(0x3ffff80)==0xaabbccdd && read(0x3f0003c)==0x98765432))return false;
    write(0x3ffffc4,0x55667788);
    if(!check(read(0xfd700004)==0x55667788 && read(0xf3ffffc4)==0x55667788))return false;
    write(0xfd70003e,0x12345678);
    if(!check(b.read_memory(0x3fffffe,2)==0x5678 && b.read_memory(0x3ffff80,2)==0x1234 && read(0xfd70003e)==0x12345678))return false;
    write(0xfd700ffe,0xabcdef01);
    if(!check(b.read_memory(0x3fff03e,2)==0xef01 && b.read_memory(0x3ffefc0,2)==0xabcd))return false;
    // The last assertion above uses explicit destinations across offset1000:
    // offset0FFE -> RAM03FFF03E; offset1000 -> RAM03FFEFC0.
    for(u32 n=0;n<16;++n) {
        write(0xfd100214,(n<<4)|1);
        const u32 base=0x4000000-((n+1)<<16);
        if(!check(b.gpu.protected_ram_begin()==base && b.gpu.framebuffer_write_allowed(base-1) && !b.gpu.framebuffer_write_allowed(base)))return false;
    }
    write(0xfd100214,1);write(0xf3fefffe,0xdeadbeef);
    if(!check(b.read_memory(0x3fefffe,2)==0xbeef && b.read_memory(0x3ff0000,2)==0))return false;
    write(0xfd70ffc0,0x01020304);write(0xf3ff0000,0xffffffff);
    if(!check(read(0xfd70ffc0)==0x01020304 && read(0xf3ff0000)==0x01020304 && b.ram_backing_address(0xf3ff0000)==0xf3ff0000 && b.ram_backing_address(0xf3fef000)==0x3fef000))return false;
    if(!check(!b.gpu.write(0x100214,4,2) && read(0xfd100214)==1 && !b.gpu.write(0x100214,1,0)))return false;
    b.read_memory(0xfd7fffff,2);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={};
    b.write_memory(0xfd7fffff,0,2);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={};
    if(!check(read(0xfd7ffffc)==0x98765432))return false;
    write(0xfd100214,0);write(0xf3ff0000,0xabcdef12);
    if(!check(read(0xfd70ffc0)==0xabcdef12 && b.ram_backing_address(0xf3ff0000)==0x3ff0000))return false;
    write(0xfd100214,1);write(0xfd000200,NVxx::regs::engine_mask&~NVxx::regs::engine_fb);
    if(!check(!b.gpu.pfb.protection && read(0xfd70ffc0)==0xabcdef12 && !b.refusal.valid))return false;
    b.reset();return check(!b.gpu.pfb.protection);
}
