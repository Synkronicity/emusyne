// The DSP recompiler against the interpreter: random programs over random machine state, every
// region run replayed through the interpreter and compared field by field (JIT::enable's check).
// Programs mix random words (mostly parallel moves and data-ALU operations) with templates for the
// forms random words rarely hit: loops, calls, branches, bit tests, peripheral moves, mode changes.
namespace {
struct dsp_program_builder {
    std::mt19937_64 &rng;
    DSP56300::core &d;
    u32 length;
    u32 pick(u32 n){return u32(rng()%n);}
    u32 target(){return pick(length);}
    // An address an extension word or register holds: mostly small; on the EP now and then in Y's far
    // reaches (the ROM, the mirrors of RAM and ROM every 2000h words, the unmodelled gaps).
    u32 address(u32 small) {
        if(d.model!=DSP56300::kind::encoder || pick(4))return pick(small);
        static const u32 bases[]={0x800,0x800,0x2000,0x2800,0x100,0x1000,0xffe800};
        const u32 base=bases[pick(std::size(bases))];
        return base+pick(base==0x2000?0x100:0x800);
    }

    // One instruction at pc (with its extension word when it has one); returns its length.
    u32 emit(u32 pc) {
        auto &p=d.program;
        const auto one=[&](u32 w){p[pc]=w&0xffffff;return 1u;};
        const auto two=[&](u32 w,u32 x){p[pc]=w&0xffffff;p[(pc+1)&0xfff]=x&0xffffff;return 2u;};
        const u32 kind=pick(100);
        if(kind<55) {
            // A random parallel instruction the architecture defines; an extension word, when the
            // encoding has one, is mostly a small address or immediate.
            for(u32 attempt=0;attempt<16;++attempt) {
                const u32 w=(0x100000|u32(rng()&0xfffff)|(pick(16)<<20))&0xffffff;
                DSP56300::instruction ins;DSP56300::core::fault why{};
                p[pc]=w;p[(pc+1)&0xfff]=0;
                if(!d.decode(pc,w,false,ins,why))continue;
                if(ins.words==2)return two(w,pick(4)?address(0x400):(pick(2)?0xffffc5u:u32(rng()&0xffffff)));
                return 1;
            }
            return one(0);
        }
        const u32 cc=pick(16),reg6=pick(2)?4+pick(12):16+pick(16),n=pick(24);
        if(kind>=94) {
            // REP: #count (mostly small, now and then 0: annulled), a register (LC, an address or data
            // register) or memory, then the word it repeats: a random parallel instruction, or one
            // of the single-word forms filters repeat.
            u32 len;
            switch(pick(4)) {
                case 0:case 1: {const u32 c=pick(8)?pick(12):pick(16)?0:pick(4096);len=one(0x0600a0|((c&0xff)<<8)|((c>>8)&0xf));break;}
                case 2: {static const u32 regs[]={4,5,6,7,16,17,18,19,24,25,63,60};len=one(0x06c020|(regs[pick(12)]<<8));break;}
                default:len=one(0x060020|(pick(64)<<8)|(pick(2)<<6));break;
            }
            const u32 body=pc+len;
            if(body>=length)return len;
            switch(pick(12)) {
                case 9: { // words a REP may not repeat: the core stops at the first pass
                    static const u32 words[]={0x00000c,0x0c0000,0x0a8085,0x060180,0x000004,0x000086};
                    p[body]=words[pick(std::size(words))];return len+1;
                }
                case 10: { // ILLEGAL, an undefined code, DEBUGcc, RESET, LRA Rn,D
                    static const u32 words[]={0x000005,0x00000f,0x000300,0x000084,0x04c004};
                    const u32 w=words[pick(std::size(words))];
                    p[body]=w==0x000300?w|cc:w==0x04c004?w|(pick(8)<<8)|(4+pick(4)):w;return len+1;
                }
                case 11: { // mode changes: MOVEC #xx,Mn, BSET/BCLR on SR, ANDI/ORI on MR
                    static const u32 bits[]={0,1,2,3,8,9,10,11,19,20,21};
                    switch(pick(3)) {
                        case 0:p[body]=0x0500a0|(pick(2)?0xff00:0x0f00)|pick(8);break;
                        case 1:p[body]=0x0af940|(pick(2)<<5)|bits[pick(std::size(bits))];break;
                        default:p[body]=(pick(2)?0x0000f8:0x0000b8)|(pick(256)<<8);break;
                    }
                    return len+1;
                }
                case 5:p[body]=0x01d815|(pick(8)<<8)|(pick(2)<<3);return len+1;            // NORM Rn,D
                case 6:p[body]=pick(2)?0x0c1e20|((2+pick(6))<<1)|pick(2):0x0c1e00|(pick(4));return len+1; // NORMF, CLB
                case 7:p[body]=pick(2)?0x0100c0|(pick(32)<<8)|(pick(4)<<4)|(pick(2)<<3)|pick(8) // MPY/MAC #n
                                      :0x012680|(pick(2)<<8)|(pick(2)<<6)|(pick(2)<<5)|(pick(2)<<4)|pick(16);return len+1;
                case 8:p[body]=pick(2)?0x0c1e40|(pick(2)<<5)|(pick(2)<<4)|((2+pick(6))<<1)|pick(2) // ASx/LSx by register
                                      :(pick(2)?0x0c1e10:0x0c1e30)|((2+pick(6))<<1)|pick(2);return len+1;
                case 4:p[body]=0x018040|(pick(4)<<4)|(pick(2)<<3);return len+1;            // DIV S,D
                case 0:p[body]=0x000008|(pick(2)<<1)|pick(2);return len+1;                  // INC/DEC
                case 1:p[body]=0x0c1c00|((pick(2)?0xc:0xd)<<8)|(pick(2)<<7)|(pick(8)<<1)|pick(2);return len+1; // ASR/ASL #i
                default:
                    for(u32 attempt=0;attempt<16;++attempt) {
                        const u32 w=(0x100000|u32(rng()&0xfffff)|(pick(16)<<20))&0xffffff;
                        DSP56300::instruction ins;DSP56300::core::fault why{};
                        p[body]=w;
                        if(!d.decode(body,w,true,ins,why) || ins.words!=1)continue;
                        return len+1;
                    }
                    p[body]=0;return len+1;
            }
        }
        // Control registers: M0-M7, EP, VBA, SC, SZ, SR, OMR, SP, SSH, SSL, LA, LC.
        static const u32 controls[]={32,33,34,35,36,37,38,39,42,48,49,56,57,58,59,60,61,62,63};
        const u32 control=controls[pick(std::size(controls))];
        // The templates, each as likely as the others (kind % N over this range would skip some).
        switch(pick(51)) {
            case 46:return two(0x0a7080|(pick(2)<<16)|(pick(8)<<8)|(pick(2)<<6)|control,u32(i64(pick(64))-32)&0xffffff); // MOVE X/Y:(Rn+xxxx),control and back
            case 47:return one(0x074080|(pick(2)<<15)|(((pick(2)?4:3)<<3|pick(8))<<8)|control);  // MOVE(M) control with P:(Rn)/(Rn)+
            case 48:return one(pick(2)?0x0440c5|(pick(2)<<15)|(control<<8):0x084005|(pick(2)<<15)|(control<<8)); // MOVEP control with x:$ffffc5
            case 49:return two((pick(2)?0x0bc000:0x0ac000)|(60<<8)|(pick(2)<<5)|pick(24),target()); // JCLR/JSET/JSCLR/JSSET #n,SSH
            case 50:return two(0x05f020|(pick(2)<<15)|(control&31),0xffffc5);                    // MOVEC control with x:$ffffc5
            case 44:return one(pick(2)?0x00008c:0x000210|cc);                                   // ENDDO, BRKcc
            case 45: { // MOVE(M) S,P:ea / P:ea,D and S,P:aa / P:aa,D (P:aa writes can rewrite the program)
                static const u32 regs[]={4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31};
                const u32 dd=regs[pick(std::size(regs))],w=pick(2)<<15;
                if(pick(2)) {
                    static const u32 modes[]={0,1,2,3,4,5,7};
                    return one(0x074080|w|(((modes[pick(7)]<<3)|pick(8))<<8)|dd);
                }
                return one(0x070000|w|(pick(64)<<8)|dd);
            }
            case 29:return one(0x01d815|(pick(8)<<8)|(pick(2)<<3));                             // NORM Rn,D
            case 30:return one(0x0c1e20|((2+pick(6))<<1)|pick(2));                               // NORMF S,D
            case 31:return one(0x0c1e00|(pick(2)<<1)|pick(2));                                   // CLB S,D
            case 32:return one(0x0c1e40|(pick(2)<<5)|(pick(2)<<4)|((2+pick(6))<<1)|pick(2));    // ASL/ASR S1,S2,D
            case 33:return one((pick(2)?0x0c1e10:0x0c1e30)|((2+pick(6))<<1)|pick(2));            // LSL/LSR S,D
            case 34:return one(0x0c1b80|((2+pick(6))<<1)|pick(2));                               // MERGE S,D
            case 35: { // EXTRACT/EXTRACTU S1,S2,D or #CO,S2,D
                const u32 u=pick(2)<<7,s2=pick(2)<<4,dd=pick(2);
                if(pick(2))return one(0x0c1a00|u|s2|((2+pick(6))<<1)|dd);
                return two(0x0c1800|u|s2|dd,(pick(57)<<12)|pick(64));
            }
            case 36: { // INSERT S1,qqq,D or #CO,qqq,D
                const u32 q=(2+pick(6))<<4,dd=pick(2);
                if(pick(2))return one(0x0c1b00|q|((2+pick(6))<<1)|dd);
                return two(0x0c1900|q|dd,(pick(57)<<12)|pick(64));
            }
            case 37:return one(0x0100c0|(pick(32)<<8)|(pick(4)<<4)|(pick(2)<<3)|pick(8));      // MPY/MAC (+-)S,#n,D
            case 38:return two(0x0141c0|(pick(4)<<4)|(pick(2)<<3)|pick(8),u32(rng()&0xffffff)); // MPYI/MACI #xxxx,S,D
            case 39:return one(0x012680|(pick(2)<<8)|(pick(2)<<6)|(pick(2)<<5)|(pick(2)<<4)|pick(16)); // MPY/MAC su,uu
            case 40: { // DMACss/su/uu
                static const u32 ss[][2]={{0,0},{1,0},{1,1}};const auto &m=ss[pick(3)];
                return one(0x012480|(m[0]<<8)|(m[1]<<6)|(pick(2)<<5)|(pick(2)<<4)|pick(16));
            }
            case 41: { // LRA Rn,D or LRA xxxx,D
                static const u32 regs[]={4,5,6,7,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31};
                const u32 dd=regs[pick(std::size(regs))];
                if(pick(2))return one(0x04c000|(pick(8)<<8)|dd);
                return two(0x044040|dd,u32(i64(pick(64))-32)&0xffffff);
            }
            case 42: { // VSL S,i,L:ea
                static const u32 modes[]={0,1,2,3,4,5,7};
                return one(0x0ac0c0|(pick(2)<<16)|(((modes[pick(7)]<<3)|pick(8))<<8)|(pick(2)<<4));
            }
            case 43: // ILLEGAL, TRAP(cc), DEBUG(cc), WAIT, STOP (rare: the core idles from there), RESET, the cache ops
                switch(pick(10)) {
                    case 0:return one(0x000005);
                    case 1:return one(pick(2)?0x000006:0x000010|cc);
                    case 2:return one(pick(4)?0x000300|cc:0x000200);
                    case 3:return one(pick(8)?0x000300|cc:(pick(2)?0x000086:0x000087));
                    case 4:return one(0x000084);
                    case 5:case 6:return one(1+pick(3));
                    default: {
                        static const u32 modes[]={0,1,2,3,4,5,7};
                        return one(0x0ac081|(pick(2)<<16)|(((modes[pick(7)]<<3)|pick(8))<<8));
                    }
                }
            case 27: { // ANDI/ORI #xx on MR (mostly the scaling bits), COM or EOM
                static const u32 ee[]={0,0,0,2,3};
                const u32 e=ee[pick(5)];
                const u32 imm=e==0?(pick(4)?(pick(2)?0x04|pick(2)*0x08:0xf3):pick(256)):pick(256);
                return one((pick(2)?0x0000f8:0x0000b8)|e|(imm<<8));
            }
            case 28: { // MOVEC #xx,Mn: a modulo, linear or reverse-carry mode for an address register
                static const u32 values[]={0xff,0x0f,0x3f,0x07,0x00};
                return one(0x0500a0|(values[pick(5)]<<8)|pick(8));
            }
            case 23: { // JMP/JSR/Jcc/JScc ea: an address register mode (0-5, 7)
                static const u32 modes[]={0,1,2,3,4,5,7};
                const u32 ea=(modes[pick(7)]<<3)|pick(8),call=pick(2);
                return one((pick(2)?0x0ac0a0|cc:0x0ac080)|(call<<16)|(ea<<8));
            }
            case 24: { // BRA/BSR/Bcc/BScc Rn
                static const u32 forms[]={0xc0,0x80,0x40,0x00};
                const u32 f=forms[pick(4)];
                return one(0x0d1800|(pick(8)<<8)|f|((f==0x40 || f==0)?cc:0));
            }
            case 25:return two(0x0b8080|(0x05<<8)|(pick(2)<<5)|pick(12),target()); // JSCLR/JSSET #n,x:$ffffc5
            case 26:return two(0x0bc000|(reg6<<8)|(pick(2)<<5)|n,target());            // JSCLR/JSSET #n,reg
            case 0: { // DO / DOR #count: a short body; now and then one ending before the DO's end (its
                      // own extension word included) or one spanning the program (later DOs nest in it)
                const u32 count=pick(5),shape=pick(10);
                const u32 last=shape==0?(pc>=3?pc-pick(3):pc+1):shape==1?pc+1:shape==2?length-1:std::min(length-1,pc+2+pick(6));
                const bool dor=pick(2);
                return two(0x060080|((count&0xff)<<8)|((count>>8)&0xf)|(dor?0x10:0),dor?last-pc:last);
            }
            case 1: {const u32 last=std::min(length-1,pc+2+pick(6));return two(0x06c000|(reg6<<8),last);} // DO reg
            case 2:return one(0x0c0000|target());                                     // JMP
            case 3:return one(0x0e0000|(cc<<12)|target());                            // Jcc
            case 4:return one(0x0d0000|target());                                     // JSR
            case 5:return one(0x0f0000|(cc<<12)|target());                            // JScc
            case 6: {                                                                 // BRA/Bcc/BSR/BScc
                const u32 k=pick(4),disp=(target()-pc)&0x1ff;
                return one(0x050000|((k>=2?0:cc)<<12)|(k<<10)|(((disp>>5)&0xf)<<6)|(disp&0x1f));
            }
            case 7:return one(0x00000c);                                              // RTS
            case 8:return two(0x0a8080|(0x05<<8)|(pick(2)<<5)|pick(12),target());    // JCLR/JSET #n,x:$ffffc5
            case 9:return two(0x0ac000|(reg6<<8)|(pick(2)<<5)|n,target());            // JCLR/JSET #n,reg
            case 10:return two(0x08f485,pick(0x100));                                 // MOVEP #xx,x:$ffffc5
            case 11:return pick(4)?one(0x0444b9|pick(4)):one(0x04c4b9);               // MOVEC SR,Xn / X0,SR
            case 12:return one(pick(2)?0x0af974:0x0af954);                            // BSET/BCLR #20,SR (SM)
            case 13:return one((pick(2)?0x0000b9:0x0000f9)|(pick(256)<<8));           // ANDI/ORI #xx,CCR
            case 14: {                                                                // ADD/SUB/CMP/AND/OR/EOR #xx,D
                static const u32 ops[]={0,2,3,4,5,6};const u32 op=ops[pick(6)];
                if(pick(2))return one(0x014080|(pick(64)<<8)|(pick(2)<<3)|op);
                return two(0x0140c0|(pick(2)<<3)|op,u32(rng()&0xffffff));
            }
            case 15:return one(0x0c1c00|((pick(2)?0xc:0xd)<<8)|(pick(2)<<7)|(pick(64)<<1)|pick(2)); // ASR/ASL #ii
            case 16:return one(0x0c1e80|(pick(2)<<6)|(pick(32)<<1)|pick(2));          // LSL/LSR #ii
            case 17: {const u32 jjj=pick(2)?0:4+pick(4);return one(0x020000|(cc<<12)|(jjj<<4)|(pick(2)<<3));} // Tcc
            case 18:return one(0x044000|(pick(4)<<11)|(pick(8)<<8)|(16+pick(16)));     // LUA ea,Rn/Nn
            case 19:return one(0x000008|(pick(2)<<1)|pick(2));                        // INC/DEC
            case 20: {const u32 ggg=pick(2)?0:4+pick(4);return one(0x0c1ff0|(ggg<<1)|pick(2));} // CMPU
            case 21: { // MOVE X/Y:(Rn+xxx),D and back
                const u32 bits=pick(128);
                return one(0x020080|((bits&0x7e)<<10)|(pick(8)<<8)|((bits&1)<<6)|(pick(2)<<5)|(pick(2)<<4)|(4+pick(12)));
            }
            case 22:if(pick(2))return one(0x018040|(pick(4)<<4)|(pick(2)<<3));        // DIV S,D, or a bit operation
                [[fallthrough]];
            default:return one(0x0a0000|(pick(64)<<8)|(pick(2)<<6)|(pick(2)<<5)|n|(pick(2)<<16)); // BCLR/BSET/BCHG/BTST #n,aa
        }
    }
};
}

int dsp_jit_fuzz(u64 programs,u64 seed) {
    using namespace DSP56300;
    std::mt19937_64 rng(seed);
    u64 mismatches=0,runs=0,faults=0,regions=0,region_runs=0;
    std::array<u64,8> fault_kinds{};
    const bool show_faults=std::getenv("EMUSYNE_DSP_FUZZ_FAULTS")!=nullptr;
    for(u64 it=0;it<programs;++it) {
        if(std::getenv("EMUSYNE_DSP_FUZZ_TRACE")){std::printf("program %llu\n",(unsigned long long)it);std::fflush(stdout);}
        const bool encoder=rng()&1;
        auto d=std::make_unique<core>(encoder?kind::encoder:kind::general);
        JIT::enable(*d,true,false);
        auto &c=d->cpu;
        const u32 length=16+u32(rng()%48);
        dsp_program_builder b{rng,*d,length};
        u32 end=0;
        while(end<length)end+=b.emit(end);
        d->program[end]=0x0c0000; // JMP $0
        for(auto &w:d->x)w=u32(rng()&0xffffff);
        for(auto &w:d->y)w=u32(rng()&0xffffff);
        if(encoder)for(auto &w:d->y_rom)w=u32(rng()&0xffffff); // any contents: the ROM's are not the point
        for(auto &w:d->mix)w=u32(rng()&0xffffff);
        const u32 range=encoder?0x100:0x400;
        // Address modes: linear half the time, else modulo (powers of two and not), reverse carry,
        // multiple wrap-around, now and then a reserved value; offsets mostly small, some a whole
        // modulo block or the extremes.
        static const u32 modes[]={0x00000f,0x000003,0x000013,0x00003f,0x000063,0x0000ff,0x0001ff,0xff0007,0,0,
                                  0x008003,0x00800f,0x0080ff,0x00c000};
        static const u32 offsets[]={16,0xfffff0,32,64,0xffffc0,256,0x13,0xffffed,0x100,0x7fffff,0x800000};
        for(u32 i=0;i<8;++i) {
            c.r[i]=encoder?b.address(range):u32(rng()%range);
            c.n[i]=rng()%10<7?u32(i64(rng()%9)-4)&0xffffff:offsets[rng()%std::size(offsets)];
            c.m[i]=rng()%2?0xffffff:modes[rng()%std::size(modes)];
        }
        for(auto &v:c.data)v=u32(rng()&0xffffff);
        for(auto &a:c.accumulator)a=u64(i64(rng())>>(8+rng()%24))&((1ull<<56)-1);
        c.sr=0xc00300|u32(rng()&0xff);
        if(rng()&1)c.sr|=1u<<20;                  // SM
        if(rng()&1)c.sr|=1u<<21;                  // RM
        if(rng()%16==0)c.sr|=u32(rng()%3)<<10;    // scaling
        if(rng()%4==0)c.sr|=1u<<19;               // CE: the cache instructions only update their address
        if(rng()%8==0)c.sr|=1u<<14;               // DM: four multiplies as double-precision steps
        if(rng()%8==0)c.sr|=1u<<17;               // SA: the 40-bit data ALU on 16-bit data
        if(rng()%8==0) {
            // SC: the AGU and the program controller's registers move 16 bits; an address register
            // now and then holds bits above them.
            c.sr|=1u<<13;
            for(auto &r:c.r)if(rng()%4==0)r|=u32(1+rng()%255)<<16;
        }
        if(rng()%8==0) {c.omr=1u<<20;c.ep=0x80;c.sz=0x20;} // the stack extension
        c.sp=u32(rng()%3);c.sc=c.sp;
        for(auto &s:c.stack){s.ssh=u32(rng()%length);s.ssl=0xc00300;}
        c.lc=u32(rng()%4);c.la=u32(rng()%length);
        // Exceptions (illegal words, stack errors, traps) run their vector's two words: NOPs, any
        // instruction the builder makes (a change of flow ends the fast interrupt; DO, REP, RTS and
        // the like are not allowed there and stop the core), or a JSR into a long interrupt routine at
        // $220 that returns with RTI.
        c.vba=0x200;for(u32 i=0x200;i<0x230;++i)d->program[i]=0;
        for(u32 v=0x202;v<0x20a;v+=2) {
            const u32 pick=u32(rng()%8);
            if(pick<3)continue;
            if(pick==3){d->program[v]=0x0d0220;continue;}
            b.emit(v);
        }
        {u32 at=0x220;while(at<0x224)at+=b.emit(at);d->program[at]=0x000004;}
        c.peripheral_status=u32(rng()&0xff);
        // A chain in flight, finishing after the first instruction (as every chain a core starts does).
        if(rng()%4==0){d->dma.in_flight=true;d->dma.control=16;d->dma.done_at=1+rng()%200;}
        const auto original=d->program;const core::execution start=d->cpu;
        // The program as generated and its initial state: on a mismatch (EMUSYNE_DSP_FUZZ_STOP), or
        // before program N runs (EMUSYNE_DSP_FUZZ_SHOW=N).
        const auto show=[&] {
            std::printf("program %llu (%s), as generated:\n",(unsigned long long)it,encoder?"EP":"GP");
            for(u32 pc=0;pc<=end;) {
                instruction ins;core::fault why{};
                const u32 w=original[pc];
                const bool ok=d->decode(pc,w,false,ins,why);
                std::printf("  %04x %06x %s\n",pc,w,ok?disassemble(ins,pc).c_str():"(undecodable)");
                pc+=ok?ins.words:1;
            }
            std::printf("initial: sr %06x omr %06x sp %x sc %x lc %x la %x r %x %x %x %x %x %x %x %x n %x %x %x %x %x %x %x %x\n",
                start.sr,start.omr,start.sp,start.sc,start.lc,start.la,start.r[0],start.r[1],start.r[2],start.r[3],start.r[4],start.r[5],
                start.r[6],start.r[7],start.n[0],start.n[1],start.n[2],start.n[3],start.n[4],start.n[5],start.n[6],start.n[7]);
            std::printf("m:");for(u32 m:start.m)std::printf(" %x",m);std::printf("\n");
            std::printf("stack:");for(const auto &e:start.stack)std::printf(" %x/%x",e.ssh,e.ssl);std::printf("\n");
        };
        if(const char *at=std::getenv("EMUSYNE_DSP_FUZZ_SHOW"); at && std::strtoull(at,nullptr,10)==it){show();std::fflush(stdout);}
        for(u32 call=0;call<24;++call) {
            u64 executed=0;
            ++runs;
            if(!d->run(1+rng()%400,executed)) {
                ++faults;
                const auto why=u32(d->cpu.stopped);
                if(why<fault_kinds.size())++fault_kinds[why];
                if(show_faults) {
                    instruction ins;core::fault w{};
                    const u32 word=d->cpu.fault_word;
                    std::printf("  fault %u at %04x %06x %s\n",why,d->cpu.pc,word,
                                d->decode(d->cpu.pc,word,false,ins,w)?disassemble(ins,d->cpu.pc).c_str():"(undecodable)");
                }
                break;
            }
            d->cpu.frame_wait=false;d->dma.pending=false;
        }
        const auto &j=*d->jit;
        mismatches+=j.mismatches;regions+=j.stats.regions;region_runs+=j.stats.entries_run;
        if(j.mismatches && std::getenv("EMUSYNE_DSP_FUZZ_STOP")) {
            show();
            break;
        }
    }
    std::printf("DSP JIT fuzz: %llu programs, %llu runs (%llu stopped on a fault), %llu regions, %llu region runs checked, %llu mismatches\n",
        (unsigned long long)programs,(unsigned long long)runs,(unsigned long long)faults,(unsigned long long)regions,
        (unsigned long long)region_runs,(unsigned long long)mismatches);
    std::printf("  stops by fault: opcode %llu program_address %llu data_address %llu stack %llu mode %llu\n",
        (unsigned long long)fault_kinds[1],(unsigned long long)fault_kinds[2],(unsigned long long)fault_kinds[3],
        (unsigned long long)fault_kinds[4],(unsigned long long)fault_kinds[5]);
    return mismatches?1:0;
}

// Sixteen-bit compatibility mode (SR.SC, issue 74): a data address in $FF80-$FFFF reaches the peripherals at
// $FFFF80-$FFFFFF, by MOVEP and by an address register alike; addresses below stay as they are. Interpreter and JIT.
int dsp_sc_peripheral_test() {
    using namespace DSP56300;
    static const u32 program[]={
        0x0020f8,           // ORI #$20,MR: SR.SC
        0x08f485,0x000fff,  // MOVEP #$000FFF,X:$FFFFC5: clears the status bits it names
        0x446000,           // MOVE X0,X:(R0): R0 = $FFB0, processor control 0
        0x456100,           // MOVE X1,X:(R1): R1 = $0010, plain memory
        0x0c0000,           // JMP $0
    };
    int failures=0;
    for(const bool jit:{false,true}) {
        auto d=std::make_unique<core>(kind::general);
        if(jit)JIT::enable(*d,false,false);
        for(u32 i=0;i<std::size(program);++i)d->program[i]=program[i];
        auto &c=d->cpu;
        c.sr=0xc00300;c.r[0]=0xffb0;c.r[1]=0x0010;c.data[0]=0x00abcd;c.data[1]=0x001234;
        if(!jit)for(u32 pc=0;pc<std::size(program);) {
            instruction ins;core::fault why{};
            const bool ok=d->decode(pc,program[pc],false,ins,why);
            std::printf("  %04x %06x %s\n",pc,program[pc],ok?disassemble(ins,pc).c_str():"(undecodable)");
            pc+=ok?ins.words:1;
        }
        bool ok=true;
        for(u32 call=0;call<24 && ok;++call) {
            c.peripheral_status=0xfff;c.processor_control[0]=0;d->x[0x10]=0;
            u64 executed=0;
            if(!d->run(5,executed)) {std::printf("  %s: fault %u at %04x\n",jit?"JIT":"interpreter",u32(c.stopped),c.pc);ok=false;break;}
            if(c.peripheral_status!=0 || c.processor_control[0]!=0x00abcd || d->x[0x10]!=0x001234) {
                std::printf("  %s run %u: status %06x (want 0), control %06x (want 00abcd), x:$10 %06x (want 001234)\n",
                    jit?"JIT":"interpreter",call,c.peripheral_status,c.processor_control[0],d->x[0x10]);
                ok=false;
            }
        }
        if(jit && ok && !d->jit->stats.entries_run) {std::printf("  JIT: no compiled region ran\n");ok=false;}
        std::printf("DSP SC peripheral test (%s): %s\n",jit?"JIT":"interpreter",ok?"ok":"FAILED");
        failures+=!ok;
    }
    return failures?1:0;
}
