#include "xbox_dsp_tests.inc"
#include "xbox_dsp_dma_tests.inc"
#include "xbox_voice_tests.inc"
#include "xbox_voice_list_tests.inc"
#include "xbox_voice_pcm_tests.inc"
int apu_test() {
    auto board=std::make_unique<XBOX::core>(system_config{});auto &b=*board;
    unsigned checks=0,failures=0;
    const auto check=[&](bool good,const char *name){++checks;if(!good){++failures;std::printf("APU FAIL %s\n",name);}};
    dsp_execution_tests(check);
    dsp_dma_tests(check);
    voice_pcm_tests(check);
    const auto retire=[&]{if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80002800|offset,4);b.write_io(0xcfc,value,4);retire();};
    const auto clear_stop=[&]{b.stopped=b.refusal={};};
    pci(0x10,0xfe800000);
    b.read_memory(0xfe801100,4);check(b.refusal.valid,"PCI memory enable gates APU");clear_stop();
    pci(4,2);check(b.read_memory(0xfe801100,4)==0x70000 && b.read_memory(0xfe802000,4)==0 && !b.refusal.valid,"cold controls disabled");
    check(b.read_memory(0xfe801510,4)==0 && b.apu.boot_control_read,"explicit inactive boot-control profile");
    b.write_memory(0xfe801510,0,4);check(!b.refusal.valid,"inactive control remains inactive");
    b.write_memory(0xfe801510,1,4);check(!b.refusal.valid && b.read_memory(0xfe801510,4)==1,"observed bit0 control retained");
    b.write_memory(0xfe801510,2,4);check(b.refusal.valid && b.apu.control_1510==1,"unknown control bits reject before mutation");clear_stop();
    b.write_memory(0xfe801100,0x80,4);check(b.apu.front_end.control==0x70080 && b.read_memory(0xfe801100,4)==0x70080,"front end halt state");
    b.write_memory(0xfe801100,0x70088,4);check(!b.refusal.valid && b.apu.front_end.control==0x70088 && b.read_memory(0xfe801100,4)==0x70088,"retail halted bit3 control retained");
    b.write_memory(0xfe801004,0xafa,4);check(!b.refusal.valid && b.read_memory(0xfe801004,4)==0xafa,"retail interrupt mask retained");
    for(u32 offset:{0x1500u,0x1504u}) {
        b.write_memory(0xfe800000+offset,0,4);check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==0,"clear-only trap force controls");
        b.write_memory(0xfe800000+offset,1,4);check(b.refusal.valid,"unimplemented trap forcing remains visible");clear_stop();
    }
    b.write_memory(0xfe801504,0x8000,4);
    check(!b.refusal.valid && b.read_memory(0xfe801504,4)==0x8000 && !b.apu.irq(),"idle-voice trap selection has no event without voice execution");
    b.write_memory(0xfe801100,0,4);check(b.apu.front_end.control==0x70000,"front end resumes idle");
    b.write_memory(0xfe802000,8,4);check(b.refusal.valid && !b.apu.se_control,"unimplemented voice start is visible");clear_stop();
    b.write_memory(0xfe801100,0xe0,4);check(!b.refusal.valid && b.apu.front_end.control==0x700e0,"trap request retained");clear_stop();
    b.write_memory(0xfe801100,0,4);check(b.apu.front_end.control==0x70000,"front end resumes after trap");
    b.write_io(0xcf8,0x8000086c,4);b.write_io(0xcfc,5u<<12,4);
    // Inject a device event to test the interrupt equation, independently of
    // unimplemented voice/DSP event producers.
    for(u32 bit:{0x10u,0x20u,0x40u}) {
        b.apu.interrupt_status=bit;
        b.write_memory(0xfe801004,bit,4);
        check(!b.apu.irq() && !(b.lpc.pic[0].level&0x20),"global enable gates pending event");
        b.write_memory(0xfe801004,1,4);
        check(!b.apu.irq(),"per-source enable gates pending event");
        b.write_memory(0xfe801004,bit|1,4);
        check(b.apu.irq() && (b.lpc.pic[0].level&0x20) && b.read_memory(0xfe801000,4)==(bit|1),"pending enabled event drives APU pin");
        b.write_memory(0xfe801000,1,4);
        check(b.apu.irq(),"summary cannot acknowledge source");
        b.write_memory(0xfe801000,bit,4);
        check(!b.apu.irq() && !(b.lpc.pic[0].level&0x20) && b.read_memory(0xfe801000,4)==0,"source W1C drops pin and summary");
    }
    for(u32 offset=0x2054;offset<0x2078;offset+=4) {
        b.write_memory(0xfe800000+offset,0xffff,4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==0xffff,"independent null voice-list handles");
    }
    b.write_memory(0xfe83fffc,0,4);b.write_memory(0xfe85fffc,1,4);
    check(!b.refusal.valid && b.read_memory(0xfe83fffc,4)==0 && b.read_memory(0xfe85fffc,4)==1,"independent DSP block/reset holds");
    b.write_memory(0xfe85fffc,3,4);check(!b.refusal.valid && b.apu.ep.cpu.bootstrap_pending && !b.apu.ep.cpu.booted,"bus-master disable holds DSP bootstrap");
    pci(4,6);check(b.refusal.valid && b.apu.ep.cpu.stopped==DSP56300::core::fault::bootstrap,"DSP release without a scratch table stops bootstrap");clear_stop();
    b.write_memory(0xfe85fffc,1,4);pci(4,2);
    const u32 old=b.apu.interrupt_enable;b.write_memory(0xfe801004,0x80000000,4);
    check(b.refusal.valid && b.apu.interrupt_enable==old,"unsupported enables reject without mutation");clear_stop();
    b.write_memory(0xfe801100,0x1a48,4);
    check(b.read_memory(0xfe801100,1)==0x48 && b.read_memory(0xfe801101,1)==0x1a &&
          b.read_memory(0xfe801100,2)==0x1a48 && !b.refusal.valid,
          "front-end control supports little-endian narrow reads");
    b.read_memory(0xfe801103,2);check(b.refusal.valid,"straddling control read stops");clear_stop();
    b.write_memory(0xfe801100,0,4);
    b.read_memory(0xfe801101,4);check(b.refusal.valid,"unaligned control stops");clear_stop();
    b.read_memory(0xfe801104,4);check(b.refusal.valid,"register hole stops");clear_stop();
    pci(0x10,0xfe700000);check(b.read_memory(0xfe701100,4)==0x70000 && !b.refusal.valid,"relocated register decode");
    b.read_memory(0xfe801100,4);check(b.refusal.valid,"old BAR no longer decodes");clear_stop();
    pci(0x10,0xfe800000);
    // With a DSP's reset control zero its X, Y and P read as zero and take no writes; at 1 they answer. The
    // GP's mix bins answer either way.
    b.write_memory(0xfe85fffc,0,4);
    for(u32 offset:{0x30100u,0x36000u,0x3bfc0u,0x50100u,0x56000u,0x5bfc0u}) {
        b.write_memory(0xfe800000+offset,0xaaaa00,4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==0,"a DSP in reset answers no memory");
    }
    b.write_memory(0xfe835000,0xaaaa00,4);
    check(b.read_memory(0xfe835000,4)==0xaaaa00 && b.apu.gp.program[0x7f0]==0,"the mix bins answer with the GP in reset");
    b.write_memory(0xfe83fffc,1,4);b.write_memory(0xfe85fffc,1,4);
    check(b.read_memory(0xfe83bfc0,4)==0,"a write in reset is dropped");
    // SRAM windows contain 24-bit words in aligned host DWORD slots. Program
    // revisions will drive decode invalidation, not ordinary X/Y sample writes.
    for(u32 offset:{0x30000u,0x33ffcu,0x36000u,0x37ffcu,0x3a000u,0x3dffcu,
                    0x50000u,0x52ffcu,0x56000u,0x563fcu,0x5a000u,0x5dffcu,0x35000u,0x35ffcu}) {
        b.write_memory(0xfe800000+offset,0xff123456,4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==0x123456,"24-bit DSP SRAM endpoint");
    }
    check(b.apu.gp.program_revision==2 && b.apu.ep.program_revision==2,"only changed program words invalidate decode");
    b.write_memory(0xfe83a000,0xee123456,4);
    check(b.apu.gp.program_revision==2,"padding-byte-only write does not invalidate program");
    b.write_memory(0xfe83a000,0xabcdef,4);
    check(b.apu.gp.program_revision==3 && b.read_memory(0xfe85a000,4)==0x123456,"GP/EP program banks independent");
    b.write_memory(0xfe83fffc,0,4);
    check(b.read_memory(0xfe83a000,4)==0 && b.read_memory(0xfe830000,4)==0,"a DSP put back in reset answers no memory");
    b.write_memory(0xfe83fffc,1,4);
    check(b.read_memory(0xfe83a000,4)==0xabcdef && b.read_memory(0xfe830000,4)==0x123456,"DSP reset controls preserve uploaded SRAM");
    for(u32 offset:{0x34000u,0x38000u,0x3e000u,0x53000u,0x54000u,0x55000u,0x56400u,0x58000u,0x5e000u}) {
        b.read_memory(0xfe800000+offset,4);check(b.refusal.valid,"DSP SRAM holes remain unsupported");clear_stop();
    }
    for(u8 width:{1,2}) {
        b.write_memory(0xfe83a000,0, width);check(b.refusal.valid && b.apu.gp.program[0]==0xabcdef,"unsupported upload width preserves program");clear_stop();
    }
    b.write_memory(0xfe83a001,0,4);check(b.refusal.valid && b.apu.gp.program[0]==0xabcdef,"unaligned upload preserves program");clear_stop();
    for(u32 offset=0x202c;offset<=0x204c;offset+=4) {
        b.write_memory(0xfe800000+offset,0x200000+offset*8,4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==0x200000+offset*8,"independent voice/DSP memory context");
    }
    for(u32 offset=0x20d4;offset<=0x20e0;offset+=4) {
        b.write_memory(0xfe800000+offset,offset,4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==offset,"independent SGE limit");
        b.write_memory(0xfe800000+offset,0x10000,4);
        check(b.refusal.valid && b.read_memory(0xfe800000+offset,4)==offset,"unsupported SGE limit preserves state");clear_stop();
    }
    for(u32 unit:{0x3000u,0x4000u})for(u32 slot=0;slot<6;++slot) {
        for(u32 field:{4u,8u,12u}) {
            const u32 offset=unit+0x20+slot*16+field,mask=field==12?0xfffffc:0xffff00;
            const u32 data=0xff123457+slot*0x10000+(unit==0x4000?0x800000:0)+field*0x100;
            b.write_memory(0xfe800000+offset,data,4);
            check(!b.refusal.valid && b.read_memory(0xfe800000+offset,4)==(data&mask),"DSP FIFO address masking");
        }
        b.read_memory(0xfe800000+unit+0x20+slot*16,4);check(b.refusal.valid,"FIFO register stride hole");clear_stop();
    }
    check(b.apu.gp.fifos[0].current!=b.apu.ep.fifos[0].current,"GP/EP FIFO banks independent");
    check(b.read_memory(0xfe80200c,4)==0,"disabled sample counter does not advance");
    b.write_memory(0xfe80200c,0,4);check(!b.refusal.valid,"disabled sample counter clear");
    b.write_memory(0xfe80200c,1,4);check(b.refusal.valid,"unimplemented sample-counter programming visible");clear_stop();
    const std::array<std::array<u32,2>,22> setup{{
        {{0x1508,0x800040}},{{0x150c,0}},{{0x1104,0xff}},{{0x1108,0x3f}},
        {{0x111c,0x7f}},{{0x1124,0x1fff}},{{0x1138,0x7ff}},{{0x1158,0x20}},
        {{0x112c,0}},{{0x1130,0x8000000}},{{0x1140,0}},{{0x1144,0x8000000}},
        {{0x1150,0}},{{0x1154,0x8000000}},
        {{0x2008,0x800}},{{0x2010,0x800}},{{0x2014,0x400}},{{0x2018,0x7ff}},
        {{0x201c,0}},{{0x2020,0x600}},{{0x2024,0x100}},{{0x2028,0x100}}}};
    for(auto field:setup) {
        const u32 value=b.read_memory(0xfe800000+field[0],4);
        check(field[0]==0x201c?(!b.refusal.valid && value==0):b.refusal.valid,"only explicit cold-zero counter profile permits unwritten reads");clear_stop();
    }
    b.write_memory(0xfe801508,0x800040,4);
    check(b.refusal.valid && !b.apu.setup_written,"provisional setup requires halted front end");clear_stop();
    b.write_memory(0xfe801100,0x88,4);
    for(auto field:setup) {
        b.write_memory(0xfe800000+field[0],field[1],4);
        check(!b.refusal.valid && b.read_memory(0xfe800000+field[0],4)==field[1],"observed halted setup value retained");
        b.write_memory(0xfe800000+field[0],field[1]^0x80000000u,4);
        check(b.refusal.valid && b.read_memory(0xfe800000+field[0],4)==field[1],"unknown setup setting rejected before mutation");clear_stop();
    }
    b.write_memory(0xfe801100,0x100f,4);
    b.write_memory(0xfe802008,0x800,4);
    check(!b.refusal.valid && b.read_memory(0xfe802008,4)==0x800,
          "initialized setup register accepts an idempotent running rewrite");
    b.write_memory(0xfe802008,0x801,4);
    check(b.refusal.valid && b.read_memory(0xfe802008,4)==0x800,
          "running setup rewrite cannot change an unidentified field");clear_stop();
    b.reset();check(b.apu.front_end.control==0x70000 && !b.apu.se_control && !b.apu.interrupt_enable && !b.apu.interrupt_status && !b.apu_pci.command,"reset clears device and config state");
    check(b.apu.gp.model==DSP56300::kind::general && b.apu.ep.model==DSP56300::kind::encoder,"cold reset retains DSP identity");
    check(!b.apu.setup_written && !b.apu.gp.program_revision && !b.apu.ep.program_revision && !b.apu.gp.program[0] && !b.apu.mix()[0] && !b.apu.voice_tables[0] && !b.apu.gp.scratch_table && !b.apu.ep.fifo_table && !b.apu.gp.fifos[0].current && !b.apu.ep.fifos[5].end,"board reset clears upload/setup state");
    pci(0x10,0xfe800000);pci(4,2);
    auto &fe=b.apu.front_end;
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfe800000+offset,value,4);retire();};
    const auto read=[&](u32 offset){return b.read_memory(0xfe800000+offset,4);};
    write(0x1100,0x88);write(0x115c,0x3456000);
    check(read(0x115c)==0x3456000,"notification address retained");
    for(u32 n=0;n<32;++n)write(0x20200+n*4,n);
    check(!b.refusal.valid && read(0x20010)==0 && fe.count==32 && fe.decoded_method==0,"halted FIFO holds whole burst");
    write(0x20280,3);check(b.refusal.valid && fe.count==32,"overflow preserves pending FIFO");clear_stop();
    check(read(0x20010)==0 && fe.decoded_method==0,"FREE reads do not execute commands");
    write(0x1100,0x100f);
    check(!b.refusal.valid && read(0x20010)==128 && read(0x1300)==0x27c && read(0x1304)==31,"enable drains FIFO in order");
    for(u32 n=0;n<32;++n)check(fe.headroom[n]==(n&7),"per-bin headroom mask");
    write(0x2001c,0);check(b.refusal.valid && !fe.count && fe.decoded_method==0x27c,"unknown method rejects before queue mutation");clear_stop();
    write(0x202a0,0xfff);check(fe.boot_methods_written==1,"explicit method setup profile retained");
    write(0x202a0,1);check(b.refusal.valid && fe.boot_methods[0]==0xfff && !fe.count,"unidentified method effects not generalized");clear_stop();
    write(0x2000,7);check(!b.refusal.valid && read(0x2000)==7 && read(0x200c)==0,"sample controls do not start disabled counter");
    const u32 sge=0x6000+7*8;
    b.write_memory(sge,0xaabbccdd,4);b.write_memory(sge+4,0x11223344,4);
    write(0x2030,0x6000);write(0x20804,7);write(0x20808,0x81234abc);
    write(0x202c0,0x29282726);
    check(!b.refusal.valid && fe.count==2 && read(0x20010)==120 && b.read_memory(sge,4)==0xaabbccdd && fe.hrtf_submixes[0]==0,"bus-master-disabled DMA holds following commands");
    pci(4,6);
    check(!b.refusal.valid && !fe.count && b.read_memory(sge,4)==0x81234000 && b.read_memory(sge+4,4)==0x11223344,"PCI enable writes only the SGE page word");
    check(fe.hrtf_submixes==std::array<u8,4>{6,7,8,9} && fe.decoded_method==0x2c0,"following local command retires after DMA");
    write(0x20804,0xffffffff);write(0x20808,0x12345000);
    check(b.refusal.valid && !fe.count && fe.decoded_method==0x808 && b.read_memory(sge,4)==0x81234000,"wide SGE arithmetic writes nothing on overflow, and the command leaves the queue");clear_stop();
    // Output commands are distinct from input SGE DMA. Exercise queue ordering
    // and preserve unrelated guest RAM while retaining the explicit profile.
    fe.reset();write(0x1100,0x88);
    write(0x1148,1);write(0x21800,1);write(0x21808,0x12345abc);
    write(0x21800,0);write(0x21808,0x87654abc);
    write(0x21000,0x1234);write(0x21004,0x2345);
    check(fe.count==6 && !fe.output_pages_written,"halted output commands remain pending");
    write(0x1100,0x100f);
    check(!b.refusal.valid && fe.output_pages_written==3 && fe.output_pages[0]==0x87654000 && fe.output_pages[1]==0x12345000,"output SGE selection retires in order");
    check(fe.output_buffers[0].base==0x1200 && fe.output_buffers[0].length==0x2300 && b.read_memory(sge,4)==0x81234000,"output settings preserve input SGE RAM");
    write(0x21800,2);check(b.refusal.valid && fe.output_sge==0 && !fe.count,"unmodeled output profile index remains visible");clear_stop();
    write(0x1148,2);check(b.refusal.valid && read(0x1148)==1,"unknown output setup value rejected");clear_stop();
    for(u32 base:{0x30000u,0x50000u}) {
        check(read(base+0xff14)==0 && !b.refusal.valid,"unwritten DSP host FF14 reads zero for DirectSound's or-with-all-ones");
        read(base+0xff10);check(b.refusal.valid,"other unwritten DSP host registers stay unknown");clear_stop();
        write(base+0xff00,0);write(base+0xff04,0);write(base+0xff10,1);write(base+0xff14,0xff);
        check(!b.refusal.valid && read(base+0xff00)==0 && read(base+0xff04)==0 && read(base+0xff10)==1 && read(base+0xff14)==0xff,"halted DSP host setup retained");
        write(base+0xff10,0xd0067ab5);check(!b.refusal.valid && read(base+0xff10)==0xd0067ab5,"DSP host register retains driver value while held");
        write(base+0xff00,1);check(!b.refusal.valid && read(base+0xff00)==1,"DSP host register values are independent");
        write(base+0xfffc,3);write(base+0xff10,0);
        check(b.refusal.valid && read(base+0xff10)==0xd0067ab5,"running DSP rejects host setup mutation");clear_stop();
        write(base+0xfffc,1);
        read(base+0xff08);check(b.refusal.valid,"adjacent DSP host register remains unsupported");clear_stop();
    }
    write(0x5ff5c,0);check(!b.refusal.valid && read(0x5ff5c)==0,"observed held EP host register retained");
    write(0x3ff5c,0);check(b.refusal.valid,"EP host register does not alias GP");clear_stop();
    b.apu.ep.reset_control=3;write(0x5ff5c,1);
    check(b.refusal.valid && read(0x5ff5c)==0,"running EP rejects host register mutation");clear_stop();
    b.apu.ep.reset_control=1;
    b.reset();check(!b.apu.front_end.count && b.apu.front_end.free_bytes()==128 && b.apu.front_end.control==0x70000,"board reset cancels pending front-end work");
    check(!b.apu.gp.host_setup_written && !b.apu.ep.host_setup_written &&
          !b.apu.ep.encoder_host_5c_written && !b.apu.front_end.output_pages_written &&
          !b.apu.front_end.setup_1148_written,"cold reset clears provisional host/output setup");
    dsp_board_tests(b,check);
    dsp_dma_board_tests(b,check);
    voice_context_tests(b,check);
    voice_list_tests(b,check);
    voice_pcm_board_tests(b,check);
    std::printf("Xbox APU checks=%u failures=%u\n",checks,failures);return failures?1:0;
}
