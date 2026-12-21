// Synthetic DMA fixtures: expected byte sequences come from DSP sample formats.
template<class Check> void dsp_dma_tests(Check check) {
    using DSP=DSP56300::core;
    auto d=std::make_unique<DSP>();
    struct memory {std::array<u8,8192> scratch{},fifo{};u32 calls{};bool reject{};} m;
    const auto transfer=[](void *p,bool fifo,u32 at,u8 *bytes,u32 count,bool write) {
        auto &m=*static_cast<memory *>(p);++m.calls;
        auto &bank=fifo?m.fifo:m.scratch;
        if(m.reject || u64(at)+count>bank.size())return false;
        if(write)std::memcpy(bank.data()+at,bytes,count);
        else std::memcpy(bytes,bank.data()+at,count);
        return true;
    };
    const auto node=[&](u32 at,u32 next,u32 control,u32 count,u32 address,u32 offset,u32 base=0,u32 size=0) {
        const u32 words[]{next,control,count,address,offset,base,size};
        for(u32 n=0;n<7;++n)d->x[at+n]=words[n];
    };
    constexpr u32 linear16=(1u<<14)|(1u<<10)|(15u<<5)|2;
    node(0,0x4000,linear16,4,0x100,0);
    d->x[0x100]=0x800000;d->x[0x101]=0x7fffff;d->x[0x102]=0x123456;d->x[0x103]=0xfedcba;
    d->write_data(false,0xffffd6,3);d->write_data(false,0xffffd6,1);
    check(d->run_dma(&m,transfer) && !m.calls,"frozen DMA cannot transfer");
    u32 value=0;bool stable=true;
    for(u32 n=0;n<8;++n)stable=stable && d->read_data(false,0xffffd6,value) && value==24;
    check(stable,"DMA reads preserve RUN and frozen state");
    d->write_data(false,0xffffd6,4);
    check(d->run_dma(&m,transfer) && d->dma.words==4 && d->dma.nodes==1 && !(d->cpu.peripheral_status&128),"DMA moves a chain's data before the chain finishes");
    const std::array<u8,8> expected{0,128,255,127,0x34,0x12,0xdc,0xfe};
    check(std::equal(expected.begin(),expected.end(),m.scratch.begin()),"DSP 24-bit to signed16 truncates low byte");
    d->read_data(false,0xffffd6,value);check(value==16,"RUN reads set while the chain is in flight");
    d->cpu.instructions+=3;d->retire_dma();d->read_data(false,0xffffd6,value);
    check(value==16 && !(d->cpu.peripheral_status&128),"a four-word chain runs for four instructions");
    d->cpu.instructions+=1;d->retire_dma();d->read_data(false,0xffffd6,value);
    check(value==32 && (d->cpu.peripheral_status&128),"a finished chain clears RUN and latches EOL");
    const u32 calls=m.calls;d->run_dma(&m,transfer);check(m.calls==calls,"completed chain has no repeat transfers");
    d->write_data(false,0xffffc5,128);d->write_data(false,0xffffd6,2);d->read_data(false,0xffffd6,value);
    check(value==32 && !(d->cpu.peripheral_status&128),"STOP and EOL acknowledgment have independent effects");
    d->reset();m={};node(0,0x4000,(1u<<14)|(2u<<10)|(15u<<5),2,0x2800,0);
    m.scratch[0]=0xff;m.scratch[1]=0x56;m.scratch[2]=0x34;m.scratch[3]=0x12;
    m.scratch[4]=0xaa;m.scratch[5]=0xba;m.scratch[6]=0xdc;m.scratch[7]=0xfe;
    d->write_data(false,0xffffd6,1);
    check(d->run_dma(&m,transfer) && d->program[0]==0x123456 && d->program[1]==0xfedcba && d->program_revision==2,"DMA MSB24 loads program and invalidates revisions");
    d->reset();m={};node(0,0x4000,(1u<<14)|(6u<<10)|(15u<<5),1,0x1800,0);
    m.scratch[0]=0x56;m.scratch[1]=0x34;m.scratch[2]=0x12;m.scratch[3]=0xff;
    d->write_data(false,0xffffd6,1);
    check(d->run_dma(&m,transfer) && d->y[0]==0x123456,"DMA LSB24 ignores high padding");
    // A chain's program writes drop the compiled code over them once, when it ends (the Dolby EP loads
    // its overlays over the same words every block).
    {
        auto k=std::make_unique<DSP>();DSP56300::JIT::enable(*k,true,false);
        k->program[0]=0x60f400;k->program[1]=0x000111;k->program[2]=0x0c0002; // move #$111,r0; jmp *
        u64 executed=0;
        bool ran=k->run(8,executed);
        const bool compiled=ran && k->cpu.r[0]==0x111 && k->jit_code[1];
        const u32 words[]{0x4000,(1u<<14)|(6u<<10)|(15u<<5),1,0x2801,0};
        for(u32 n=0;n<5;++n)k->x[n]=words[n];
        m={};m.scratch[0]=0x22;m.scratch[1]=0x02;
        k->write_data(false,0xffffd6,1);
        ran=ran && k->run_dma(&m,transfer);
        k->cpu.pc=0;
        for(u32 pass=0;pass<2 && ran;++pass)ran=k->run(8,executed);
        check(compiled && ran && k->program[1]==0x222 && k->cpu.r[0]==0x222 && !k->jit->mismatches && !k->jit_changed.any() &&
              !k->jit_deferring,"a DMA chain's program writes drop the compiled code over them when it ends");
    }
    d->reset();m={};node(0,0x4000,(3u<<14)|(1u<<10)|(15u<<5)|3,0x21,0x100,0);
    d->x[0x100]=0x1100;d->x[0x101]=0x2200;d->x[0x103]=0x3300;d->x[0x104]=0x4400;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0]==0x11 && m.scratch[2]==0x33 && m.scratch[4]==0x22 && m.scratch[6]==0x44,"interleave uses explicit channel stride");
    d->reset();m={};node(0,0x4000,linear16-(1u<<5)|16,4,0x100,6,0x100,7);
    for(u32 n=0;n<4;++n)d->x[0x100+n]=(n+1)<<8;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0x106]==1 && m.scratch[0x100]==2 && m.scratch[0x102]==3 && m.scratch[0x104]==4 && d->x[4]==6,"circular scratch wraps and writes back offset");
    d->reset();m={};node(0,0x4000,(1u<<14)|(2u<<10)|(14u<<5)|2|16,3,0x100,0,0x10b,0x31ac1);
    d->x[0x100]=0x111111;d->x[0x101]=0x222222;d->x[0x102]=0x333333;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0x108]==0 && m.scratch[0x109]==0x11 && m.scratch[0x10b]==0x11 && m.scratch[0x10c]==0 &&
          m.scratch[0x10d]==0x22 && m.scratch[0x10f]==0x22 && m.scratch[0x110]==0 && m.scratch[0x111]==0x33 &&
          m.scratch[0x113]==0x33 && d->x[4]==12,"a circular buffer of 4-byte items with an odd base and a size 2 mod 4 keeps items whole");
    d->reset();m={};node(0,0x4000,(1u<<14)|(2u<<10)|(14u<<5)|2|16,3,0x100,4,0x103,0xa);
    d->x[0x100]=0x111111;d->x[0x101]=0x222222;d->x[0x102]=0x333333;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0x104]==0 && m.scratch[0x105]==0x11 && m.scratch[0x107]==0x11 && m.scratch[0x108]==0 &&
          m.scratch[0x109]==0x22 && m.scratch[0x10b]==0x22 && m.scratch[0x100]==0 && m.scratch[0x101]==0x33 &&
          m.scratch[0x103]==0x33 && m.scratch[0x10d]==0 && d->x[4]==4,"a circular buffer of 4-byte items wraps past the doubleword its last byte is in");
    d->reset();m={};node(0,0x4000,(1u<<14)|(2u<<10)|(14u<<5)|2|16,3,0x100,0x10,0x100,0xf);
    d->x[0x100]=0x111111;d->x[0x101]=0x222222;d->x[0x102]=0x333333;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0x101]==0 && m.scratch[0x111]==0x11 && m.scratch[0x115]==0x22 && m.scratch[0x119]==0x33 && d->x[4]==0x1c,
          "a circular buffer's offset past its end runs straight on");
    d->reset();m={};node(0,0x4000,(1u<<14)|(2u<<10)|(14u<<5)|2|16,3,0x100,0xfffff8,0x100,0xf);
    d->x[0x100]=0x111111;d->x[0x101]=0x222222;d->x[0x102]=0x333333;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.scratch[0xf9]==0x11 && m.scratch[0xfd]==0x22 && m.scratch[0x101]==0x33 && d->x[4]==4,
          "a circular buffer's negative offset starts before it and runs on into it");
    d->reset();m={};node(0,0x4000,(1u<<14)|(1u<<10)|2,4,0x100,0);
    d->fifos[0]={0x100,0x108,0x106};for(u32 n=0;n<4;++n)d->x[0x100+n]=(n+1)<<8;
    d->write_data(false,0xffffd6,1);d->run_dma(&m,transfer);
    check(m.fifo[0x106]==1 && m.fifo[0x100]==2 && d->fifos[0].current==0x106,"output FIFO wraps through its own mapping");
    // Voice probe v47 on a console: a copy program that gave its scratch address in word 5 read the pages' first words.
    d->reset();m={};node(0,0x4000,(1u<<14)|(6u<<10)|(15u<<5),1,0x100,0x10,0x20);
    m.scratch[0x10]=0x11;m.scratch[0x20]=0x22;m.scratch[0x30]=0x33;
    d->write_data(false,0xffffd6,1);
    check(d->run_dma(&m,transfer) && d->x[0x100]==0x11,"a plain scratch node starts at word 4 alone, whatever word 5 holds");
    // DSP address bit 14 is no memory: the Dolby EP's IEC 61937 stuffing (its loader's service 0Ch, a
    // 16-bit FIFO node at 4000h + r0) goes out as zeros; an inward node's words go nowhere.
    d->reset();m={};m.fifo.fill(0xee);node(0,0x4000,(1u<<14)|(1u<<10)|(1u<<5)|2,4,0x4100,0);
    d->fifos[1]={0x200,0x400,0x200};for(u32 n=0;n<4;++n)d->x[0x100+n]=0x123456;
    d->write_data(false,0xffffd6,1);
    check(d->run_dma(&m,transfer) && std::all_of(m.fifo.begin()+0x200,m.fifo.begin()+0x208,[](u8 b){return b==0;}) &&
          m.fifo[0x208]==0xee && d->fifos[1].current==0x208 && d->dma.words==4,"DSP address bit 14 sends zeros");
    d->reset();m={};node(0,0x4000,(1u<<14)|(6u<<10)|(15u<<5),2,0x4010,0);
    m.scratch[0]=0x56;m.scratch[1]=0x34;m.scratch[2]=0x12;m.scratch[4]=0x21;
    const auto x_before=d->x;
    d->write_data(false,0xffffd6,1);
    check(!d->run_dma(&m,transfer) && d->x==x_before,"an inward node to DSP address bit 14 stays unmodelled");
    d->reset();m={};node(0,0x4000,(1u<<14)|(1u<<10)|(1u<<5)|2,2,0x3800,0);d->fifos[1]={0x200,0x400,0x200};
    d->write_data(false,0xffffd6,1);
    check(!d->run_dma(&m,transfer),"DSP addresses 3800-3FFF stay unmodelled");
    d->reset();m={};node(0,0,linear16,2,0x100,0);d->write_data(false,0xffffd6,1);
    check(!d->run_dma(&m,transfer) && !(d->cpu.peripheral_status&128) && d->dma.nodes==1,"cyclic chain cannot fabricate EOL");
    d->reset();m={};m.reject=true;node(0,0x4000,linear16,2,0x100,0);d->write_data(false,0xffffd6,1);
    check(!d->run_dma(&m,transfer) && !d->dma.words && !d->dma.nodes && !(d->cpu.peripheral_status&128),"failed bus transfer cannot complete descriptor");
    check(!d->write_data(false,0xffffd7,1) && d->dma.configuration==0,"unimplemented automatic DMA controls remain visible");
    d->write_reset(1);check(d->dma.control==0 && !d->dma.pending && !d->dma.words,"processor reset clears DMA runtime");
    // A core stops for a chain at the instruction that lets it move, for the board to move it then. A
    // NEXT written while the DMA is stopped, or a START while it is frozen, leaves the chain waiting
    // and the core runs on (Deus Ex: Invisible War's GP armed a chain with its DMA frozen and stopped).
    d->reset();d->program[0]=0x08f494;d->program[1]=0x25;d->program[2]=0x0c0002;
    u64 ran=0;
    check(d->run(50,ran) && ran==50 && d->dma.pending,"a chain the DMA cannot run does not stop its core");
    d->reset();
    d->program[0]=0x08f496;d->program[1]=3;d->program[2]=0x08f496;d->program[3]=1; // FREEZE, START
    d->program[4]=0;d->program[5]=0x08f496;d->program[6]=4;d->program[7]=0x0c0007;   // NOP, UNFREEZE
    check(d->run(50,ran) && ran==4 && d->cpu.pc==7,"a frozen chain stops its core at the UNFREEZE that frees it");
    // Polling instructions use ordinary peripheral reads and relative targets.
    d->reset();auto &c=d->cpu;d->program[0]=0x0cd623;d->program[1]=0;
    check(d->execute_one() && c.pc==2,"BRSET falls through for clear peripheral bit");
    c.pc=0;d->write_data(false,0xffffd6,3);
    check(d->execute_one() && c.pc==0,"BRSET loops for set peripheral bit");
    d->program[0]=0x0cd603;
    check(d->execute_one() && c.pc==2,"BRCLR falls through for set peripheral bit");
    c.pc=0;d->write_data(false,0xffffd6,4);
    check(d->execute_one() && c.pc==0,"BRCLR loops for clear peripheral bit");
    // BRSET/BRCLR #n,S,xxxx tests a DDDDDD register operand, not memory.
    d->reset();d->program[0]=0x0cc4a0;d->program[1]=4;c.data[0]=1;
    check(d->execute_one() && c.pc==4,"BRSET_S branches on a set register bit");
    c.pc=0;c.data[0]=0;
    check(d->execute_one() && c.pc==2,"BRSET_S falls through on a clear register bit");
    d->program[0]=0x0cc480;c.pc=0;c.data[0]=1;
    check(d->execute_one() && c.pc==2,"BRCLR_S falls through on a set register bit");
    c.pc=0;c.data[0]=0;
    check(d->execute_one() && c.pc==4,"BRCLR_S branches on a clear register bit");
    d->reset();d->program[0]=0x0cd0a1;c.r[0]=2;
    check(d->execute_one() && c.pc==0,"BRSET_S reads an address-register operand");
    c.pc=0;c.r[0]=0;
    check(d->execute_one() && c.pc==2,"BRSET_S address-register operand clear falls through");
    // BSET/BCLR/BCHG/BTST #n,D operate on the register file and set carry to
    // the previous bit value.
    d->reset();d->program[0]=0x0ac460;c.data[0]=0;c.sr=0;
    check(d->execute_one() && c.data[0]==1 && !(c.sr&1) && c.pc==1,"BSET_D sets a clear data-register bit");
    c.pc=0;c.data[0]=1;c.sr=0;
    check(d->execute_one() && c.data[0]==1 && (c.sr&1),"BSET_D loads carry from the previous bit");
    d->program[0]=0x0ac440;c.pc=0;c.data[0]=1;c.sr=0;
    check(d->execute_one() && c.data[0]==0 && (c.sr&1),"BCLR_D clears and loads carry");
    d->program[0]=0x0bc440;c.pc=0;c.data[0]=0;c.sr=0;
    check(d->execute_one() && c.data[0]==1 && !(c.sr&1),"BCHG_D toggles a clear bit");
    d->program[0]=0x0bc460;c.pc=0;c.data[0]=1;c.sr=0;
    check(d->execute_one() && c.data[0]==1 && (c.sr&1),"BTST_D leaves the data register unchanged");
    d->program[0]=0x0afa74;c.pc=0;c.omr=0;
    check(d->execute_one() && c.omr==0x100000 && c.pc==1,"BSET_D reaches the OMR DDDDDD encoding");
    d->program[0]=0x0afa54;c.pc=0;
    check(d->execute_one() && c.omr==0 && (c.sr&1),"BCLR_D reaches the OMR DDDDDD encoding");
    d->program[0]=0x000008;c.pc=0;c.accumulator[0]=0x00ffffffffffffffull;
    check(d->execute_one() && c.accumulator[0]==0 && (c.sr&5)==5,"INC A wraps the 56-bit accumulator with carry and zero");
    d->program[0]=0x000009;c.pc=0;c.accumulator[1]=0x123456;
    check(d->execute_one() && c.accumulator[1]==0x123457,"INC B increments the low accumulator word");
    d->program[0]=0x60f413;d->program[1]=0x122;c.pc=0;c.r[0]=0;c.accumulator[0]=0x123456;
    check(d->execute_one() && c.r[0]==0x122 && c.accumulator[0]==0 && c.pc==2,"parallel MOVE immediate and CLR A both execute");
    d->reset();c.pc=10;d->program[10]=0x0a8581;d->program[11]=3;
    check(d->execute_one() && c.pc==3,"JCLR uses absolute target for clear peripheral bit");
    c.pc=10;c.peripheral_status=2;
    check(d->execute_one() && c.pc==12,"JCLR falls through over target extension");
    d->program[10]=0x0a85a1;c.pc=10;
    check(d->execute_one() && c.pc==3,"JSET uses absolute target for set peripheral bit");
    d->reset();d->program[0]=0x0140c6;d->program[1]=0x003fff;c.accumulator[0]=0xab123456fedcbaull;c.sr=0xc003ff;
    check(d->execute_one() && c.accumulator[0]==0xab003456fedcbaull && c.sr==0xc003f1,"AND changes A1 only and updates NZV");
    d->program[2]=0x08ce14;
    c.accumulator[0]=0x00000123000000ull;
    check(d->execute_one() && d->dma.next==0x123,"MOVEP accumulator writes peripheral");
    // MOVEP X:FFFFD4,X0: register form has low bits 00pppppp.
    d->program[3]=0x084414;
    check(d->execute_one() && c.data[0]==0x123,"MOVEP peripheral reads register");

    // The Dolby Digital encoder not run: DirectSound's parameter block, landing at X:BC0 through the
    // EP's DMA (LSB24 words; word 0 = 18h, its length), has its encoder word X:BC2 cleared.
    {
        const auto run_block=[&](DSP56300::kind model,std::array<u32,4> head,bool split,bool skip=true) {
            auto e=std::make_unique<DSP>(model);
            e->skip_ac3_encoder=skip;
            memory m{};
            for(u32 n=0;n<24;++n) {
                const u32 word=n<4?head[n]:0x111111*n;
                for(u32 j=0;j<4;++j)m.scratch[n*4+j]=u8(word>>(j*8));
            }
            constexpr u32 lsb24=(1u<<14)|(6u<<10)|(15u<<5);
            const auto put=[&](u32 at,u32 next,u32 count,u32 address,u32 offset) {
                const u32 words[]{next,lsb24,count,address,offset,0,0};
                for(u32 n=0;n<7;++n)e->x[at+n]=words[n];
            };
            if(split){put(0,7,2,0xbc0,0);put(7,0x4000,22,0xbc2,8);}
            else put(0,0x4000,24,0xbc0,0);
            e->write_data(false,0xffffd6,1);
            const bool ran=e->run_dma(&m,transfer);
            return std::tuple{ran,e->x[0xbc1],e->x[0xbc2],e->x[0xbc3],e->ac3_encoder_skips,std::move(e)};
        };
        using kind=DSP56300::kind;
        auto [ran,bc1,bc2,bc3,skips,e]=run_block(kind::encoder,{0x18,1,1,0},false);
        check(ran && bc1==1 && bc2==0 && bc3==0 && skips==1,"the EP's AC-3 encoder word is cleared as its parameter block lands");
        e->reset();
        check(e->skip_ac3_encoder,"the encoder skip survives a reset");
        auto [ran2,bc1b,bc2b,bc3b,skips2,e2]=run_block(kind::encoder,{0x18,1,1,0},true);
        check(ran2 && bc2b==0 && skips2==1,"a parameter block split across nodes is caught");
        auto [ran3,bc1c,bc2c,bc3c,skips3,e3]=run_block(kind::encoder,{0x18,0,0,2},false);
        check(ran3 && bc2c==0 && bc3c==2 && skips3==0,"a stereo block is left alone");
        auto [ran4,bc1d,bc2d,bc3d,skips4,e4]=run_block(kind::encoder,{0x17,1,1,0},false);
        check(ran4 && bc2d==1 && skips4==0,"words that are not the parameter block are left alone");
        auto [ran5,bc1e,bc2e,bc3e,skips5,e5]=run_block(kind::general,{0x18,1,1,0},false);
        check(ran5 && bc2e==1 && skips5==0,"the GP is never touched");
        auto [ran6,bc1f,bc2f,bc3f,skips6,e6]=run_block(kind::encoder,{0x18,1,1,0},false,false);
        check(ran6 && bc2f==1 && skips6==0,"an EP without the skip runs the encoder as DirectSound asks");
    }
}

template<class Check> void dsp_dma_board_tests(XBOX::core &b,Check check) {
    b.reset();auto &gp=b.apu.gp;auto &ep=b.apu.ep;
    // The board's EP never runs the Dolby Digital encoder; a recording made with the old
    // xbox_dolby_encoder option set to 0 (LLE) changes nothing.
    b.option_changed("xbox_dolby_encoder",0);
    check(ep.skip_ac3_encoder && !gp.skip_ac3_encoder,"the board's EP skips the AC-3 encoder, and only the EP");
    const auto setup=[&](DSP56300::core &d,bool outward) {
        d.reset_control=3;d.cpu.booted=true;
        d.scratch_table=0x7000;d.scratch_max_sge=1;
        d.x[0]=0x4000;d.x[1]=(1u<<14)|(6u<<10)|(15u<<5)|(outward?2:0);
        d.x[2]=2;d.x[3]=0x100;d.x[4]=4092;
        d.program[0]=0x08f496;d.program[1]=1;d.program[2]=0x0c0002;
    };
    b.write_memory(0x7000,0x8000,4);b.write_memory(0x7008,0xa000,4);
    b.write_memory(0x8ffc,0x654321,4);b.write_memory(0xa000,0xfedcba,4);
    setup(gp,true);setup(ep,false);
    gp.program[0]=0;gp.program[1]=0;gp.program[2]=0x08f496;gp.program[3]=1;gp.program[4]=0x0c0004;
    gp.x[0x100]=0x123456;gp.x[0x101]=0xabcdef;
    b.apu_pci.command=6;
    // EP reads at instruction 1; GP writes at instruction 3. Whole-GP-first
    // catch-up would incorrectly let EP observe data from the future.
    b.advance_apu(4000);
    check(!b.stopped.valid && ep.x[0x100]==0x654321 && ep.x[0x101]==0xfedcba && gp.dma.words==2 && ep.dma.words==2,"GP and EP DMA follow chronological instruction time");
    check(b.read_memory(0x8ffc,4)==0x123456 && b.read_memory(0xa000,4)==0xabcdef,"DSP scratch DMA crosses discontiguous SGE pages");
    b.reset();setup(gp,true);gp.x[0x100]=0x123456;
    b.advance_apu(1000);check(gp.dma.pending && !gp.dma.words && !b.stopped.valid,"DSP DMA waits for PCI bus mastering");
    b.apu_pci.command=6;b.advance_apu(2000);
    check(!gp.dma.pending && gp.dma.words==2 && !b.stopped.valid,"a waiting chain moves once the APU may master the bus");
    // The recompiled GP armed a chain with its DMA frozen and stopped, then looped: each run stopped
    // for the chain before running anything once the budget left was short of a pass, and the board
    // had nothing to move, so the catch-up never ended. A block starts while budget is left and runs
    // whole: the last pass goes past the budget and the next slice gives the overshoot back.
    b.reset();gp.reset_control=3;gp.cpu.booted=true;
    DSP56300::JIT::enable(gp,false,false);
    gp.program[0]=0x08f496;gp.program[1]=3;gp.program[2]=0x08f496;gp.program[3]=2; // FREEZE, STOP
    gp.program[4]=0x08f494;gp.program[5]=0x25;                                     // NEXT
    for(u32 pc=6;pc<13;++pc)gp.program[pc]=0;gp.program[13]=0x0c0006;            // an 8-instruction loop
    b.advance_apu(2001*XBOX::core::timing_hz/160'000'000); // 1000.5 instructions of board time
    check(!b.stopped.valid && gp.cpu.instructions>=1000 && gp.cpu.instructions<1008 &&
          gp.budget_debt==gp.cpu.instructions-1000 && gp.dma.pending && !gp.dma.words,
          "a recompiled core runs its whole budget past a chain its DMA cannot run");
    // Slices of 10 instructions against 8-instruction passes: kept, the overshoot would add up to
    // hundreds of instructions.
    for(u64 n=1010;n<=2000;n+=10)b.advance_apu((n*XBOX::core::timing_hz*2+159'999'999)/160'000'000);
    check(gp.cpu.instructions>=2000 && gp.cpu.instructions<2008 && gp.budget_debt==gp.cpu.instructions-2000,
          "the next slice gives back what the last pass ran past its budget");
    gp.jit.reset();
    b.reset();gp.reset_control=3;gp.cpu.booted=true;gp.program[0]=0x08f484;gp.program[1]=1;gp.program[2]=0x0c0002;
    b.apu.se_control=0x0f;
    const u64 frame=(XBOX::core::timing_hz*32+47999)/48000;
    const u64 one_more=(XBOX::core::timing_hz*2+159'999'999)/160'000'000+1; // just over an instruction
    b.advance_apu(frame-1);check(gp.cpu.frame_wait && gp.cpu.instructions==1 && gp.cpu.pc==2,"GP frame yield stops further instruction retirement");
    b.advance_apu(frame);check(!gp.cpu.frame_wait && gp.cpu.instructions==1 && (gp.cpu.peripheral_status&2),"sample32 releases GP yield without early execution");
    b.advance_apu(frame+one_more);check(gp.cpu.instructions==2,"GP resumes after next frame boundary");
    b.reset();ep.reset_control=3;ep.cpu.booted=true;ep.program[0]=0x08f484;ep.program[1]=1;ep.program[2]=0x0c0000;
    b.apu.se_control=0x0f;b.advance_apu(frame-1);
    check(ep.cpu.frame_wait && ep.cpu.instructions==1 && ep.cpu.pc==2,"EP start-frame write yields at the same audio boundary");
    // The EP's frame is an AC-3 block: every eighth APU frame counted from its release (here the
    // board's reset), the first in the release frame.
    b.advance_apu(frame);
    check(!ep.cpu.frame_wait && ep.cpu.instructions==1 && (ep.cpu.peripheral_status&2),"the EP's first block starts in its release frame");
    b.advance_apu(frame+2*one_more);check(ep.cpu.instructions==3 && ep.cpu.frame_wait,"EP resumes at its block without an event poll");
    const u64 block=(XBOX::core::timing_hz*(256+32)+47999)/48000;
    b.advance_apu(block-1);check(ep.cpu.frame_wait && ep.cpu.instructions==3,"EP waits out its 256-sample block (seven 32-sample frames)");
    b.advance_apu(block);
    check(!ep.cpu.frame_wait && ep.cpu.instructions==3 && (ep.cpu.peripheral_status&2),"the eighth frame on starts the EP's next block and latches its own status");
    b.advance_apu(block+2*one_more);check(ep.cpu.instructions==5 && ep.cpu.frame_wait,"EP resumes after the block boundary without an event poll");
    b.reset();
    std::array<u8,29056> encoder{};
    ep.load_encoder_rom(encoder);
    const u64 window=(XBOX::core::timing_hz*2+159999999)/160000000;
    b.apu_pci.memory_bar=0xfe800000;b.apu_pci.command=6;
    b.write_memory(0xfe85fffc,3,4);
    b.advance_apu(window);check(ep.cpu.booted && !ep.cpu.instructions && ep.cpu.observed_ticks==window,"EP release anchors instruction clock without executing held time");check(ep.cpu.booted && !ep.cpu.instructions && ep.cpu.observed_ticks==window,"EP release anchors instruction clock without executing held time");check(ep.cpu.booted && !ep.cpu.instructions && ep.cpu.observed_ticks==window,"EP release anchors instruction clock without executing held time");
    // One window's instruction (its program is NOPs): the interpreter retires exactly it; the
    // recompiler runs the block it starts whole, the overshoot owed to the next slice (budget_debt).
    const auto one_window=[&] {
        return ep.cpu.pc==ep.cpu.instructions &&
               (ep.jit?ep.cpu.instructions>=1 && ep.budget_debt==ep.cpu.instructions-1:ep.cpu.instructions==1);
    };
    b.advance_apu(window*2);check(one_window(),"anchored EP retires first instruction only from its own window");
    b.write_memory(0xfe85fffc,1,4);b.advance_apu(window*3);
    b.write_memory(0xfe85fffc,3,4);b.advance_apu(window*4);
    check(!ep.cpu.instructions && ep.cpu.observed_ticks==window*4 && b.apu.irq()==false,"processor hold discards pending counting and release re-anchors");
    b.advance_apu(window*5);check(one_window(),"post-hold release runs without accumulating reset time");
    b.reset();
}
