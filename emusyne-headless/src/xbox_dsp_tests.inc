// Synthetic programs derived from the manufacturer instruction formats.
// No firmware bytes and no external emulator implementation serve as an oracle.
template<class Check> void dsp_execution_tests(Check check) {
    using DSP=DSP56300::core;
    auto d=std::make_unique<DSP>();auto &c=d->cpu;
    std::array<u32,0x800> image;image.fill(0xff000000);
    image[0]=0xff200000;image[0x7ff]=0xaa123456;
    d->program[0x800]=0x654321;
    const auto reader=[](void *p,u32 offset,u8 *out,u32 size) {
        if(u64(offset)+size>0x2000)return false;
        std::memcpy(out,static_cast<u8 *>(p)+offset,size);return true;
    };
    check(d->bootstrap(image.data(),reader) && c.booted && d->program[0]==0x200000 && d->program[0x7ff]==0x123456 && d->program[0x800]==0x654321,"DSP bootstrap low24 words and bounded program update");
    const u64 revision=d->program_revision;
    check(d->bootstrap(image.data(),reader) && d->program_revision==revision,"identical bootstrap leaves program revision stable");
    check(!d->bootstrap(nullptr,nullptr) && d->program[0]==0x200000 && d->program_revision==revision,"bootstrap read failure preserves program bank");
    d->reset();d->program[0]=0x60f400;d->program[1]=0x123456;
    check(d->execute_one() && c.r[0]==0x123456 && d->decode_cache_stats.misses==1,"DSP decode cache populates a two-word instruction");
    d->write_reset(1);
    check(d->execute_one() && c.r[0]==0x123456 && d->decode_cache_stats.hits==1,"DSP decode cache reuses a validated two-word instruction");
    d->program[1]=0xabcdef;d->write_reset(1);
    check(d->execute_one() && c.r[0]==0xabcdef && d->decode_cache_stats.misses==2 && d->decode_cache_stats.replacements==1,"DSP decode cache observes a directly modified extension word");
    d->program[0]=0x200000;d->write_reset(1);
    check(d->execute_one() && c.pc==1 && d->decode_cache_stats.misses==3 && d->decode_cache_stats.replacements==2,"DSP decode cache observes a directly modified opcode");
    d->reset();d->program.fill(0xffffff);d->x.fill(0x123456);d->y.fill(0xabcdef);
    // JSR, clear pending IRQ bits, MOVE #0,R0, MOVE #3,X0, CLR A,
    // REP X0, MOVE A,X:(R0)+, RTS. LC and SR are checked independently.
    d->program[0]=0x0bf080;d->program[1]=20;
    const u32 routine[]{0x08f485,0xfff,0x60f400,0,0x44f400,3,0x200013,0x06c420,0x565800,0x00000c};
    std::copy(std::begin(routine),std::end(routine),d->program.begin()+20);
    c.peripheral_status=0x800fff;c.sr=0xc00341;c.lc=55;
    bool good=true;for(u32 n=0;n<7;++n)good=good&&d->execute_one();
    check(good && c.pc==28 && c.repeat_left==2 && c.r[0]==1 && c.sp==1,"DSP enters repeated postincrement store");
    d->program[28]=0xffffff; // REP uses its already latched single word
    for(u32 n=0;n<3;++n)good=good&&d->execute_one();
    check(good && c.pc==2 && c.sp==0 && c.lc==55 && !c.repeat_left && c.instructions==10,"DSP call return and REP restore LC");
    check(c.sr==0xc00355 && c.stack[1].ssl==0xc00341,"CLR condition bits and RTS preserves current SR");
    check(c.peripheral_status==0x800000 && d->x[0]==0 && d->x[1]==0 && d->x[2]==0 && d->x[3]==0x123456 && d->y[0]==0xabcdef,"DSP W1C and X-only bounded clearing");
    // ANDI/ORI #xx,EE: ANDI #F3,MR clears the scaling bits, ORI #01,CCR sets carry, ANDI #FE,COM and
    // ORI #10,EOM work on OMR's two bytes; other bits keep their values.
    {
        auto logic=std::make_unique<DSP>();auto &l=logic->cpu;
        const u32 program[]{0x00f3b8,0x0001f9,0x00feba,0x0010fb};
        std::copy(std::begin(program),std::end(program),logic->program.begin());
        l.sr=0xc00f40;l.omr=0x000301;
        bool ok=true;for(u32 n=0;n<4;++n)ok=ok&&logic->execute_one();
        check(ok && l.sr==0xc00341 && l.omr==0x001300,"ANDI/ORI change one control byte of SR or OMR");
    }
    // ILLEGAL executes as a NOP, then its exception runs the two words at VBA+4 as a fast interrupt
    // with PC frozen at the next instruction; an undefined word behaves the same way.
    d->program[2]=0x000005;d->program[4]=0x60f400;d->program[5]=0x000abc;
    check(d->execute_one() && c.pc==3 && c.vector_left==2 && c.vector_pc==4 && c.resume_pc==3 && c.exceptions_taken[1]==1,"ILLEGAL takes the illegal-instruction exception after it completes");
    check(d->execute_one() && !c.vector_left && c.pc==3 && c.r[0]==0xabc && c.stopped==DSP::fault::none,"the exception's fast interrupt returns to the instruction after ILLEGAL");
    c.pc=2;d->program[2]=0x000007;d->program[4]=0;d->program[5]=0;
    check(d->execute_one() && c.vector_pc==4 && c.exceptions_taken[1]==2 && d->execute_one() && d->execute_one() && c.pc==3,"an undefined word takes the illegal-instruction exception");
    // REP with a count of zero is annulled (a console runs its word no times): the word is passed over, LC kept.
    d->reset();d->program[0]=0x06c420;d->program[1]=0x205800;d->program[2]=0; c.lc=17;c.r[0]=5;c.data[0]=0;
    good=d->execute_one();
    check(good && c.pc==2 && c.lc==17 && !c.repeat_left && c.r[0]==5 && c.instructions==1,"REP zero runs its word no times and keeps LC");
    d->reset();d->program[0]=0x06c420;d->program[1]=0; c.lc=17;c.data[0]=3;
    good=d->execute_one();for(u32 n=0;n<3;++n)good=good&&d->execute_one();
    check(good && c.pc==2 && c.lc==17 && c.instructions==4,"REP three runs its word three times and restores prior LC");
    check(d->decode_cache_stats.hits==2 && d->decode_cache_stats.misses==2,"DSP decode cache reuses the latched REP instruction");
    d->reset();d->program[0]=0x06c420;d->program[1]=0; c.lc=17;c.data[0]=0;c.sr|=1u<<13;
    good=d->execute_one();for(u32 n=0;n<65536;++n)good=good&&d->execute_one();
    check(good && c.pc==2 && c.lc==17 && c.instructions==65537,"REP zero in Sixteen-bit Compatibility mode means 65536 and restores prior LC");
    d->reset();d->program[0]=0x5e5800;c.r[0]=0x7ff;c.accumulator[0]=0x00123456000000ull;
    check(d->execute_one() && d->y[0x7ff]==0x123456 && c.r[0]==0x800,"Y postincrement store reaches final valid word");
    c.pc=0;d->x[0]=0x111111;d->y[0]=0x222222;
    check(d->execute_one() && c.r[0]==0x801 && c.stopped==DSP::fault::none && d->x[0]==0x111111 && d->y[0]==0x222222,
          "a GP Y store past Y:7FF changes nothing: no wrap into X or Y:0");
    d->reset();d->program[0]=0x565800;c.accumulator[0]=0x00800000000000ull;
    check(d->execute_one() && d->x[0]==0x7fffff && (c.sr&0x40),"accumulator move positive saturation sets limiting flag");
    d->reset();d->program[0]=0x565800;c.m[0]=7;c.r[0]=7;c.accumulator[0]=0x00123456000000ull;
    check(d->execute_one() && d->x[7]==0x123456 && c.r[0]==0 && c.stopped==DSP::fault::none,"modulo addressing wraps the postincrement register");
    // MOVE X/Y:(Rn+xxx),D and MOVE D,X/Y:(Rn+xxx): the signed seven-bit
    // displacement is scattered, and the access width follows DDDD.
    const auto move_rnxxx=[&](bool ys,bool load,u32 rrr,i32 displacement,u32 dddd) {
        const u32 bits=u32(displacement)&0x7f;
        return 0x020080u|((bits&0x7e)<<10)|(rrr<<8)|((bits&1)<<6)|(ys?0x20u:0u)|(load?0x10u:0u)|(dddd&15);
    };
    good=true;
    for(i32 displacement=-64;displacement<64;++displacement) {
        d->reset();d->program[0]=move_rnxxx(false,true,5,displacement,4);
        c.r[5]=0x100;d->x[(0x100+displacement)&0xfff]=0x123456;
        good=good && d->execute_one() && c.data[0]==0x123456 && c.r[5]==0x100 && c.pc==1;
    }
    check(good,"X register-relative load covers all signed seven-bit displacements");
    d->reset();d->program[0]=move_rnxxx(true,false,2,4,4);
    c.r[2]=0x40;c.data[0]=0xabcdef;
    check(d->execute_one() && d->y[0x44]==0xabcdef && c.r[2]==0x40,"Y register-relative store uses selected data register without updating Rn");
    d->reset();d->program[0]=move_rnxxx(false,true,3,-1,5);
    c.r[3]=0x200;d->x[0x1ff]=0x654321;
    check(d->execute_one() && c.data[1]==0x654321,"register-relative load reaches X1");
    d->reset();c.m[1]=7;c.r[1]=7;d->x[3]=0x654321;d->program[0]=move_rnxxx(false,true,1,4,4);
    check(d->execute_one() && c.data[0]==0x654321 && c.r[1]==7,"register-relative load wraps under modulo addressing");
    // MOVE S,D register-to-register data move.
    d->reset();d->program[0]=0x22ae00;c.r[5]=0x123456;
    check(d->execute_one() && c.accumulator[0]==0x00123456000000ull,"Mover copies an address register to A");
    d->reset();d->program[0]=0x21d000;c.accumulator[0]=0x00123456000000ull;
    check(d->execute_one() && c.r[0]==0x123456,"Mover copies accumulator A to an address register");
    // ALU: ADD/SUB/TFR/CMP with no parallel move.
    d->reset();c.sr=0;d->program[0]=0x200040;c.data[0]=1;
    check(d->execute_one() && c.accumulator[0]==0x01000000 && !(c.sr&0x0f),"ADD X0,A places the fraction and clears C/V/Z/N");
    d->reset();c.sr=0;d->program[0]=0x200040;c.data[0]=1;c.accumulator[0]=(1ull<<55)-1;
    check(d->execute_one() && c.accumulator[0]==0x0080000000ffffffull && (c.sr&0x0f)==0x0a && (c.sr&0x40),"ADD signed overflow sets N/V and sticky limit");
    d->reset();c.sr=0xf;d->program[0]=0x200041;c.data[0]=0x123456;
    check(d->execute_one() && c.accumulator[0]==0x00123456000000ull && c.sr==0xf,"TFR X0,A overwrites without touching flags");
    d->reset();c.sr=0;d->program[0]=0x200045;c.accumulator[0]=0x01000000ull;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull && !(c.sr&0x0f),"CMP leaves the accumulator unchanged and clears C when larger");
    // LUA (Rn+disp),D loads the computed address into an address register.
    d->reset();c.r[5]=0x100;d->program[0]=0x0405b0;
    check(d->execute_one() && c.r[0]==0x10b && c.pc==1,"LUA adds a scattered short displacement into an address register");
    d->reset();c.r[5]=0x100;d->program[0]=0x043d90;
    check(d->execute_one() && c.r[0]==0xf9,"LUA subtracts a negative scattered displacement");
    d->reset();c.r[5]=0x100;d->program[0]=0x0405b8;
    check(d->execute_one() && c.n[0]==0x10b,"LUA targets an offset register");
    // DO/DOR hardware loops: the body runs from the word after the DO through LA.
    d->reset();d->program[0]=0x060380;d->program[1]=2;
    check(d->execute_one() && c.pc==2 && c.lc==3 && (c.sr&0x8000),"DO enters the loop with the counter set");
    check(d->execute_one() && c.pc==2 && c.lc==2,"DO rewinds the body and decrements the counter");
    check(d->execute_one() && c.pc==2 && c.lc==1,"DO keeps looping");
    check(d->execute_one() && c.pc==3 && c.lc==0 && !(c.sr&0x8000),"DO exits after the final iteration");
    d->reset();d->program[0]=0x060290;d->program[1]=2;
    check(d->execute_one() && c.la==2 && c.lc==2,"DOR resolves its target from the PC-relative extension");
    d->reset();c.r[0]=4;d->program[0]=0x06d000;d->program[1]=2;
    check(d->execute_one() && c.lc==4,"DO S takes the loop count from a register operand");
    // Short-immediate ALU (#xx) forms.
    d->reset();c.sr=0;d->program[0]=0x016080;
    check(d->execute_one() && c.accumulator[0]==0x20000000ull,"ADD #$20,A adds the 6-bit immediate");
    d->reset();d->program[0]=0x014182;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"OR #$1,A sets the immediate bit");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x014183;
    check(d->execute_one() && c.accumulator[0]==0,"EOR #$1,A toggles the immediate bit");
    d->reset();c.accumulator[0]=0x00ffffffffffffffull;d->program[0]=0x014186;
    check(d->execute_one() && c.accumulator[0]==0x00ff000001ffffffull,"AND #$1,A preserves A2/A0 and masks A1");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x014184;
    check(d->execute_one() && c.accumulator[0]==0,"SUB #$1,A subtracts the immediate");
    // Long-immediate ALU (#>xxxx) forms.
    d->reset();d->program[0]=0x0140c0;d->program[1]=0x123456;
    check(d->execute_one() && c.accumulator[0]==0x123456000000ull,"ADD #>$123456,A adds the 24-bit immediate");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x0140c4;d->program[1]=0x1;
    check(d->execute_one() && c.accumulator[0]==0,"SUB #>$1,A subtracts the long immediate");
    d->reset();d->program[0]=0x0140c2;d->program[1]=0x1;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"OR #>$1,A sets the long immediate bit");
    d->reset();d->program[0]=0x0140c3;d->program[1]=0x1;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"EOR #>$1,A toggles the long immediate bit");
    // MOVE X/Y:(Rn+xxxx),D and reverse (long displacement).
    d->reset();c.r[5]=0x100;c.accumulator[0]=0x00123456000000ull;d->program[0]=0x0a758e;d->program[1]=0;
    check(d->execute_one() && d->x[0x100]==0x123456,"MOVE A,X:(Rn+xxxx) stores the accumulator low word");
    d->reset();c.r[5]=0x100;d->x[0x100]=0x012345;d->program[0]=0x0a75ce;d->program[1]=0;
    check(d->execute_one() && c.accumulator[0]==0x012345000000ull,"MOVE X:(Rn+xxxx),A loads via the long displacement");
    d->reset();c.r[5]=0x100;d->x[0xff]=0x654321;d->program[0]=0x0a75ce;d->program[1]=0xffffff;
    check(d->execute_one() && c.accumulator[0]==0x654321000000ull,"MOVE X:(Rn+xxxx),A applies a negative displacement");
    // MMMRRR AGU addressing modes.
    d->reset();c.r[0]=0x100;c.n[0]=4;d->x[0x100]=0x012345;d->program[0]=0x45c800;
    check(d->execute_one() && c.data[1]==0x012345 && c.r[0]==0x104,"MOVE (Rn)+Nn reads at Rn and updates by Nn");
    d->reset();c.r[0]=0x100;c.n[0]=4;d->x[0x104]=0x654321;d->program[0]=0x45e800;
    check(d->execute_one() && c.data[1]==0x654321 && c.r[0]==0x100,"MOVE (Rn+Nn) reads at Rn+Nn without updating Rn");
    // MOVE(C) control-register forms.
    d->reset();c.m[0]=0xffff;d->program[0]=0x05f420;d->program[1]=0;
    check(d->execute_one() && c.m[0]==0,"MOVE(C) #>$0,M0 clears the modifier register");
    d->reset();d->program[0]=0x0512a0;
    check(d->execute_one() && c.m[0]==0x12,"MOVE(C) #$xx,M0 loads the short immediate");
    d->reset();d->program[0]=0x05f423;d->program[1]=0x100;
    check(d->execute_one() && c.m[3]==0x100,"MOVE(C) #>$100,M3 loads the long immediate");
    // Conditional branches.
    d->reset();c.sr=0;d->program[0]=0x0d1041;d->program[1]=4;
    check(d->execute_one() && c.pc==4,"Bcc xxxx takes the branch when the condition holds");
    c.pc=0;c.sr=2;
    check(d->execute_one() && c.pc==2,"Bcc xxxx falls through when the condition fails");
    d->reset();c.sr=0;d->program[0]=0x0e1004;
    check(d->execute_one() && c.pc==4,"Jcc jumps to the absolute target when the condition holds");
    c.pc=0;c.sr=2;
    check(d->execute_one() && c.pc==1,"Jcc falls through when the condition fails");
    // Unary, shift, rotate and mixed ALU forms.
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x200036;
    check(d->execute_one() && c.accumulator[0]==0x00ffffffff000000ull,"NEG negates the accumulator");
    d->reset();c.accumulator[0]=0x00ffffffff000000ull;d->program[0]=0x200026;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"ABS takes the magnitude");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x200022;
    check(d->execute_one() && c.accumulator[0]==0x00800000ull,"ASR shifts the accumulator right");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x200032;
    check(d->execute_one() && c.accumulator[0]==0x02000000ull,"ASL shifts the accumulator left");
    d->reset();c.accumulator[0]=0x00010000000000ull;d->program[0]=0x200033;
    check(d->execute_one() && c.accumulator[0]==0x00020000000000ull,"LSL shifts the A1 field left");
    d->reset();c.accumulator[0]=0x00020000000000ull;d->program[0]=0x200023;
    check(d->execute_one() && c.accumulator[0]==0x00010000000000ull,"LSR shifts the A1 field right");
    // Multiple-bit shifts by immediate and by register.
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x0c1d0e;
    check(d->execute_one() && c.accumulator[0]==0x80000000ull,"ASL #$7,A shifts the accumulator left by seven");
    d->reset();c.accumulator[1]=0x0040000000000000ull;d->program[0]=0x0c1d82;
    check(d->execute_one() && c.accumulator[0]==0x0080000000000000ull,"ASL #$1,B,A shifts B into A");
    d->reset();c.accumulator[0]=0x80000000ull;d->program[0]=0x0c1c0e;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"ASR #$7,A shifts the accumulator right by seven");
    d->reset();c.accumulator[0]=0x0002000000000000ull;d->program[0]=0x0c1d0e;
    check(d->execute_one() && c.accumulator[0]==0 && (c.sr&1),"ASL #$7,A carries the bit shifted out");
    d->reset();c.accumulator[0]=0x01000000ull;c.data[0]=7;d->program[0]=0x0c1e48;
    check(d->execute_one() && c.accumulator[0]==0x80000000ull,"ASL x0,A shifts by the x0 count");
    d->reset();c.accumulator[0]=0x80000000ull;c.data[2]=7;d->program[0]=0x0c1e6a;
    check(d->execute_one() && c.accumulator[0]==0x01000000ull,"ASR y0,A shifts by the y0 count");
    d->reset();c.accumulator[0]=0x00010000000000ull;d->program[0]=0x0c1e8e;
    check(d->execute_one() && c.accumulator[0]==0x00800000000000ull,"LSL #$7,A shifts the A1 field left by seven");
    d->reset();c.accumulator[0]=0x00800000000000ull;d->program[0]=0x0c1ece;
    check(d->execute_one() && c.accumulator[0]==0x00010000000000ull,"LSR #$7,A shifts the A1 field right by seven");
    d->reset();c.accumulator[0]=0x00010000000000ull;c.data[0]=7;d->program[0]=0x0c1e18;
    check(d->execute_one() && c.accumulator[0]==0x00800000000000ull,"LSL x0,A shifts by the x0 count");
    d->reset();c.accumulator[0]=0x00800000000000ull;c.data[0]=7;d->program[0]=0x0c1e38;
    check(d->execute_one() && c.accumulator[0]==0x00010000000000ull,"LSR x0,A shifts by the x0 count");
    d->reset();c.accumulator[0]=0x00ff8000000001ull;c.data[0]=0xfffffd;d->program[0]=0x0c1e28;
    check(d->execute_one() && c.accumulator[0]==0x0007fc0000000008ull,"NORMF X0,A shifts left by a negative count");
    d->reset();c.accumulator[0]=0x00123456000000ull;c.data[0]=0x00ffff;d->program[0]=0x200046;
    check(d->execute_one() && c.accumulator[0]==0x00003456000000ull,"AND masks A1 with X0");
    d->reset();c.accumulator[0]=0x00123400000000ull;c.data[0]=0x0000ff;d->program[0]=0x200042;
    check(d->execute_one() && c.accumulator[0]==0x001234ff000000ull,"OR merges X0 into A1");
    d->reset();c.accumulator[0]=0x00123400000000ull;c.data[0]=0x0000ff;d->program[0]=0x200043;
    check(d->execute_one() && c.accumulator[0]==0x001234ff000000ull,"EOR toggles X0 bits in A1");
    d->reset();c.accumulator[0]=0x03000000ull;c.accumulator[1]=0x02000000ull;d->program[0]=0x20001d;
    check(d->execute_one() && c.accumulator[1]==0x03000000ull && !(c.sr&1),"MAX copies A to B when A is larger");
    d->reset();c.accumulator[0]=0x01000000ull;c.accumulator[1]=0x02000000ull;d->program[0]=0x200015;
    check(d->execute_one() && c.accumulator[1]==0x02000000ull && (c.sr&1),"MAXM keeps B when |B| is larger");
    d->reset();c.accumulator[0]=0x01000000ull;d->program[0]=0x200012;
    check(d->execute_one() && c.accumulator[0]==0x02000000ull,"ADDL adds twice A to B");
    // Multiply family.
    d->reset();c.data[0]=0x400000;d->program[0]=0x200080;
    check(d->execute_one() && c.accumulator[0]==0x200000000000ull,"MPY multiplies two fractional operands");
    d->reset();c.data[0]=0x400000;c.accumulator[0]=0x01000000ull;d->program[0]=0x200082;
    check(d->execute_one() && c.accumulator[0]==0x200001000000ull,"MAC accumulates the product");
    d->reset();c.data[0]=0x400000;d->program[0]=0x200081;
    check(d->execute_one() && c.accumulator[0]==0x200000000000ull,"MPYR rounds the product");
    d->reset();c.data[3]=0x400000;d->program[0]=0x0101c0;
    check(d->execute_one() && c.accumulator[0]==0x200000000000ull,"MPY S,#n,D multiplies by a shifted fraction");
    d->reset();c.data[0]=0x400000;d->program[0]=0x0141c0;d->program[1]=0x400000;
    check(d->execute_one() && c.accumulator[0]==0x200000000000ull,"MPYI multiplies by the extension immediate");
    d->reset();c.data[0]=0x400000;d->program[0]=0x012780;
    check(d->execute_one() && c.accumulator[0]==0x200000000000ull,"MPYSU multiplies signed by unsigned");
    d->reset();c.data[0]=0x800000;d->program[0]=0x0127c0;
    check(d->execute_one() && c.accumulator[0]==0x800000000000ull,"MPYUU treats both operands as unsigned");
    // Control instructions.
    d->reset();c.sp=1;c.stack[1]={0x1234,0xabcd};d->program[0]=0x000004;
    check(d->execute_one() && c.pc==0x1234 && c.sr==0xabcd && c.sp==0,"RTI restores PC and SR from the stack");
    d->reset();c.la=0x77;c.lc=9;d->program[0]=0x060380;d->program[1]=3;d->program[2]=0x00008c;
    check(d->execute_one() && c.sp==2 && c.la==3 && c.lc==3 && d->execute_one() && !c.sp && c.la==0x77 && c.lc==9 && !(c.sr&0x8000) && c.pc==3,"ENDDO closes the current loop and restores LA and LC");
    // The non-extended stack: a sixteenth push sets SE (SP reads 010000) and a pull at SP = 0 sets
    // SE and UF (SP reads 111111); the rising SE edge is the stack error exception at VBA+2.
    d->reset();d->program[0]=0x0d0000;
    good=true;for(u32 n=0;n<15;++n)good=good && d->execute_one() && !c.vector_left;
    check(good && c.sp==15,"fifteen calls fill the non-extended stack");
    check(d->execute_one() && c.sp==0x10 && c.vector_left==2 && c.vector_pc==2 && c.exceptions_taken[0]==1 && c.stopped==DSP::fault::none,"stack overflow sets SE and takes the stack error exception");
    d->reset();d->program[0]=0x00000c;
    check(d->execute_one() && c.sp==0x3f && c.vector_pc==2 && c.exceptions_taken[0]==1,"return from an empty stack underflows into the stack error exception");
    d->reset();d->program[0]=0x248000;d->program[1]=0x308000;
    check(d->execute_one() && d->execute_one() && c.data[0]==0x800000 && c.r[0]==0x80,"short immediate fractional versus address register placement");
    d->program[2]=0x60f400;c.pc=2;d->program[3]=0xffffff;
    check(d->execute_one() && c.r[0]==0xffffff,"long immediate uses all 24 bits");
    d->reset();d->program[0]=0x0d1080;d->program[1]=20;d->program[20]=0x00000c;c.sr=0x123456;
    check(d->execute_one() && c.pc==20 && c.sp==1 && c.stack[1].ssh==2 && c.stack[1].ssl==0x123456,"BSR long saves following PC and SR");
    c.sr=0x654321;
    check(d->execute_one() && c.pc==2 && c.sr==0x654321 && !c.sp,"BSR return retains current SR");
    d->reset();c.pc=20;d->program[20]=0x0d1080;d->program[21]=0xffffec;
    check(d->execute_one() && c.pc==0 && c.stack[1].ssh==22,"BSR negative long displacement");
    // All short displacements exercise both scattered fields and sign extension.
    good=true;
    for(i32 displacement=-256;displacement<256;++displacement) {
        d->reset();c.pc=300;const u32 bits=u32(displacement)&511;
        d->program[300]=0x050800|((bits&0x1e0)<<1)|(bits&31);
        good=good && d->execute_one() && c.pc==u32(300+displacement) && c.stack[1].ssh==301;
    }
    check(good,"BSR all signed nine-bit displacements");
    good=true;
    for(u32 n=0;n<8;++n) {
        d->reset();c.pc=20;c.r[n]=0xffffec;d->program[20]=0x0d1880|(n<<8);
        good=good && d->execute_one() && c.pc==0 && c.stack[1].ssh==21;
    }
    check(good,"BSR all address-register displacements");
    d->reset();d->program[0]=0x0d1080;d->program[1]=0xffffff;
    check(d->execute_one() && c.pc==0xffffff,"BSR target wraps at 24 bits");
    d->reset();c.pc=4095;d->program[4095]=0x0d1080;
    check(!d->execute_one() && !c.sp && c.pc==4095 && c.stopped==DSP::fault::program_address,"truncated BSR cannot push stack");
    d->reset();c.sp=15;d->program[0]=0x0d1080;d->program[1]=8;
    check(d->execute_one() && c.sp==0x10 && c.stack[0].ssh==2 && c.resume_pc==8 && c.vector_pc==2,"BSR stack overflow completes the call, then takes the stack error exception");
    // Program-memory moves are used in the EP ROM's reset vector to patch its
    // ILLEGAL/TRAP vector slots before entering the encoder proper.
    d->reset();c.data[0]=0x123456;d->program[0]=0x077084;d->program[1]=4;
    check(d->execute_one() && c.pc==2 && d->program[4]==0x123456,"MOVEM register to absolute P memory");
    d->program[2]=0x07f084;d->program[3]=4;c.data[0]=0;
    check(d->execute_one() && c.pc==4 && c.data[0]==0x123456,"MOVEM absolute P memory to register");
    d->program[4]=0x075984;c.r[1]=6;c.data[0]=0xabcdef;
    check(d->execute_one() && c.r[1]==7 && d->program[6]==0xabcdef,"MOVEM effective address commits AGU update");
    d->reset();d->program[0]=0x077184;d->program[1]=4;
    check(d->execute_one() && c.vector_pc==4 && c.exceptions_taken[1]==1 && d->program[4]==0,"MOVEM with a reserved mode-six address is an illegal instruction");
    d->reset();c.data[0]=0x123456;d->program[0]=0x447000;d->program[1]=0x321;
    check(d->execute_one() && c.pc==2 && d->x[0x321]==0x123456,"MOVE stores a register through absolute extended X addressing");
    d->program[2]=0x44f000;d->program[3]=0x321;c.data[0]=0;
    check(d->execute_one() && c.pc==4 && c.data[0]==0x123456,"MOVE loads a register through absolute extended X addressing");
    d->reset();d->program[0]=0x447100;d->program[1]=0x321;
    check(d->execute_one() && c.vector_pc==4 && c.resume_pc==1 && !d->x[0x321],"MOVE with a reserved mode-six address is an illegal instruction");
    auto ep_control=std::make_unique<DSP>(DSP56300::kind::encoder);
    ep_control->program[0]=0x07f432;ep_control->program[1]=0xffffff;
    ep_control->program[2]=0x07f430;ep_control->program[3]=1;
    ep_control->program[4]=0x07f431;ep_control->program[5]=2;ep_control->cpu.booted=true;
    check(ep_control->execute_one() && ep_control->execute_one() && ep_control->execute_one() &&
          ep_control->cpu.processor_control==std::array<u32,3>{1,2,0xffffff},
          "EP MOVEP immediate initializes X:FFFFB0-B2 controls");
    d->reset();d->program[0]=0x07f432;d->program[1]=0xffffff;
    check(d->execute_one() && c.processor_control[2]==0xffffff,
          "GP exposes the same observed X:FFFFB0-B2 control bank");
    d->program[2]=0x44f000;d->program[3]=0xffffb3;c.pc=2;c.data[0]=0xabcdef;
    check(d->execute_one() && c.data[0]==0,
          "GP reads the reset-zero ESAI status register at X:FFFFB3");
    u32 serial_status=0xabcdef;
    check(ep_control->read_data(false,0xffffb3,serial_status) && serial_status==0 &&
          !ep_control->write_data(false,0xffffb3,1),
          "EP shares read-only reset-zero ESAI status semantics");
    ep_control->program[6]=0x08f48a;ep_control->program[7]=0x654321;ep_control->cpu.pc=6;
    check(ep_control->execute_one() && ep_control->cpu.encoder_control_ca==0x654321,
          "EP retains its observed Xbox-specific X:FFFFCA control word");
    d->reset();d->program[0]=0x08f48a;d->program[1]=1;
    check(!d->execute_one() && c.stopped==DSP::fault::data_address,
          "Xbox-specific X:FFFFCA control does not alias GP");
    // The EP's Y: RAM Y:0-FF and the ROM Y:800-FFF (computed_y_rom), both repeating every 2000h words (a
    // 13-bit decode); the ROM ignores writes; the rest stops. The GP's Y is RAM Y:0-7FF.
    {
        auto e=std::make_unique<DSP>(DSP56300::kind::encoder);
        // The machine loads the ROM computed from ATSC A/52 (computed_y_rom). Its words are pinned here
        // by a hash, so a change to the generator or a platform's maths shows; and spot checks name
        // tables the standard gives exactly.
        {
            auto c=std::make_unique<DSP>(DSP56300::kind::encoder);
            c->load_computed_y_rom();
            u64 hash=14695981039346656037ull;
            for(u32 w:c->y_rom)for(u32 j=0;j<4;++j)hash=(hash^((w>>(j*8))&0xff))*1099511628211ull;
            const auto &r=c->y_rom;
            c->reset();
            const bool kept=c->has_y_rom() && c->y_rom==*DSP56300::computed_y_rom();
            check(hash==0x7ba9155e9a040beaull && r[0x513]==0x8005 && r[0x74c]==1280 && r[0x74d]==1280 &&
                  r[0x7c9]==5 && r[0x74b]==253 && r[0x1b1]==0x7fffff && kept,
                  "the computed Y ROM: the generator's words (CRC-16 table, 640 kbps frame sizes, nfchans, band edges, KBD "
                  "window), kept across resets");
            d->load_computed_y_rom();
            check(!d->has_y_rom() && d->y_rom==std::array<u32,0x800>{},"the GP has no Y ROM");
        }
        e->y_rom[0]=0x111111;e->y_rom[0x713]=0x222222;e->y_rom[0x7c9]=0x123456;e->y[5]=0x333333;
        const auto reads=[&](u32 address,u32 want){u32 v=~0u;return e->read_data(true,address,v) && v==want;};
        check(reads(0x800,0x111111) && reads(0xf13,0x222222) && reads(0xfc9,0x123456) && reads(0x2f13,0x222222) &&
              reads(0xffe800,0x111111) && reads(0x2005,0x333333) && reads(0x5,0x333333),
              "EP Y reads RAM at Y:0-FF and the ROM at Y:800-FFF, every 2000h words");
        u32 v=0;
        check(!e->read_data(true,0x100,v) && !e->read_data(true,0x7ff,v) && !e->read_data(true,0x1000,v) &&
              !e->read_data(true,0x1fff,v) && !e->read_data(true,0xffffc5,v),
              "EP Y between RAM and ROM, above the ROM and the Y peripherals stay stops");
        d->y[0x7e7]=0x555555;u32 g=~0u,h=~0u;
        check(d->read_data(true,0x800,g) && g==0 && d->write_data(true,0xffffe7,0x123456) && d->read_data(true,0xffffe7,h) &&
              h==0 && d->y[0x7e7]==0x555555,
              "the GP's Y past Y:7FF (no ROM there) reads zero and keeps no write");
        check(e->write_data(true,0x800,0xabcdef) && e->write_data(true,0x2f13,0) && e->y_rom[0]==0x111111 &&
              e->y_rom[0x713]==0x222222 && e->write_data(true,0x2005,0x444444) && e->y[5]==0x444444 &&
              !e->write_data(true,0x100,0) && !e->write_data(true,0x1000,0),
              "EP Y ROM ignores writes; the RAM's mirror takes them");
        // DirectSound's AC-3 encoder reads the ROM both ways: move y:(r0+n0),a (P:31E, Y:FC9) and an
        // absolute move y:$f13. The interpreter and the recompiler (checked against it) agree.
        const std::initializer_list<u32> rom_program{
            0x60f400,0x000fc2, // move #$fc2,r0
            0x380700,          // move #7,n0
            0x5ee800,          // move y:(r0+n0),a     the ROM, a run-time address
            0x4cf000,0x002f13, // move y:$2f13,x0      the ROM through its mirror, absolute
            0x4c7000,0x000800, // move x0,y:$800       ignored
            0x4d6800,          // move x1,y:(r0+n0)    ignored
            0x4df000,0x002005, // move y:$2005,x1      the RAM through its mirror
            0x60f400,0x002000, // move #$2000,r0
            0x4d6800,          // move x1,y:(r0+n0)    Y:7 through the mirror
            0x0c000e,          // jmp $e
        };
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>(DSP56300::kind::encoder);
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            k->y_rom=e->y_rom;k->y[5]=0x333333;
            for(u32 at=0;u32 w:rom_program)k->program[at++]=w;
            k->cpu.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            check(ran && k->cpu.pc==0xe && k->cpu.accumulator[0]==0x00123456000000ull && k->cpu.data[0]==0x222222 &&
                  k->cpu.data[1]==0x333333 && k->y[7]==0x333333 && k->y_rom==e->y_rom && k->cpu.stopped==DSP::fault::none &&
                  (!compiled || !k->jit->mismatches),
                  compiled?"the recompiler reads the EP's Y ROM and mirrors as the interpreter":"the interpreter runs the EP's Y ROM reads");
        }
    }
    // The GP's data addresses no memory answers, both ways: Top Gear RPM Tuning's delay line reads
    // Y:FFFFE7 (P:75A), and the effect after it X:5A50 (P:798).
    {
        const std::initializer_list<u32> past_program{
            0x61f400,0xffffe7, // move #$ffffe7,r1
            0x62f400,0x005a50, // move #$5a50,r2
            0x4c6100,          // move x0,y:(r1)       ignored, a run-time address
            0x4d7000,0x000900, // move x1,y:$900       ignored, absolute
            0x445a00,          // move x0,x:(r2)+      ignored
            0x457000,0x001234, // move x1,x:$1234      ignored, absolute
            0x4ce100,          // move y:(r1),x0       zero
            0x4df000,0x001800, // move y:$1800,x1      zero, absolute
            0x56da00,          // move x:(r2)+,a       zero
            0x0c000e,          // jmp $e
        };
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>();
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            k->x.fill(0x3c3c3c);k->y.fill(0x5a5a5a);k->mix.fill(0x969696);
            k->cpu.data[0]=0xabcdef;k->cpu.data[1]=0x123456;k->cpu.accumulator[0]=0x00111111000000ull;
            for(u32 at=0;u32 w:past_program)k->program[at++]=w;
            k->cpu.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            bool kept=true;
            for(const u32 w:k->x)kept=kept && w==0x3c3c3c;
            for(const u32 w:k->y)kept=kept && w==0x5a5a5a;
            for(const u32 w:k->mix)kept=kept && w==0x969696;
            check(ran && k->cpu.pc==0xe && k->cpu.r[1]==0xffffe7 && k->cpu.r[2]==0x5a52 && !k->cpu.data[0] && !k->cpu.data[1] &&
                  !k->cpu.accumulator[0] && kept && k->cpu.stopped==DSP::fault::none && (!compiled || !k->jit->mismatches),
                  compiled?"the recompiler reads zero where no GP memory answers and drops writes there, as the interpreter":
                           "the interpreter reads zero where no GP memory answers and drops writes there");
            if(!compiled)continue;
            // Each access left compiled code for the interpreter once; compiled again, none does.
            const u64 left=k->jit->stats.exits[2];
            k->cpu.pc=0;k->cpu.data[0]=0xabcdef;k->cpu.data[1]=0x123456;k->cpu.accumulator[0]=0x00111111000000ull;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            check(ran && left && k->jit->stats.exits[2]==left && k->cpu.pc==0xe && k->cpu.r[2]==0x5a52 && !k->cpu.data[0] &&
                  !k->cpu.data[1] && !k->cpu.accumulator[0] && !k->jit->mismatches,
                  "an instruction that left compiled code for the interpreter compiles with its slow path after");
        }
        u32 v=~0u;
        check(!d->read_data(false,0xffff90,v) && !d->write_data(false,0xffff90,1),"an unknown GP X peripheral still stops");
        // The GP's Y repeats every 1000h words, at run-time and absolute addresses alike (a console read
        // Y:123's word at Y:1123 and Y:2123: the APU probe).
        const std::initializer_list<u32> repeat_program{
            0x61f400,0x002123, // move #$2123,r1
            0x4ce100,          // move y:(r1),x0       Y:123
            0x4df000,0x00a456, // move y:$a456,x1      Y:456, absolute
            0x4c7000,0x004005, // move x0,y:$4005      Y:5, absolute
            0x62f400,0x00e006, // move #$e006,r2
            0x4d6200,          // move x1,y:(r2)       Y:6
            0x0c000a,          // jmp $a
        };
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>();
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            k->y[0x123]=0x5a0123;k->y[0x456]=0x5a0456;
            for(u32 at=0;u32 w:repeat_program)k->program[at++]=w;
            k->cpu.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            check(ran && k->cpu.pc==0xa && k->cpu.data[0]==0x5a0123 && k->cpu.data[1]==0x5a0456 && k->y[5]==0x5a0123 &&
                  k->y[6]==0x5a0456 && k->cpu.stopped==DSP::fault::none && (!compiled || !k->jit->mismatches),
                  compiled?"the recompiler's GP Y repeats every 1000h words, as the interpreter's":
                           "the interpreter's GP Y repeats every 1000h words");
        }
        // The GP's X repeats every 4000h words below its peripherals, MIXBUF's places included, and
        // X:2000-3FFF answers nothing (a console read X:123's word at X:4123 up to X:FF0123 and zero at
        // X:2123 and X:3123, and its write to X:4555 landed in X:555: the APU probe).
        const std::initializer_list<u32> x_repeat_program{
            0x61f400,0x001123, // move #$1123,r1
            0x4ce100,          // move y:(r1),x0       Y:123, the 12-bit Y repeat
            0x45f000,0x008124, // move x:$8124,x1      X:124, absolute
            0x447000,0x004555, // move x0,x:$4555      X:555, absolute
            0x62f400,0xff0556, // move #$ff0556,r2
            0x456200,          // move x1,x:(r2)       X:556
            0x63f400,0x003123, // move #$3123,r3
            0x46e300,          // move x:(r3),y0       zero
            0x47f000,0x002123, // move x:$2123,y1      zero, absolute
            0x56f000,0x005405, // move x:$5405,a       MIXBUF word 5, absolute
            0x0c0011,          // jmp $11
        };
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>();
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            k->y[0x123]=0x5a0123;k->x[0x124]=0x3c0124;k->mix[5]=0x123456;
            k->cpu.data[2]=0x777777;k->cpu.data[3]=0x777777;
            for(u32 at=0;u32 w:x_repeat_program)k->program[at++]=w;
            k->cpu.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            check(ran && k->cpu.pc==0x11 && k->cpu.data[0]==0x5a0123 && k->cpu.data[1]==0x3c0124 && k->x[0x555]==0x5a0123 &&
                  k->x[0x556]==0x3c0124 && !k->cpu.data[2] && !k->cpu.data[3] && ((k->cpu.accumulator[0]>>24)&0xffffff)==0x123456 &&
                  k->cpu.stopped==DSP::fault::none && (!compiled || !k->jit->mismatches),
                  compiled?"the recompiler's GP X repeats every 4000h words, as the interpreter's":
                           "the interpreter's GP X repeats every 4000h words");
        }
        // Each illegal instruction's address goes with its exception for the report: ILLEGAL, an
        // undefined word, a cache instruction with the cache disabled, and ILLEGAL repeated.
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>();
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            for(u32 at=0x40;u32 w:{0x000005u,0x000007u,0x000003u,0x0602a0u,0x000005u,0x0c0045u})k->program[at++]=w;
            k->program[0]=0x0c0040; // jmp $40; the vector words at P:4-5 are NOPs
            k->cpu.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(16,executed);
            check(ran && k->cpu.pc==0x45 && k->cpu.exceptions_taken[1]==4 && k->cpu.illegal_pc==0x44 &&
                  k->cpu.stopped==DSP::fault::none && (!compiled || !k->jit->mismatches),
                  compiled?"the recompiler gives each illegal instruction's address to its exception, as the interpreter":
                           "the interpreter gives each illegal instruction's address to its exception");
        }
        // A run whose budget ends inside a DO loop leaves the next one to start at the loop's last
        // instruction (LA), the loop live: here DO #8 over two NOPs (the APU probe's T10), entered at
        // LA with LC = 5. Every pass's loop step counts LC down, NOPs or not.
        const std::initializer_list<u32> loop_program{
            0x060880,0x000003, // do #8,$3
            0x000000,          // nop
            0x000000,          // nop          LA
            0x205f00,          // move (r7)+
            0x0c0000,          // jmp $0
        };
        u32 interpreted_r7=0;
        for(const bool compiled:{false,true}) {
            auto k=std::make_unique<DSP>();
            if(compiled)DSP56300::JIT::enable(*k,true,false);
            for(u32 at=0;u32 w:loop_program)k->program[at++]=w;
            auto &s=k->cpu;
            s.stack[1]={0,0};s.stack[2]={2,s.sr}; // the DO's two entries: {LA, LC}, then {the loop's top, SR}
            s.sp=s.sc=2;s.sr|=1u<<15;s.la=3;s.lc=5;s.pc=3;
            s.booted=true;
            u64 executed=0;bool ran=true;
            for(u32 pass=0;pass<4 && ran;++pass)ran=k->run(97,executed);
            if(!compiled)interpreted_r7=s.r[7];
            check(ran && s.stopped==DSP::fault::none && s.r[7]>=19 && (!compiled || (!k->jit->mismatches && s.r[7]==interpreted_r7)),
                  compiled?"the recompiler entered at a live loop's LA counts LC down each pass, as the interpreter":
                           "the interpreter entered at a live loop's LA counts LC down each pass");
        }
    }
    d->reset();d->program[0]=0x0c1ff8;c.data[0]=0x123455;
    c.accumulator[0]=0x00123456000000ull;c.sr=0xf0;
    check(d->execute_one() && c.accumulator[0]==0x00123456000000ull && (c.sr&0xff)==0xf0,
          "CMPU left-aligns a 24-bit source and preserves operands");
    c.pc=0;c.data[0]=0x123456;c.sr=0xf3;
    check(d->execute_one() && (c.sr&0xff)==0xf4,
          "CMPU clears V and reports unsigned equality without changing upper CCR bits");
    c.pc=0;c.data[0]=0x123457;c.sr=0xf2;
    check(d->execute_one() && (c.sr&0xff)==0xf9,
          "CMPU reports unsigned borrow and the 48-bit negative result");
    d->reset();d->program[0]=0x0c1ff2;
    check(d->execute_one() && c.vector_pc==4 && c.exceptions_taken[1]==1,
          "CMPU with a reserved ggg source is an illegal instruction");
    d->reset();d->program[0]=0x60f400;d->program[1]=0xffffff;d->execute_one();
    d->write_reset(1);check(!c.booted && !c.instructions && c.m[0]==0xffffff && d->program[1]==0xffffff,"processor reset restores execution state and preserves SRAM");
    auto ep=std::make_unique<DSP>(DSP56300::kind::encoder);
    std::array<u8,29057> encoder{};
    const auto blob=std::span<const u8>(encoder.data(),29056);
    const auto word=[&](u32 index,u32 value) {
        for(u32 byte=0;byte<3;++byte)encoder[index*4+byte]=u8(value>>(byte*8));
        encoder[index*4+3]=u8(0x80|(index&0x7f));
    };
    const auto address_word=[&](u32 address,u32 value) {
        word(address<200?address:address<0x300?200+address-0x180:583+address-0x300,value);
    };
    for(u32 n=0;n<7264;++n)word(n,0x123400+n);
    ep->program.fill(0x654321);ep->x.fill(0x123456);ep->y.fill(0xabcdef);ep->mix.fill(0x789abc);
    ep->cpu.pc=17;ep->cpu.sr=0x456;ep->cpu.omr=7;
    u32 fetched=0xabcdef;
    check(!ep->read_program(0x1000,fetched) && fetched==0xabcdef,"unloaded EP has no extended program backing");
    check(ep->load_encoder_rom(blob) && ep->encoder_rom && ep->program_revision==1,"EP accepts exact 29056-byte encoder image and invalidates program revision");
    good=true;
    for(u32 n=0;n<7264;++n) {
        const u32 address=n<200?n:n<583?0x180+n-200:0x300+n-583;
        good=good && ep->read_program(address,fetched) && fetched==0x123400+n;
    }
    check(good,"encoder LE32 low24 containers map every word across all three segments through P1d18");
    good=true;
    for(u32 address=200;address<0x180;++address)good=good && ep->read_program(address,fetched) && fetched==0x654321;
    check(good && ep->read_program(0x2ff,fetched) && fetched==0x654321,"encoder load preserves original P RAM gaps");
    check(ep->x.front()==0x123456 && ep->x.back()==0x123456 && ep->y.front()==0xabcdef && ep->y.back()==0xabcdef && ep->mix.front()==0x789abc && ep->mix.back()==0x789abc && ep->cpu.pc==17 && ep->cpu.sr==0x456 && ep->cpu.omr==7,"encoder load leaves data banks and execution state unchanged");
    fetched=0xabcdef;
    check(!ep->read_program(0x1d19,fetched) && !ep->read_program(0x2000,fetched) && !ep->read_program(0xffffff,fetched) && !ep->read_program(0xffffffff,fetched) && fetched==0xabcdef,"encoder program resolver rejects addresses beyond the loaded endpoint without mutation");
    check(ep->read_memory(0xdffc,fetched) && !ep->read_memory(0xe000,fetched) && !ep->write_memory(0xe000,0) && ep->dma_word(0x37ff,fetched,false) && !ep->dma_word(0x3800,fetched,false) && !ep->dma_word(0x3800,fetched,true),"encoder backing does not expand host or DMA P RAM bounds");
    const auto loaded=ep->encoder_rom;
    const auto saved_program=ep->program,saved_x=ep->x;
    const auto saved_y=ep->y;
    const auto saved_mix=ep->mix;
    const u64 loaded_revision=ep->program_revision;
    encoder[0]^=0xff;
    good=true;
    for(u32 size:{0u,24576u,29055u,29057u})good=good && !ep->load_encoder_rom(std::span<const u8>(encoder.data(),size));
    check(good && ep->encoder_rom==loaded && ep->program==saved_program && ep->x==saved_x && ep->y==saved_y && ep->mix==saved_mix && ep->program_revision==loaded_revision && ep->reset_control==0 && ep->cpu.pc==17 && ep->cpu.sr==0x456 && ep->cpu.omr==7 && !ep->cpu.booted,"malformed encoder sizes atomically preserve image banks revision and execution state");
    d->reset();d->program[0]=0x654321;d->x[0]=0x123456;d->y[0]=0xabcdef;
    const u64 gp_revision=d->program_revision;
    check(!d->load_encoder_rom(blob) && !d->encoder_rom && d->program[0]==0x654321 && d->x[0]==0x123456 && d->y[0]==0xabcdef && d->program_revision==gp_revision && !d->read_program(0x1000,fetched),"GP rejects encoder image without changing its program map or banks");
    encoder.fill(0);ep->write_memory(0xa000,0);ep->write_memory(0xdffc,0);
    const u64 reset_revision=ep->program_revision;
    ep->reset();
    check(ep->encoder_rom==loaded && ep->program_revision>reset_revision && ep->program[0]==0x123400 && ep->program[0xfff]==0x123400+583+0xfff-0x300 && ep->read_program(0x1d18,fetched) && fetched==0x123400+7263,"cold reset retains owned immutable image and restores P RAM after host and source mutations");
    check(ep->program[200]==0 && ep->program[0x2ff]==0 && ep->x[0]==0 && ep->y[0]==0 && ep->mix[0]==0 && !ep->reset_control && !ep->cpu.booted,"encoder cold reset clears non-image banks and keeps processor held");
    check(ep->write_reset(3) && ep->cpu.booted && !ep->cpu.bootstrap_pending && ep->cpu.pc==0 && ep->cpu.sr==0x300 && ep->cpu.omr==0,"loaded EP reset release boots P0 with requested SR and OMR");
    ep->cpu.pc=0x1000;ep->cpu.sr=0;ep->cpu.omr=1;
    check(ep->write_reset(3) && ep->cpu.pc==0x1000 && ep->cpu.sr==0 && ep->cpu.omr==1,"repeated reset release does not reboot loaded EP");
    ep->write_memory(0xa000,0x200000);
    check(ep->write_reset(1) && !ep->cpu.booted && ep->program[0]==0x200000 && ep->write_reset(3) && ep->cpu.booted && ep->cpu.pc==0 && ep->cpu.sr==0x300 && !ep->cpu.omr,"processor reset preserves writable P RAM and restores encoder execution profile");
    auto absent=std::make_unique<DSP>(DSP56300::kind::encoder);
    check(absent->write_reset(3) && absent->cpu.bootstrap_pending && !absent->cpu.booted && absent->bootstrap(image.data(),reader) && absent->cpu.booted && !absent->cpu.bootstrap_pending && absent->program[0]==0x200000 && absent->cpu.sr==0xc00300,"EP without optional image retains guest scratch bootstrap");
    ep->write_reset(1);ep->scratch_table=0x1000;
    check(ep->write_reset(3) && ep->cpu.bootstrap_pending && !ep->cpu.booted && ep->bootstrap(image.data(),reader) && ep->program[0]==0x200000 && ep->read_program(0x1d18,fetched) && fetched==0x123400+7263,"a loaded EP bootstraps the program the guest supplies in scratch; the image still backs ROM addresses");
    ep->write_reset(1);ep->scratch_table=0;
    address_word(0,0x0af080);address_word(1,0x1000);
    address_word(0x1000,0x60f400);address_word(0x1001,0xabcdef);
    address_word(0x1002,0x06c420);address_word(0x1003,0x308000);
    address_word(0x1d18,0x200000);
    const u64 replacement_revision=ep->program_revision;
    check(ep->load_encoder_rom(blob) && ep->program_revision>replacement_revision && ep->encoder_rom!=loaded,"valid replacement encoder image invalidates program revision");
    ep->reset();ep->write_reset(3);
    check(ep->execute_one() && ep->cpu.pc==0x1000 && ep->cpu.instructions==1 && !ep->cpu.sp && ep->cpu.sr==0x300,"synthetic encoder first long JMP executes from P0 into extended program");
    check(ep->execute_one() && ep->cpu.pc==0x1002 && ep->cpu.r[0]==0xabcdef,"extended opcode and extension fetch execute beyond Pfff");
    ep->cpu.data[0]=2;ep->cpu.lc=19;
    check(ep->execute_one() && ep->cpu.pc==0x1003 && ep->cpu.repeat_opcode==0x308000 && ep->execute_one() && ep->execute_one() && ep->cpu.pc==0x1004 && ep->cpu.r[0]==0x80 && !ep->cpu.repeat_left && ep->cpu.lc==19,"REP fetch and latched execution work in extended encoder program");
    ep->cpu.pc=0xfff;ep->write_memory(0xdffc,0x60f400);
    check(ep->execute_one() && ep->cpu.pc==0x1001 && ep->cpu.r[0]==0x60f400,"two-word instruction fetch crosses original P RAM endpoint");
    ep->cpu.pc=0xfff;ep->cpu.data[0]=2;ep->write_memory(0xdffc,0x06c420);
    check(ep->execute_one() && ep->cpu.repeat_opcode==0x60f400 && ep->cpu.pc==0x1000,"REP latches next opcode across original P RAM endpoint");
    ep->write_reset(1);ep->write_reset(3);ep->cpu.pc=0x1d18;
    check(ep->execute_one() && ep->cpu.pc==0x1d19 && !ep->execute_one() && ep->cpu.stopped==DSP::fault::program_address && ep->cpu.fault_word==0x1d19,"last loaded encoder opcode executes then fetch faults at first unsupported word");
    address_word(0x1d18,0x0bf080);ep->load_encoder_rom(blob);ep->reset();ep->cpu.pc=0x1d18;
    check(!ep->execute_one() && ep->cpu.stopped==DSP::fault::program_address && ep->cpu.pc==0x1d18 && !ep->cpu.sp,"missing extended instruction operand cannot partially execute a call");
    address_word(0x1d18,0x06c420);ep->load_encoder_rom(blob);ep->reset();ep->cpu.pc=0x1d18;ep->cpu.lc=19;
    check(!ep->execute_one() && ep->cpu.pc==0x1d18 && !ep->cpu.repeat_left && ep->cpu.lc==19,"REP at loaded endpoint rejects missing repeated opcode without loop mutation");
    // Parallel instructions: every operand is read before anything is written. MAC +Y0,X0,A beside
    // X:(R0)+,X0 Y:(R4)+,Y0 multiplies the old X0 and Y0 while loading the new ones.
    d->reset();d->program[0]=0xf098d2;c.data[0]=0x400000;c.data[2]=0x200000;c.r[0]=0x10;c.r[4]=0x20;
    d->x[0x10]=0x123456;d->y[0x20]=0x654321;
    check(d->execute_one() && c.accumulator[0]==0x00100000000000ull && c.data[0]==0x123456 && c.data[2]==0x654321 &&
              c.r[0]==0x11 && c.r[4]==0x21,"XY move loads beside a MAC of the old operands");
    // IFcc runs the operation only under its condition and keeps the CCR; the move field is the condition.
    d->reset();d->program[0]=0x202a41;d->program[1]=0x202a41;c.data[0]=0x400000;c.sr=0xc00304; // Z
    check(d->execute_one() && c.accumulator[0]==0x00400000000000ull && c.sr==0xc00304,"TFR IFEQ transfers and keeps the CCR");
    c.accumulator[0]=0;c.sr=0xc00300;
    check(d->execute_one() && c.accumulator[0]==0 && c.sr==0xc00300,"TFR IFEQ does nothing when not equal");
    // X:R class II stores the accumulator and loads X0 into it; the store reads the old A.
    d->reset();d->program[0]=0x081800;c.accumulator[0]=0x00123456000000ull;c.data[0]=0x876543;c.r[0]=5;
    check(d->execute_one() && d->x[5]==0x123456 && c.accumulator[0]==0xff876543000000ull && c.r[0]==6,"class II move stores A and loads X0");
    // An L: move fills the accumulator's extension from the sign of the X word.
    d->reset();d->program[0]=0x48e000;c.r[0]=7;d->x[7]=0x812345;d->y[7]=0x6789ab;
    check(d->execute_one() && c.accumulator[0]==0xff8123456789abull && c.r[0]==7,"long move loads A and sign-extends");
    // Tcc transfers under its condition and leaves the CCR alone.
    d->reset();d->program[0]=0x02a048;d->program[1]=0x02a048;c.data[0]=0x800000;c.sr=0xc00304;
    check(d->execute_one() && c.accumulator[1]==0xff800000000000ull && c.sr==0xc00304,"TEQ transfers X0 into B");
    c.accumulator[1]=5;c.sr=0xc00300;
    check(d->execute_one() && c.accumulator[1]==5,"TEQ without Z leaves B");
    // The manual forbids a word whose moves and ALU operation write one register twice; the core
    // stops on it rather than picking a winner.
    d->reset();d->program[0]=0xffffff;
    check(!d->execute_one() && c.stopped==DSP::fault::mode && c.fault_word==0xffffff,"double destination is rejected");
    // Known answers worked by hand from the manual's definitions (chapters 3-5 and 13).
    auto k=std::make_unique<DSP>();auto &s=k->cpu;
    const auto run=[&](u32 n){bool ok=true;for(u32 i=0;i<n;++i)ok=ok && k->execute_one();return ok;};
    const auto load=[&](std::initializer_list<u32> words,u32 at=0){for(u32 w:words)k->program[at++]=w;};
    // MOVE [X or Y]:ea,D / S,[X or Y]:ea: 01dd Yddd W1MM MRRR.
    const auto memory_move=[](u32 reg,bool y,bool load,u32 mmm,u32 rn) {
        return 0x404000u|((reg>>3)<<20)|((reg&7)<<16)|(y?0x80000u:0u)|(load?0x8000u:0u)|(mmm<<11)|(rn<<8);
    };
    const u32 store_a=memory_move(14,false,false,3,0); // MOVE A,X:(R0)+
    // RND: convergent rounding sends an exact half to even; two's-complement rounding (RM) up.
    k->reset();load({0x200011,0x200011,0x200011,0x200011,0x200011});
    s.accumulator[0]=0x00123456800000ull;
    check(run(1) && s.accumulator[0]==0x00123456000000ull,"RND rounds an exact half to even");
    s.accumulator[0]=0x00123457800000ull;
    check(run(1) && s.accumulator[0]==0x00123458000000ull,"RND rounds an odd exact half up");
    s.accumulator[0]=0x00123456800001ull;
    check(run(1) && s.accumulator[0]==0x00123457000000ull,"RND rounds above half up");
    s.sr|=0x200000;s.accumulator[0]=0x00123456800000ull;
    check(run(1) && s.accumulator[0]==0x00123457000000ull,"two's-complement RND rounds an exact half up");
    s.sr=(s.sr&~0x200000u)|0x400;s.accumulator[0]=0x00123459000000ull;
    check(run(1) && s.accumulator[0]==0x00123458000000ull,"scale-down RND rounds at bit 24");
    // The shifter/limiter on accumulator reads, and S from the scaled growth test.
    k->reset();load({store_a,store_a,store_a});
    s.sr|=0x400;s.accumulator[0]=0x00400000000000ull;
    check(run(1) && k->x[0]==0x200000 && (s.sr&0x80) && !(s.sr&0x40),"scale-down read shifts right and latches S");
    s.sr=(s.sr&~0xc00u)|0x800;s.accumulator[0]=0x00200000000000ull;
    check(run(1) && k->x[1]==0x400000,"scale-up read shifts left");
    s.accumulator[0]=0x00400000000000ull;
    check(run(1) && k->x[2]==0x7fffff && (s.sr&0x40),"scale-up read limits a value that no longer fits");
    // Hardware loops.
    k->reset();load({0x060380,4,0x000000,0x0602a0,store_a});
    check(run(13) && s.pc==5 && s.r[0]==6 && !s.lc && !(s.sr&0x8000) && !s.sp,"REP at the end of a DO loop completes before the loop test");
    k->reset();load({0x060280,6,0x060380,5,0x000000,store_a,0x000000});
    check(run(17) && s.pc==7 && s.r[0]==6 && !(s.sr&0x8000) && !s.sp,"nested DO loops");
    // A call as a loop's last instruction (restricted; The Thing's effects image ends a DOR #4 with
    // a BSR): the loop steps before the return address is stacked, as on a console, where the four
    // calls see LC 3, 2, 1 and the outer LC, and SP 3, 3, 3 and 1.
    // DO #4 with LA at the BSR's second word; the subroutine stores A through R0 and returns.
    const std::initializer_list<u32> call_at_end{0x060480,3,0x0d1080,3,0x0c0004,store_a,0x00000c};
    k->reset();load(call_at_end);s.lc=0xab12;s.la=0xcd34;
    bool calls_agree=run(1);
    for(u32 pass=1;pass<=4 && calls_agree;++pass) {
        calls_agree=run(1) && s.pc==5 && s.lc==(pass<4?4-pass:0xab12u) && s.la==(pass<4?3u:0xcd34u) && s.sp==(pass<4?3u:1u) &&
                    bool(s.sr&0x8000)==(pass<4) && s.stack[s.sp].ssh==(pass<4?2u:4u);
        calls_agree=calls_agree && run(2) && s.pc==(pass<4?2u:4u);
    }
    check(calls_agree && s.r[0]==4 && !s.sp,"a call at the end of a DO loop steps the loop, then stacks where it goes next");
    {
        auto jd=std::make_unique<DSP>();DSP56300::JIT::enable(*jd,true,false);
        for(u32 at=0;u32 w:call_at_end)jd->program[at++]=w;
        u64 executed=0;bool ran=true;
        for(u32 pass=0;pass<8 && ran;++pass)ran=jd->run(64,executed);
        check(ran && jd->cpu.pc==4 && jd->cpu.r[0]==4 && !(jd->cpu.sr&0x8000) && !jd->cpu.sp && !jd->jit->mismatches,
              "the recompiler agrees on a call at the end of a DO loop");
        // The same with a one-word BSR at LA, with a JSSET whose bit is set, and with a BSR to the word
        // after LA, which does not step the loop a second time (the subroutine is also where the loop
        // ends, so it runs once more and returns to the caller's 8).
        const auto agrees=[&](std::initializer_list<u32> program,u32 calls,u32 caller) {
            auto a=std::make_unique<DSP>(),b=std::make_unique<DSP>();
            DSP56300::JIT::enable(*a,true,false);
            for(auto *d:{a.get(),b.get()}) {
                u32 at=0;
                for(u32 w:program)d->program[at++]=w;
                d->x[0x20]=1;d->cpu.lc=0xab12;d->cpu.la=0xcd34;
                if(caller){d->cpu.sp=d->cpu.sc=1;d->cpu.stack[1]={caller,d->cpu.sr};}
            }
            u64 ignored=0;
            for(u32 pass=0;pass<8;++pass)if(!a->run(64,ignored))return false;
            for(u32 i=0;i<400;++i)if(!b->execute_one())return false;
            for(auto *d:{a.get(),b.get()})if(d->cpu.r[0]!=calls || d->cpu.lc!=0xab12 || d->cpu.la!=0xcd34 || d->cpu.sp || (d->cpu.sr&0x8000))return false;
            return !a->jit->mismatches;
        };
        check(agrees({0x060480,2,0x050803,0x0c0003,0x000000,store_a,0x00000c},4,0),"a one-word BSR at LA");
        check(agrees({0x060480,3,0x0b20a0,5,0x0c0004,store_a,0x00000c},4,0),"a JSSET at LA");
        check(agrees({0x060480,3,0x0d1080,2,store_a,0x00000c,0x000000,0x000000,0x0c0008},5,8),"a BSR at LA to the word after it");
    }
    // A taken jump, branch, bit branch or RTS at LA still counts the loop down (a console, for Jcc, JMP
    // of one and two words, JCLR, Bcc and RTS): LC 5 to 4 at a side target with the loop still stacked,
    // and a JMP to the top at LA ends the loop at LC 1, then runs on outside it.
    k->reset();load({0x060580,3,0x000000,0x0c0006,0x0c0004,0x000000,0x0c0006});
    check(run(3) && s.pc==6 && s.lc==4 && s.la==3 && (s.sr&0x8000) && s.sp==2,"a jump at LA counts the loop down and keeps it");
    k->reset();load({0x060580,3,0x000000,0x0c0002});s.lc=0xab12;s.la=0xcd34;
    check(run(9) && s.pc==2 && s.lc==1 && (s.sr&0x8000),"a jump to the top at LA counts LC down to 1");
    check(run(2) && s.pc==2 && s.lc==0xab12 && s.la==0xcd34 && !(s.sr&0x8000) && !s.sp,"then ends the loop and runs on");
    {
        // DEC A each pass from A = 3; the flow at LA is taken when A reaches 0, or every pass with a side
        // target that loops back while A is not 0. Both tiers, the console's counts.
        const auto jump_agrees=[&](std::initializer_list<u32> program,u32 end_pc,u32 lc,bool looping) {
            auto a=std::make_unique<DSP>(),b=std::make_unique<DSP>();
            DSP56300::JIT::enable(*a,true,false);
            for(auto *d:{a.get(),b.get()}) {
                u32 at=0;
                for(u32 w:program)d->program[at++]=w;
                d->x[0x20]=0;d->cpu.accumulator[0]=3;d->cpu.lc=0xab12;d->cpu.la=0xcd34;
            }
            u64 ignored=0;
            for(u32 pass=0;pass<8;++pass)if(!a->run(64,ignored))return false;
            for(u32 i=0;i<400;++i)if(!b->execute_one())return false;
            for(auto *d:{a.get(),b.get()})
                if(d->cpu.pc!=end_pc || d->cpu.lc!=lc || bool(d->cpu.sr&0x8000)!=looping || d->cpu.sp!=(looping?2u:0u) || d->cpu.accumulator[0])return false;
            return !a->jit->mismatches;
        };
        check(jump_agrees({0x060a80,3,0x00000a,0x0ea005,0x0c0004,0x0c0005},5,7,true),"a Jcc taken at LA");
        check(jump_agrees({0x060380,3,0x00000a,0x0ea005,0x0c0004,0x0c0005},5,0xab12,false),"a Jcc taken at LA on the last pass ends the loop");
        check(jump_agrees({0x060a80,4,0x00000a,0x0af080,6,0x0c0005,0x0e2002,0x0c0007},7,7,true),"a two-word JMP ending at LA");
        check(jump_agrees({0x060a80,4,0x00000a,0x0a2080,6,0x0c0005,0x0e2002,0x0c0007},7,7,true),"a JCLR taken ending at LA");
        check(jump_agrees({0x060a80,4,0x00000a,0x0d104a,3,0x0c0005,0x0c0006},6,7,true),"a Bcc taken ending at LA");
        check(jump_agrees({0x060a80,6,0x00000a,0x0d0006,0x0e2002,0x0c0005,0x00000c},5,7,true),"an RTS at LA");
    }
    k->reset();load({0x000203,4,0x200040,0x200055,0x00021a});s.data[0]=1;s.data[2]=3;
    check(run(10) && s.pc==5 && s.accumulator[0]==0x03000000ull && !(s.sr&0x18000) && !s.sp && !s.lc,"DO FOREVER ends by BRKcc");
    k->reset();load({0x06c400,2,store_a});
    check(run(1) && s.pc==3 && !s.r[0] && !(s.sr&0x8000) && !s.sp,"DO with a zero count skips its body");
    k->reset();load({0x06c400,2,0x000000});s.sr|=0x2000;
    check(run(65537) && s.pc==3 && !s.sp && !(s.sr&0x8000),"a zero DO count in Sixteen-bit Compatibility mode means 65536");
    // AGU modifiers.
    k->reset();load({0x204800});s.m[0]=0;s.n[0]=4;
    good=true;for(u32 expect:{4u,2u,6u,1u,5u,3u,7u,0u}){s.pc=0;good=good && run(1) && s.r[0]==expect;}
    check(good,"reverse-carry addressing steps in bit-reversed order");
    k->reset();load({0x205800});s.m[0]=0x8003;s.r[0]=5;
    good=true;for(u32 expect:{6u,7u,4u,5u}){s.pc=0;good=good && run(1) && s.r[0]==expect;}
    check(good,"multiple wrap-around addressing wraps within the 2^k block");
    k->reset();load({0x204800});s.m[0]=7;s.r[0]=3;s.n[0]=5;
    check(run(1) && !s.r[0],"modulo addressing wraps an offset within the modulus");
    s.pc=0;s.r[0]=3;s.n[0]=16;
    check(run(1) && s.r[0]==19,"modulo addressing moves linearly by a multiple of the block size");
    // Exceptions: TRAP's vector runs as a fast interrupt; a JSR there forms a long interrupt.
    k->reset();s.sr=0xc00400;load({0x000006},0x40);load({0x0d0100,0x000000},8);load({0x000004},0x100);s.pc=0x40;
    check(run(1) && s.vector_left==2 && s.vector_pc==8 && s.resume_pc==0x41 && s.exceptions_taken[3]==1,"TRAP takes its exception after completing");
    check(run(1) && s.pc==0x100 && !s.vector_left && s.sp==1 && s.stack[1].ssh==0x41 && s.stack[1].ssl==0xc00400 && s.sr==0xc00300,"JSR among the vector words forms the long interrupt");
    check(run(1) && s.pc==0x41 && !s.sp && s.sr==0xc00400,"RTI returns from the long interrupt");
    k->reset();load({0x00001a});
    check(run(1) && !s.vector_left && s.pc==1 && !s.exceptions_taken[3],"TRAPcc with a false condition continues");
    // The stack extension: pushes beyond fourteen on-chip entries move the oldest to X:EP.
    k->reset();s.omr=0x100000;s.sz=0x100;s.ep=0x40;load({0x04c4bc,0x0446bc});
    good=true;for(u32 n=0;n<20;++n){s.pc=0;s.data[0]=0x100+n;good=good && run(1);}
    check(good && s.sp==20 && s.sc==14 && s.ep==0x4c && k->x[0x40]==0x100 && k->x[0x42]==0x101 && (s.omr&0x80000) && !s.vector_left,"pushes spill the least recently used entries");
    good=true;for(u32 n=20;n--;){s.pc=1;good=good && run(1) && s.data[2]==0x100+n;}
    check(good && !s.sp && s.ep==0x40 && !s.vector_left,"pulls refill from the extension in order");
    // Bit manipulation and bit branches.
    k->reset();load({0x0a1025,0x0b1025,0x0a1005,0x0bf940});
    check(run(1) && k->x[0x10]==0x20 && !(s.sr&1),"BSET sets the bit and reports it was clear");
    check(run(1) && k->x[0x10]==0x20 && (s.sr&1),"BTST reports a set bit");
    check(run(1) && !k->x[0x10] && (s.sr&1),"BCLR clears the bit and reports it was set");
    check(run(1) && s.sr==0xc00300,"BCHG #0,SR changes only the carry bit");
    k->reset();k->x[0x10]=0x20;load({0x0a10a5,0x20});
    check(run(1) && s.pc==0x20,"JSET jumps when the bit is set");
    k->reset();k->x[0x10]=0x20;load({0x0a1085,0x20});
    check(run(1) && s.pc==2,"JCLR falls through when the bit is set");
    k->reset();k->x[0x10]=0x20;load({0x0c90a5,6},0x30);s.pc=0x30;
    check(run(1) && s.pc==0x36,"BRSET branches relative to its own address");
    k->reset();k->x[0x10]=0x20;load({0x0b10a5,0x20});
    check(run(1) && s.pc==0x20 && s.sp==1 && s.stack[1].ssh==2,"JSSET calls when the bit is set");
    // Division and normalization.
    k->reset();load({0x00feb9,0x0618a0,0x018040});s.sr|=1;s.accumulator[0]=0x00200000000000ull;s.data[0]=0x400000;
    check(run(26) && s.accumulator[0]==0x00ffc00000400000ull && !(s.sr&1),"24 DIV iterations leave the quotient of 0.25/0.5 in A0");
    k->reset();load({0x200003,0x0618a0,0x01d815});s.accumulator[0]=0x00000001000000ull;
    check(run(26) && s.accumulator[0]==0x00400000000000ull && s.r[0]==0xffffea,"TST then REP NORM normalizes and counts the exponent");
    k->reset();load({0x0c1e01,0x0c1e26,0x0c1e02});s.accumulator[0]=0x00200000000000ull<<8;
    check(run(1) && s.accumulator[1]==0x07000000ull,"CLB counts $20:000000:000000 as 7");
    check(run(1) && s.accumulator[0]==0x00400000000000ull,"NORMF B1,A shifts right by CLB's count");
    s.accumulator[1]=0x00f80000000000ull<<8;
    check(run(1) && s.accumulator[0]==0x04000000ull,"CLB counts five leading ones as 4");
    // Bit fields.
    k->reset();load({0x0c1881,0x008018,0x0c1801,0x008020,0x0c1941,0x008028});s.accumulator[0]=0x0012ab34000000ull;
    check(run(1) && s.accumulator[1]==0x34ull,"EXTRACTU right-aligns a zero-extended field");
    check(run(1) && s.accumulator[1]==0x00ffffffffffffabull,"EXTRACT sign-extends the field");
    s.accumulator[1]=0;s.data[0]=0x0000cd;
    check(run(1) && s.accumulator[1]==0x0000cd0000000000ull,"INSERT places the field at its offset");
    k->reset();load({0x0ae0d0});s.r[0]=0x20;s.accumulator[0]=0x00123456800001ull;
    check(run(1) && k->x[0x20]==0x123456 && k->y[0x20]==0x000003,"VSL stores the MSP and the shifted LSP with bit i");
    k->reset();load({0x044050,0x10},0x30);s.pc=0x30;
    check(run(1) && s.r[0]==0x40 && s.pc==0x32,"LRA loads PC plus the displacement");
    // Sixteen-bit Arithmetic mode: 16-bit data right-aligned on the buses and in memory.
    k->reset();s.sr|=0x20000;k->x[0]=0x001234;k->x[1]=0x000100;s.r[1]=1;s.r[2]=2;
    load({memory_move(14,false,true,4,0),memory_move(4,false,true,4,1),0x200040,memory_move(14,false,false,4,2)});
    check(run(1) && s.accumulator[0]==0x00123400000000ull,"SA mode loads a word into A1's upper sixteen bits");
    check(run(1) && s.data[0]==0x010000,"SA mode loads X0's upper sixteen bits");
    check(run(1) && s.accumulator[0]==0x00133400000000ull,"SA mode adds sixteen-bit words");
    check(run(1) && k->x[2]==0x001334,"SA mode stores A right-aligned");
    // Saturation, DMAC, ADC, IFcc.U, WAIT.
    k->reset();s.sr|=0x100000;load({0x200040});s.accumulator[0]=0x00007fffff000000ull;s.data[0]=1;
    check(run(1) && s.accumulator[0]==0x00007fffffffffffull && (s.sr&2) && (s.sr&0x40),"SM saturates an ADD result to 48 bits");
    k->reset();load({0x012480});s.accumulator[0]=0x00000001000000ull;s.data[0]=0x400000;
    check(run(1) && s.accumulator[0]==0x0000200000000001ull,"DMAC shifts the accumulator right 24 before accumulating");
    k->reset();s.sr|=1;load({0x200021});s.data[0]=1;s.data[1]=2;
    check(run(1) && s.accumulator[0]==0x0000000002000002ull && !(s.sr&1),"ADC adds the 48-bit X and the carry");
    k->reset();load({0x203a40});s.sr=0xc00304;s.data[0]=1;
    check(run(1) && s.accumulator[0]==0x01000000ull && !(s.sr&4),"IFcc.U executes and updates the CCR");
    k->reset();load({0x000086});
    check(run(2) && s.halted && s.pc==1 && s.instructions==2,"WAIT idles the core");
}

template<class Check> void dsp_board_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80002800|offset,4);b.write_io(0xcfc,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto write=[&](u32 offset,u32 value){b.write_memory(0xfe800000+offset,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    pci(0x10,0xfe800000);pci(4,2);
    b.write_memory(0x7000,0x8000,4);b.write_memory(0x7008,0xa000,4);
    b.write_memory(0x8000,0xff0c0000,4); // short JMP 0, padded input word
    b.write_memory(0xa000,0xaa123456,4);
    write(0x2040,0x7000);write(0x20d4,1);write(0x3fffc,3);
    check(b.apu.gp.cpu.bootstrap_pending && !b.apu.gp.cpu.booted,"board bootstrap waits for bus mastering");
    pci(4,6);
    auto &d=b.apu.gp;
    check(!b.stopped.valid && d.cpu.booted && !d.cpu.bootstrap_pending && d.program[0]==0x0c0000 && d.program[0x400]==0x123456,"board bootstrap resolves discontiguous scratch pages");
    // An instruction takes 2 clocks at 160 MHz: 12.5 ns of board time, a fraction carried over.
    const u64 short_of=XBOX::core::timing_hz*2/160'000'000, through=short_of+1;
    b.advance_apu(short_of);check(d.cpu.instructions==0,"fractional DSP clock does not execute early");
    b.advance_apu(through);check(d.cpu.instructions==1 && d.cpu.pc==0,"fractional DSP clock carries across calls");
    b.master_cycles=through;write(0x2000,0x0f);
    const u64 frame=through+(XBOX::core::timing_hz*32+47999)/48000;
    b.advance_apu(frame-1);
    check(b.apu.sample_counter==31 && !(d.cpu.peripheral_status&2),"frame interrupt is not delivered at sample31");
    b.advance_apu(frame);
    check(b.apu.sample_counter==32 && (d.cpu.peripheral_status&2),"sample32 latches GP start frame");
    check(d.cpu.instructions==((frame*160'000'000ull)/(XBOX::core::timing_hz*2)),"batched execution preserves total fractional time");
    b.master_cycles=frame;write(0x200c,0);write(0x2000,7);
    b.advance_apu(frame+1000);
    check(!b.apu.sample_counter,"disabled sample clock stays stopped");
    b.master_cycles=frame+1000;write(0x3fffc,1);b.advance_apu(frame+2000);
    check(!d.cpu.instructions && !d.cpu.booted && d.program[0]==0x0c0000,"processor hold stops execution without erasing bootstrap");
    // An invalid second SGE must not partially overwrite program memory.
    b.write_memory(0x7008,0x04000000,4);write(0x3fffc,3);
    check(b.stopped.valid && d.cpu.stopped==DSP56300::core::fault::bootstrap && d.program[0]==0x0c0000 && d.program[0x400]==0x123456,"invalid bootstrap page preserves full program bank");
    b.reset();
}
