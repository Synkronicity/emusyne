#include "xbox_aci_dma_tests.inc"
int aci_test() {
    auto board=std::make_unique<XBOX::core>(system_config{});auto &b=*board;
    unsigned checks=0,failures=0;
    const auto check=[&](bool good,const char *name){++checks;if(!good){++failures;std::printf("ACI FAIL %s\n",name);}};
    ac97_dma_tests(check);
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80003000|offset,4);b.write_io(0xcfc,value,4);};
    const auto clear_stop=[&]{b.stopped=b.refusal={};};
    constexpr u32 base=0xfec00000;
    const auto read=[&](u32 offset,u8 width=4){return b.read_memory(base+offset,width);};
    const auto write=[&](u32 offset,u32 value,u8 width=4){b.write_memory(base+offset,value,width);};
    pci(0x18,base);pci(0x10,0xd001);pci(0x14,0xd201);
    read(0x130);check(b.refusal.valid,"PCI memory gate");clear_stop();
    b.read_io(0xd230,4);check(b.refusal.valid,"PCI I/O gate");clear_stop();
    pci(4,3);
    check(read(0x12c)==0 && read(0x130)==0 && !b.refusal.valid,"link held in cold reset");
    check(read(0x7c,2)==0xffff && (read(0x130)&0x8000),"codec read timeout while reset asserted");
    write(0x132,0,2);check(read(0x130)&0x8000,"zero leaves timeout pending");
    write(0x131,0x80,1);check(read(0x130)==0,"byte W1C codec timeout");
    write(0x12c,2);
    check(read(0x130)==0x100 && read(0x7c,2)==0x574d && read(0x7e,2)==0x4c09,"WM9709 vendor IDs after link release");
    check(b.read_io(0xd230,4)==0x100 && b.read_io(0xd07c,2)==0x574d,"I/O aliases the MMIO controller and codec");
    check(read(0x134,1)==0 && b.read_io(0xd234,1)==1,"codec semaphore read acquires across aliases");
    read(0x7e,2);check(read(0x134,1)==0,"completed codec read releases semaphore");
    write(0x02,0x8000,2);check(read(0x134,1)==0,"ordinary mixer write ignored by DAC and releases semaphore");
    check(read(0x02,2)==0xffff && read(0x130)==0x8100,"DAC does not pretend to have PC mixer registers");
    write(0x130,0x8100);check(read(0x130)==0x100,"codec ready is RO while timeout clears");
    write(0x12c,6);check(read(0x12c)==2 && read(0x7e,2)==0x4c09,"warm reset self-clears");
    write(0x12c,10);check(!(read(0x130)&0x100),"AC-link shutdown clears readiness");
    write(0x12c,2);
    write(0x5a,1,2);check(b.refusal.valid,"factory test register stays unsupported");clear_stop();
    for(u32 stream:{0x100u,0x110u,0x120u,0x170u}) {
        check(read(stream+4)==0x10000 && read(stream+8)==0,"reset stream halted, not already completed");
        write(stream,0x12347);write(stream+5,0xff,1);
        check(read(stream)==0x12340 && read(stream+5,1)==31,"descriptor alignment and bounded LVI");
        write(stream+8,0x1cffffff);
        check(read(stream+8)==0x1c000000,"aggregate write preserves read-only count and indices");
        write(stream+8,0x1dffffff);
        if(stream==0x100 || stream==0x120) {
            check(b.refusal.valid && read(stream+8)==0x1c000000,"unimplemented capture start rejects before mutation");clear_stop();
        } else {
            check(!b.refusal.valid && read(stream+8)==0x1d000000,"playback run request waits for PCI bus mastering");
            write(stream+11,0x1c,1);
        }
    }
    // Isolate common status semantics from pending DMA producers.
    auto &pcm=b.aci.streams[XBOX::ACI::core::pcm_out];
    auto &spdif=b.aci.streams[XBOX::ACI::core::spdif_out];
    b.write_io(0xcf8,0x8000086c,4);b.write_io(0xcfc,6u<<16,4);
    for(auto bits:std::array<std::array<u8,2>,3>{{{{4,4}},{{8,16}},{{16,8}}}}) {
        pcm.status=1|bits[0];write(0x11b,0,1);
        check(!(b.lpc.pic[0].level&0x40),"disabled PCM source does not drive IRQ");
        write(0x11b,bits[1],1);
        check((b.lpc.pic[0].level&0x40) && (read(0x130)&0x40),"enabled PCM source drives IRQ without global GPI enable");
        write(0x130,0x40);check(b.lpc.pic[0].level&0x40,"global summary cannot acknowledge stream");
        write(0x116,bits[0],2);
        check(!(b.lpc.pic[0].level&0x40) && read(0x116,2)==1,"W1C source drops IRQ and retains halted status");
    }
    spdif.status=9;write(0x17b,16,1);
    check(!(b.lpc.pic[0].level&0x40) && (read(0x130)&0x10),"MCPX S/PDIF PCI gate blocks only its pin contribution");
    pci(0x4c,0x01010106);check(b.lpc.pic[0].level&0x40,"enabling S/PDIF gate exposes pending event");
    pcm.status=9;write(0x11b,16,1);write(0x176,8,2);
    check(b.lpc.pic[0].level&0x40,"acknowledging S/PDIF preserves pending PCM");
    write(0x116,8,2);check(!(b.lpc.pic[0].level&0x40),"last stream acknowledge drops shared IRQ");
    write(0x110,0x45678);write(0x11b,0x1e,1);
    check(read(0x110)==0 && read(0x114)==0x10000 && read(0x118)==0x1c000000,"stream reset self-clears and retains written IRQ enables");
    check(read(0x170)==0x12340 && read(0x7c,2)==0x574d,"stream reset leaves sibling and codec alone");
    write(0x130,0x30000);check((read(0x130)&0x30000)==0x30000,"software audio/modem semaphores");
    write(0x132,0,1);check(!(read(0x130)&0x30000),"semaphores use normal writes, not W1C");
    write(0x12c,0x100002);check(b.refusal.valid && read(0x12c)==2,"unsupported link mode rejects before mutation");clear_stop();
    read(0x117,2);check(b.refusal.valid,"unaligned stream access stops");clear_stop();
    read(0x140);check(b.refusal.valid,"unimplemented register range stops");clear_stop();
    read(0x7c,4);check(b.refusal.valid,"codec is a 16-bit register endpoint");clear_stop();
    read(0x17c);check(b.refusal.valid,"unmeasured setup reset read remains unsupported");clear_stop();
    write(0x17c,0x02000002);check(!b.refusal.valid && read(0x17c)==0x02000002,"S/PDIF channel status for AC-3 (non-audio) retained");
    write(0x17c,0x02000000);check(!b.refusal.valid && read(0x17c)==0x02000000,"S/PDIF channel status for PCM retained");
    write(0x17c,2,1);check(b.refusal.valid && read(0x17c)==0x02000000,"unmeasured setup byte write rejected");clear_stop();
    check(b.read_io(0xd27c,4)==0x02000000,"Xbox setup word shares I/O alias");
    check(!pcm.irq() && !spdif.irq(),"setup word does not manufacture stream completion");
    pci(0x18,0xfed00000);
    check(b.read_memory(0xfed00130,4)==0x100 && !b.refusal.valid,"relocated MMIO keeps link state");
    read(0x130);check(b.refusal.valid,"old MMIO BAR no longer decodes");clear_stop();
    pci(4,2);b.read_io(0xd230,4);check(b.refusal.valid,"I/O can be disabled independently of MMIO");clear_stop();
    b.reset();
    check(!b.aci.link.control && !b.aci.link.sticky_status && !b.aci.link.semaphore &&
          !b.aci_pci.command && !b.aci.interrupt_summary() && !b.aci.setup_17c_written,"board reset clears link and pending stream sources");
    aci_dma_board_tests(b,check);
    std::printf("Xbox ACI checks=%u failures=%u\n",checks,failures);return failures?1:0;
}
