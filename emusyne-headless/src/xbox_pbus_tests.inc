template<class Check> bool pbus_pci_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto read=[&](u32 selector){b.write_io(0xcf8,selector,4);return b.read_io(0xcfc,4);};
    const auto write=[&](u32 selector,u32 value){b.write_io(0xcf8,selector,4);b.write_io(0xcfc,value,4);};
    write(0x8000f018,0x10100);write(0x8000f020,0xfdf0fc00);write(0x8000f024,0xf7f0f000);
    write(0x80010010,0xfd000000);write(0x80010014,0xf0000008);
    write(0x8000f004,2);write(0x80010004,6);
    b.write_io(0xcf8,0x80000800,4);
    if(!check(b.read_memory(0xfd001800,4)==0x02a010de && b.read_memory(0xfd001804,4)==0x02b00006 &&
              b.read_memory(0xfd001808,4)==0x030000a1 && b.pci_address==0x80000800 && !b.refusal.valid))return false;
    if(!check(b.read_memory(0xfd001800,2)==0x10de && b.read_memory(0xfd001802,2)==0x02a0 &&
              b.read_memory(0xfd001807,1)==2))return false;
    b.write_memory(0xfd001800,0,4);b.write_memory(0xfd001808,0,4);
    if(!check(read(0x80010000)==0x02a010de && read(0x80010008)==0x030000a1))return false;
    b.write_memory(0xfd00180d,0x5a,1);b.write_memory(0xfd00180c,0xc3,1);
    if(!check(read(0x8001000c)==0x5ac3 && b.read_memory(0xfd00180c,2)==0x5ac3))return false;
    b.write_memory(0xfd001840,0x12345678,4);
    if(!check(read(0x8001002c)==0x12345678 && b.read_memory(0xfd00182c,4)==0x12345678))return false;
    b.write_memory(0xfd00184c,0x07000114,4);
    if(!check(read(0x8001004c)==0x07000114 && b.read_memory(0xfd001848,4)==0x1f000017 && !b.host_agp.command))return false;
    b.write_memory(0xfd001814,0xf4000008,4);
    if(!check(read(0x80010014)==0xf4000008 && b.ram_backing_address(0xf4300000)==0x300000 && b.ram_backing_address(0xf0300000)==0xf0300000))return false;
    b.write_memory(0xfd001810,0xfc000000,4);
    if(!check(read(0x80010010)==0xfc000000 && b.read_memory(0xfc001800,4)==0x02a010de))return false;
    b.read_memory(0xfd001800,4);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={};
    b.write_memory(0xfc001804,4,1);
    if(!check(read(0x80010004)==0x02b00004))return false;
    b.read_memory(0xfc001804,4);if(!check(b.refusal.valid))return false;b.stopped=b.refusal={};
    write(0x80010004,6);b.write_memory(0xfc001806,0xffff,2);
    if(!check(b.read_memory(0xfc001804,4)==0x02b00006 && !b.refusal.valid))return false;
    b.write_memory(0xfc001804,0x100,2);
    if(!check(b.refusal.valid && b.gpu_port.pci.command==6))return false;b.stopped=b.refusal={};
    for(u32 address:{0xfc0017ffu,0xfc001803u,0xfc0018ffu,0xfc001900u}) {
        b.read_memory(address,2);if(!check(b.refusal.valid && b.refusal.address==address))return false;b.stopped=b.refusal={};
    }
    b.write_memory(0xfc001803,0,2);
    if(!check(b.refusal.valid && b.gpu_port.pci.command==6))return false;
    b.reset();return true;
}
