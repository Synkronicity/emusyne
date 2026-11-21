template<class Check> void ac97_dma_tests(Check check) {
    using Stream=AC97::ICH::stream;
    struct memory {
        std::array<u8,8192> bytes{};std::vector<i16> output;u32 reject{0xffffffff};
    } mem;
    const auto put=[&](u32 at,u32 value){for(u32 n=0;n<4;++n)mem.bytes[at+n]=value>>(8*n);};
    const auto read=[](void *p,u64 at,u8 *out,u32 size) {
        auto &m=*static_cast<memory *>(p);
        if(at+size>m.bytes.size() || at==m.reject)return false;
        std::memcpy(out,m.bytes.data()+at,size);return true;
    };
    const auto sink=[](void *p,const i16 *samples,u32 count) {
        auto &m=*static_cast<memory *>(p);m.output.insert(m.output.end(),samples,samples+count);
    };
    put(0,0x1000);put(4,0x80000004);put(8,0x1100);put(12,0xc0000002);
    put(0x1000,0x7fff8000);put(0x1004,0xff9c0064);put(0x1100,0x0016000b);
    Stream s;s.write(5,1,1);s.write(11,1,0x1d);
    check(s.prepare(&mem,read) && s.remaining==4 && s.current==0 && s.prefetched==1 && s.ahead.valid,"DMA fetch and next-descriptor prefetch");
    put(8,0x1fff); // already prefetched descriptor must not be re-read
    check(s.consume(2,&mem,read,sink) && s.remaining==2 && !s.irq(),"partial DMA has no premature completion");
    s.write(11,1,0x1c);s.consume(2,&mem,read,sink);
    check(s.remaining==2 && mem.output.size()==2,"pause preserves descriptor position");
    s.write(11,1,0x1d);s.consume(2,&mem,read,sink);
    check(s.current==1 && !s.finished && s.irq() && (s.status&8) && s.loaded && s.words_to_boundary()==2,"IOC completes consumed buffer and primes next completion deadline");
    s.write(6,2,8);check(!s.irq(),"completion status W1C drops IRQ");
    check(s.consume(2,&mem,read,sink) && s.finished && s.remaining==0 && (s.status&15)==15 && s.transferred_words==6,"last buffer halts and reports completion");
    check(mem.output==std::vector<i16>{-32768,32767,100,-100,11,22},"prefetched DMA delivers exact signed sample sequence");
    s.consume(2,&mem,read,sink);check(mem.output[6]==0 && mem.output[7]==0 && (s.status&16),"BUP zero policy and first underrun");
    put(16,0x1200);put(20,0x80000002);put(0x1200,0x002c0021);
    s.write(5,1,2);s.consume(2,&mem,read,sink);
    check(s.current==2 && s.finished && mem.output[8]==33 && mem.output[9]==44,"LVI extension resumes at the next buffer");
    s.consume(2,&mem,read,sink);check(mem.output[10]==33 && mem.output[11]==44,"BUP repeat preserves stereo pair");
    s.reset();mem.output.clear();put(0,0x1000);put(4,0x80000000);s.write(11,1,0x1d);
    check(s.prepare(&mem,read) && s.finished && !s.remaining && s.transferred_words==0 && mem.output.empty(),"zero-length last buffer completes without data reads");
    s.reset();put(31*8,0x1000);put(31*8+4,2);put(0,0x1100);put(4,0x80000002);s.current=31;s.write(11,1,1);
    check(s.consume(4,&mem,read,sink) && s.current==0 && s.finished && s.transferred_words==4,"CIV wraps from31 to0");
    s.reset();mem.output.clear();put(0,0x1000);put(4,4);s.write(11,1,1);s.prepare(&mem,read);mem.reject=0x1000;
    check(!s.consume(2,&mem,read,sink) && s.remaining==4 && !s.transferred_words && mem.output.empty(),"failed payload read cannot fabricate samples or completion");
    s.write(11,1,0x1e);check(s.control==0x1c && s.remaining==0 && !s.loaded && !s.ahead.valid && s.status==1,"stream reset discards DMA and prefetch state");
}

template<class Check> void aci_dma_board_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80003000|offset,4);b.write_io(0xcfc,value,4);};
    const auto write=[&](u32 offset,u32 value,u8 width=4){b.write_memory(0xfec00000+offset,value,width);};
    pci(0x18,0xfec00000);pci(4,2);write(0x12c,2);
    b.write_memory(0x7000,0x8000,4);b.write_memory(0x7004,0xc0000004,4);
    b.write_memory(0x8000,0x40008000,4);b.write_memory(0x8004,0xc0002000,4);
    b.write_io(0xcf8,0x8000086c,4);b.write_io(0xcfc,6u<<16,4);
    auto ring=std::make_unique<audio_output_ring>();ring->init(16);b.set_audio_ring(ring.get());
    write(0x110,0x7000);write(0x11b,0x1d,1);
    auto &s=b.aci.streams[XBOX::ACI::core::pcm_out];
    check(!s.loaded && !b.stopped.valid,"board DMA waits for bus mastering");
    pci(4,6);check(s.loaded && s.remaining==4 && !s.finished,"PCI enable primes real descriptor");
    const u64 first=(XBOX::core::timing_hz+95999)/96000;
    const u64 end=(4*XBOX::core::timing_hz+95999)/96000;
    b.advance_aci(first-1);check(!s.transferred_words,"no sample consumed before clock boundary");
    b.advance_aci(first);check(s.transferred_words==1 && !ring->available(),"odd sample waits for stereo partner");
    b.advance_aci(end-1);check(s.transferred_words==3 && !(b.lpc.pic[0].level&0x40),"completion IRQ waits for final word");
    b.advance_aci(end);float output[4]{};
    check(!b.apu.ep.encoder_rom,"PCM regression runs without optional encoder firmware");
    check(s.transferred_words==4 && !s.finished && s.loaded && s.remaining==4 &&
          (b.lpc.pic[0].level&0x40) && ring->pop(output,2)==2,"Xbox last DMA word wraps the APU FIFO and drives IRQ");
    check(output[0]==-1.0f && output[1]==0.5f && output[2]==0.25f && output[3]==-0.5f,"PCM output uses actual signed samples");
    std::array<u32,4> output_bits{};
    std::memcpy(output_bits.data(),output,sizeof output);
    check(output_bits==std::array<u32,4>{0xbf800000,0x3f000000,0x3e800000,0xbf000000},"firmware-absent PCM sample bits remain identical");
    b.master_cycles=end;write(0x116,8,2);check(!(b.lpc.pic[0].level&0x40),"guest acknowledge drops completed DMA IRQ");
    b.write_memory(0x8000,0x2000e000,4);b.write_memory(0x8004,0xa0006000,4);
    b.advance_aci(end*2);check(s.transferred_words==8 && ring->pop(output,2)==2 &&
        output[0]==-0.25f && output[1]==0.25f && output[2]==0.75f && output[3]==-0.75f,
        "wrapped Xbox DMA re-reads samples produced into the shared FIFO");
    b.master_cycles=end*2;write(0x11b,0x1c,1);b.advance_aci(end*2+first*2);
    check(s.transferred_words==8,"paused board DMA does not consume more data");
    b.set_audio_ring(nullptr);ring->destroy();b.reset();
}
