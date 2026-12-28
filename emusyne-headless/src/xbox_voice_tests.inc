template<class Check> void voice_context_tests(XBOX::core &b,Check check) {
    b.reset();auto &fe=b.apu.front_end;
    const auto retire=[&]{if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80002800|offset,4);b.write_io(0xcfc,value,4);retire();};
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfe800000+offset,value,4);retire();};
    const auto read=[&](u32 offset){return b.read_memory(0xfe800000+offset,4);};
    pci(0x10,0xfe800000);pci(4,2);write(0x202c,0x10000);write(0x1100,0x88);
    b.write_memory(0x10284,0x12345678,4);b.write_memory(0x102fc,0xabcd4321,4);
    write(0x202f8,5);write(0x202fc,1);write(0x20304,0x11223344);write(0x2037c,0x98760000);
    check(fe.count==4 && read(0x1110)==0 && !fe.voices.locked.any() && b.read_memory(0x10284,4)==0x12345678,"halted FE queues voice selection and writes without early effects");
    write(0x1100,0x100f);
    check(!b.refusal.valid && fe.count==2 && read(0x1110)==5 && fe.voices.locked[5] && !fe.voices.writes,"voice memory commands wait for bus mastering after ordered selection");
    pci(4,6);
    check(!b.refusal.valid && !fe.count && fe.voices.writes==2 && b.read_memory(0x10284,4)==0x11223344 && b.read_memory(0x102fc,4)==0x98764321,"voice configuration targets selected record and pitch preserves next link");
    write(0x202f8,7);write(0x20300,0x89abcdef);write(0x202f8,5);write(0x202fc,0);
    check(b.read_memory(0x10380,4)==0x89abcdef && !fe.voices.locked.any() && read(0x1110)==5,"voice selection and locks remain per voice");
    struct field {u32 method,offset,mask;};
    const field fields[]{
        {0x300,0,0xffffffff},{0x304,4,0xffffffff},{0x308,8,0xffffffff},
        {0x30c,12,0xffffffff},{0x310,16,0xffffffff},{0x314,20,0xffffffff},
        {0x318,24,0xffffffff},{0x31c,28,0xffff},{0x360,96,0xffffffff},
        {0x364,100,0xffffffff},{0x368,104,0xffffffff},{0x36c,108,0xffffffff},
        {0x350,80,0xffffffff},{0x370,112,0xffffffff},{0x374,116,0xffffffff},{0x378,120,0xffffffff},{0x37c,124,0xffff0000},
        {0x3a0,32,0xffffff},{0x3a4,36,0xffffff},{0x3d8,88,0xffffff},{0x3dc,92,0xffffff}};
    write(0x202f8,255);bool good=true;
    constexpr u32 base=0x17f80,old=0x5ac36987,parameter=0xde123456;
    for(const auto &field:fields) {
        for(u32 offset=0;offset<128;offset+=4)b.write_memory(base+offset,old,4);
        write(0x20000+field.method,parameter);
        for(u32 offset=0;offset<128;offset+=4) {
            const u32 expected=offset==field.offset?(old&~field.mask)|(parameter&field.mask):old;
            good=good && b.read_memory(base+offset,4)==expected;
        }
    }
    check(good && !b.refusal.valid,"voice255 field writes preserve every unrelated word and masked bit");
    const u64 writes=fe.voices.writes;
    write(0x202f8,256);check(b.refusal.valid && read(0x1110)==255 && !fe.count,"out-of-range voice does not change selection");b.stopped=b.refusal={};
    write(0x20380,0);check(b.refusal.valid && !fe.count && fe.voices.writes==writes,"voice field hole remains unsupported");b.stopped=b.refusal={};
    write(0x202c,0xffffff80);write(0x20300,0xdeadbeef);
    check(b.refusal.valid && !fe.count && fe.voices.writes==writes && b.read_memory(base,4)==old,"wide voice table address cannot wrap to RAM, and the failed write leaves the queue");
    b.reset();check(!fe.voices.writes && !fe.voices.locked.any() && fe.voices.selected==0,"board reset clears voice command state");
}
