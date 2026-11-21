// Guest x87 and SSE exceptions through the real Xbox EL1 aperture: para runs the instructions as
// they are under the guest's own CW and MXCSR, and the host's #MF/#XM is the guest's (#UD where
// CR4.OSXMMEXCPT is clear). Each case unmasks one exception, retires INC EBP, then raises it.
// The expected results are the architecture's, independently of either CPU tier.
namespace fpe {
constexpr u32 code_base=0x1a000, report=0x310000, store_probe=0x310300, data=0x300000;
struct case_t {
    const char *name;
    bool x87, masked;
    u32 cr4, mxcsr;
    std::vector<u8> trigger; // the instruction that raises (or, masked, completes)
    u8 vector;               // 0: no exception
    // Para runs the trigger in a C cell (a 16-bit FLDENV, which para leaves to the CI): the cell's
    // FPU exchange commits para's state, and the CI reports the error para's FDIVP left pending.
    bool cell=false;
};
// x87: FLDCW (ZE unmasked, or every exception masked), FLD1, FLDZ, FDIVP ST(1),ST, INC EBP.
std::vector<u8> x87_prologue(bool masked) {
    return {0xd9,0x2d,u8(masked?2:0),0,0x30,0, 0xd9,0xe8, 0xd9,0xee, 0xde,0xf9, 0x45};
}

// SSE: MOVSS XMM1,[0.0]; MOVSS XMM0,[1.0]; INC EBP (MXCSR is the harness's).
std::vector<u8> sse_prologue() {
    return {0xf3,0x0f,0x10,0x0d,0x08,0,0x30,0, 0xf3,0x0f,0x10,0x05,0x0c,0,0x30,0, 0x45};
}

const std::vector<case_t> &cases() {
    static const std::vector<case_t> list{
        {"x87 waiting FLD1", true, false, 0x600, 0x1f80, {0xd9,0xe8}, 16},
        {"x87 FWAIT", true, false, 0x600, 0x1f80, {0x9b}, 16},
        {"x87 EMMS", true, false, 0x600, 0x1f80, {0x0f,0x77}, 16},
        {"x87 FSTP m32", true, false, 0x600, 0x1f80, {0xd9,0x1d,0,0x03,0x31,0}, 16},
        // MMX instructions and the converts with an MMX register wait as x87 instructions do;
        // CVTPI2PS from memory touches no MMX state and does not (the error stays pending).
        {"x87 PADDB m64", true, false, 0x600, 0x1f80, {0x0f,0xfc,0x05,0x08,0,0x30,0}, 16},
        {"x87 CVTPI2PS reg", true, false, 0x600, 0x1f80, {0x0f,0x2a,0xc1}, 16},
        {"x87 CVTPS2PI", true, false, 0x600, 0x1f80, {0x0f,0x2d,0xc1}, 16},
        {"x87 CVTPI2PS m64", true, false, 0x600, 0x1f80, {0x0f,0x2a,0x05,0x08,0,0x30,0}, 0},
        // The state instructions which wait raise it themselves, at their access's site.
        {"x87 FLDENV", true, false, 0x600, 0x1f80, {0xd9,0x25,0,0x01,0x30,0}, 16},
        {"x87 FRSTOR", true, false, 0x600, 0x1f80, {0xdd,0x25,0,0x01,0x30,0}, 16},
        {"x87 FLDENV m14 (C cell)", true, false, 0x600, 0x1f80, {0x66,0xd9,0x25,0,0x01,0x30,0}, 16, true},
        {"x87 masked", true, true, 0x600, 0x1f80, {0xd9,0xe8}, 0},
        {"SSE DIVSS reg #XM", false, false, 0x600, 0x1d80, {0xf3,0x0f,0x5e,0xc1}, 19},
        {"SSE DIVSS m32 #XM", false, false, 0x600, 0x1d80, {0xf3,0x0f,0x5e,0x05,0x08,0,0x30,0}, 19},
        {"SSE DIVSS #UD (OSXMMEXCPT=0)", false, false, 0x200, 0x1d80, {0xf3,0x0f,0x5e,0xc1}, 6},
        {"SSE masked", false, true, 0x600, 0x1f80, {0xf3,0x0f,0x5e,0xc1}, 0},
    };
    return list;
}

u32 entry(size_t n) { return code_base+u32(n)*256; }

std::vector<u8> code(const case_t &c) {
    std::vector<u8> bytes=c.x87?x87_prologue(c.masked):sse_prologue();
    bytes.insert(bytes.end(),c.trigger.begin(),c.trigger.end());
    bytes.insert(bytes.end(),{0x45,0xeb,0xfe}); // INC EBP must not retire after the exception
    return bytes;
}

u32 trigger_offset(const case_t &c) { return c.x87?13:17; }
}

// The x87/SSE state instructions (FXSAVE/FXRSTOR, LDMXCSR/STMXCSR, FLDENV/FNSTENV, FRSTOR/FNSAVE,
// FNINIT, FNCLEX): each case's memory images are the CI's (the hardware's, with FIP/FDP the
// guest's and the reserved fields as the CI stores them). Para runs them on the resident bank.
namespace fps {
constexpr u32 outputs=0x320000, outputs_end=0x323000, fx_source=0x321000, env_source=0x322400;
struct region { u32 address; std::vector<u8> bytes; };
struct case_t {
    const char *name;
    std::vector<u8> code;
    u8 vector;     // 0: none
    u32 ebp;       // at the end: 7 on entry, one more for each INC EBP retired
    bool exits;    // para hands the cell to the CI (an error pending, a #GP)
    std::vector<region> (*expect)(u32 entry);
    u32 mxcsr{};   // the MXCSR at the end (0: not checked)
};
void put(std::vector<u8> &v,u32 at,u64 value,unsigned bytes) {for(unsigned n=0;n<bytes;++n)v[at+n]=u8(value>>(8*n));}

std::vector<u8> at(std::initializer_list<u8> op,u32 address) { // op [disp32]
    std::vector<u8> v(op);for(unsigned n=0;n<4;++n)v.push_back(u8(address>>(8*n)));return v;
}

std::vector<u8> cat(std::initializer_list<std::vector<u8>> parts) {
    std::vector<u8> v;for(const auto &p:parts)v.insert(v.end(),p.begin(),p.end());
    v.insert(v.end(),{0x45,0xeb,0xfe}); // INC EBP; JMP $
    return v;
}

std::vector<u8> words(std::initializer_list<u32> list) {
    std::vector<u8> v;for(const u32 w:list)for(unsigned n=0;n<4;++n)v.push_back(u8(w>>(8*n)));return v;
}

// FNINIT, then FLD1/FLDZ four times: a full stack, ST(even) +0.0, ST(odd) 1.0, TOP 0.
const std::vector<u8> full_stack{0xdb,0xe3, 0xd9,0xe8,0xd9,0xee,0xd9,0xe8,0xd9,0xee,
                                 0xd9,0xe8,0xd9,0xee,0xd9,0xe8,0xd9,0xee};
void put_full_stack(std::vector<u8> &v,u32 first,unsigned stride) {
    for(unsigned i=1;i<8;i+=2) {put(v,first+stride*i,0x8000000000000000ull,8);put(v,first+stride*i+8,0x3fff,2);}
}

// FXRSTOR's source: TOP 3, ST0 1.0, ST1 +0.0, ST2 +inf, ST3 2.0, ST4-7 empty (any payload),
// pointers, MXCSR with a masked IE flag; the reserved fields hold junk the CI ignores.
std::vector<u8> fx_image() {
    std::vector<u8> v(512,0x55);
    put(v,0,0x027f,2);put(v,2,0x1820,2);v[4]=0x78;v[5]=0x99;put(v,6,0x0123,2);put(v,8,0x00401234,4);
    put(v,12,0x001b,2);put(v,14,0xaaaa,2);put(v,16,0x00500678,4);put(v,20,0x0023,2);put(v,22,0xbbbb,2);
    put(v,24,0x1f81,4);put(v,28,0xffff,4);
    const u64 low[8]{0x8000000000000000ull,0,0x8000000000000000ull,0x8000000000000000ull,
                     0x1111111111111111ull,0x2222222222222222ull,0x3333333333333333ull,0x4444444444444444ull};
    const u16 high[8]{0x3fff,0,0x7fff,0x4000,0x1234,0x1235,0x1236,0x1237};
    for(unsigned i=0;i<8;++i) {put(v,32+16*i,low[i],8);put(v,40+16*i,high[i],2);put(v,42+16*i,0xeeeeeeeeeeeeull,6);}
    for(unsigned i=0;i<8;++i)for(unsigned n=0;n<4;++n)put(v,160+16*i+4*n,0x01010101u*(4*i+n+1),4);
    return v;
}

const std::vector<u8> env_image=words({0x12340b7f,0x56783010,0x9abcffff,0x11223344,0x05ab0008,0x55667788,0xdead0010});
const std::vector<case_t> &cases() {
    static const std::vector<case_t> list{
        {"FXSAVE", cat({full_stack,at({0x0f,0xae,0x15},0x300010),at({0xf3,0x0f,0x10,0x15},0x30000c),
                        at({0x0f,0xae,0x05},0x320000)}), 0, 8, false, [](u32) {
            std::vector<u8> v(512,0);
            put(v,0,0x037f,2);v[4]=0xff;put(v,24,0x9f80,4);put(v,28,0xffbf,4);
            put_full_stack(v,32,16);put(v,160+32,0x3f800000,4); // XMM2: MOVSS 1.0
            for(unsigned n=464;n<512;++n)v[n]=0xcc;              // software's: not written
            return std::vector<region>{{0x320000,v}};
        }, 0x9f80},
        {"FXRSTOR FXSAVE STMXCSR FNSTENV", cat({at({0x0f,0xae,0x0d},fx_source),at({0x0f,0xae,0x05},0x322000),
                        at({0x0f,0xae,0x1d},0x322200),at({0xd9,0x35},0x322300)}), 0, 8, false, [](u32) {
            auto v=fx_image();
            v[5]=0;put(v,14,0,2);put(v,22,0,2);put(v,28,0xffbf,4);
            for(unsigned i=0;i<8;++i)put(v,42+16*i,0,6);
            for(unsigned n=288;n<512;++n)v[n]=n<464?0:0xcc;
            return std::vector<region>{{0x322000,v},{0x322200,words({0x1f81})},
                {0x322300,words({0xffff027f,0xffff1820,0xffffc93f,0x00401234,0x0123001b,0x00500678,0xffff0023})}};
        }, 0x1f81},
        {"LDMXCSR DAZ #GP", cat({at({0x0f,0xae,0x15},0x300014)}), 13, 7, true, [](u32) {
            return std::vector<region>{};
        }, 0x1f80},
        {"FLDENV FNSTENV FNINIT", cat({at({0xd9,0x25},env_source),at({0xd9,0x35},0x322500),{0xdb,0xe3},
                        at({0xd9,0x35},0x322600)}), 0, 8, false, [](u32) {
            return std::vector<region>{
                {0x322500,words({0xffff0b7f,0xffff3010,0xffffffff,0x11223344,0x05ab0008,0x55667788,0xffff0010})},
                {0x322600,words({0xffff037f,0xffff0000,0xffffffff,0,0,0,0xffff0000})}};
        }},
        {"FNSAVE FRSTOR", cat({full_stack,at({0xdd,0x35},0x322800),at({0xd9,0x3d},0x322900),
                        at({0xdd,0x25},0x322800),at({0xd9,0x35},0x322a00)}), 0, 8, false, [](u32) {
            const auto env=words({0xffff037f,0xffff0000,0xffff1111,0,0,0,0xffff0000});
            std::vector<u8> v(env);v.resize(108,0);put_full_stack(v,28,10);
            return std::vector<region>{{0x322800,v},{0x322900,{0x7f,0x03}},{0x322a00,env}};
        }},
        // FDIVP's ZE is pending: FNCLEX clears it and keeps FDIVP's pointers for FNSTENV.
        {"FNCLEX keeps the error's pointers", cat({fpe::x87_prologue(false),{0xdb,0xe2},at({0xd9,0x35},0x322b00)}),
                        0, 9, true, [](u32 entry) {
            return std::vector<region>{
                {0x322b00,words({0xffff037b,0xffff3000,0xffff1fff,entry+10,0x06f9001b,0,0xffff0000})}};
        }},
    };
    return list;
}

u32 entry(size_t n) { return fpe::entry(fpe::cases().size()+n); }

void write_sources(XBOX::core &b) {
    const auto image=fx_image();
    std::memcpy(b.ram_data()+fx_source,image.data(),image.size());
    std::memcpy(b.ram_data()+env_source,env_image.data(),env_image.size());
}
}

void prepare_fpe(XBOX::core &b) {
    const u64 descriptors[]{0x00cffa000000ffffull,0x00cff2000000ffffull};
    std::memcpy(b.ram_data()+0x4018,descriptors,sizeof descriptors);
    for(u32 vector:{6u,13u,16u,19u}) {
        // A DPL3 interrupt gate to a handler that records the faulting EIP (above #GP's error
        // code) and its vector.
        const u32 handler=0x6000+vector*32;
        const u64 gate=(handler&0xffff)|(0x1bull<<16)|(0xee00ull<<32)|(u64(handler>>16)<<48);
        std::memcpy(b.ram_data()+0x5000+vector*8,&gate,8);
        std::vector<u8> code=vector==13?std::vector<u8>{0x8b,0x4c,0x24,0x04}:std::vector<u8>{0x8b,0x0c,0x24};
        code.insert(code.end(),{0x89,0x0d,0,0,0x31,0, 0xc7,0x05,0x04,0,0x31,0,u8(vector),0,0,0, 0xeb,0xfe});
        std::memcpy(b.ram_data()+handler,code.data(),code.size());
    }
    const u16 control[]{0x037b,0x037f}; // ZE unmasked; every exception masked
    std::memcpy(b.ram_data()+fpe::data,control,sizeof control);
    const float operands[]{0.0f,1.0f};
    std::memcpy(b.ram_data()+fpe::data+8,operands,sizeof operands);
    const u32 mxcsr_values[]{0x9f80,0x1fc0}; // FTZ; DAZ, which this CPU's MXCSR_MASK (0xFFBF) lacks
    std::memcpy(b.ram_data()+fpe::data+16,mxcsr_values,sizeof mxcsr_values);
    for(size_t n=0;n<fpe::cases().size();++n) {
        const auto bytes=fpe::code(fpe::cases()[n]);
        std::memcpy(b.ram_data()+fpe::entry(n),bytes.data(),bytes.size());
    }
    for(size_t n=0;n<fps::cases().size();++n) {
        const auto &bytes=fps::cases()[n].code;
        std::memcpy(b.ram_data()+fps::entry(n),bytes.data(),bytes.size());
    }
}

struct fpe_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int fpe_payload(void *ptr) {
    auto &t=*static_cast<fpe_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;
    decltype(cpu.segd) segments;std::memcpy(segments,cpu.segd,sizeof segments);
    for(size_t n=0;n<fpe::cases().size();++n) {
        const auto before=cpu.native_debug();
        const auto &c=fpe::cases()[n];
        const u32 entry=fpe::entry(n), at=entry+fpe::trigger_offset(c);
        cpu.regs=initial;std::memcpy(cpu.segd,segments,sizeof segments);
        cpu.regs.CR0|=0x20; // NE: the CPU reports an x87 error itself, as #MF
        cpu.regs.CR4=c.cr4;
        cpu.regs.EIP=entry;cpu.regs.EBP=7;cpu.regs.F.unpack(2);cpu.rf_pending_clear=false;
        cpu.fpu.init();cpu.mxcsr=c.mxcsr;
        for(auto &x:cpu.xmm)x={};
        std::memset(b.ram_data()+fpe::report,0,8);std::memset(b.ram_data()+fpe::store_probe,0,4);
        cpu.native_mask_refresh();b.run_cycles(100'000);
        u32 saved{},vector{},probe{};
        std::memcpy(&saved,b.ram_data()+fpe::report,4);std::memcpy(&vector,b.ram_data()+fpe::report+4,4);
        std::memcpy(&probe,b.ram_data()+fpe::store_probe,4);
        const u16 sw=cpu.fpu.status();
        const u32 lane0=cpu.xmm[0].lane[0];
        std::printf("FPE %-30s vector=%u ip=%x ebp=%u sw=%04x cw=%04x fip=%x fcs=%x fop=%03x mxcsr=%04x xmm0=%08x probe=%x\n",
            c.name,vector,saved,cpu.regs.EBP,sw,cpu.fpu.cw,cpu.fpu.ins_off,cpu.fpu.ins_sel,cpu.fpu.opcode,
            cpu.mxcsr,lane0,probe);
        ++t.checks;
        const bool raised=c.vector!=0;
        bool good=!b.stopped.valid && vector==c.vector && saved==(raised?at:0) && cpu.regs.EBP==(raised?8u:9u);
        if(c.x87) {
            // FDIVP's ZE: pending (ES) when unmasked, reported at the next waiting instruction;
            // FIP/FCS/FOP name the FDIVP, which neither stored nor popped (TOP 6). Masked, it
            // stored +inf and popped, and the trigger's FLD1 pushed (TOP 6). FSTP stored nothing.
            const unsigned top=(sw>>11)&7;
            if(c.masked)good=good && (sw&0x04) && !(sw&0x80) && top==6;
            else good=good && (sw&0x84)==0x84 && top==6 && cpu.fpu.ins_off==entry+10 &&
                      cpu.fpu.ins_sel==0x1b && cpu.fpu.opcode==0x6f9 && probe==0;
        } else {
            // #XM leaves the destination as it was, its flag in MXCSR; masked, +inf.
            good=good && cpu.mxcsr==(c.mxcsr|4) && lane0==(raised?0x3f800000u:0x7f800000u);
        }
        if(!good) {
            ++t.failures;
            std::printf("FPE %s native=%u FAIL (expected vector=%u ip=%x)\n",c.name,t.native,c.vector,raised?at:0);
        }
        if(!t.native)continue;
        ++t.checks;
        const auto after=cpu.native_debug();
        // The case ran in native blocks with no CI resume, and no C cell but the trigger's own
        // where it is one: the x87/SSE/MMX instructions are the guest's, the exception the
        // hardware's.
        const u64 cells=after.para_helper_cells-before.para_helper_cells;
        if(after.entries_native==before.entries_native || after.indexed_ci_resumes!=before.indexed_ci_resumes ||
           (c.cell?cells==0:cells!=0)) {
            ++t.failures;
            std::printf("FPE %s: native execution native=%llu ci=%llu resumes=%llu para-cells=%llu FAIL\n",c.name,
                (unsigned long long)(after.entries_native-before.entries_native),
                (unsigned long long)(after.entries_ci-before.entries_ci),
                (unsigned long long)(after.indexed_ci_resumes-before.indexed_ci_resumes),
                (unsigned long long)cells);
        }
    }
    for(size_t n=0;n<fps::cases().size();++n) {
        const auto before=cpu.native_debug();
        const auto &c=fps::cases()[n];
        const u32 entry=fps::entry(n);
        cpu.regs=initial;std::memcpy(cpu.segd,segments,sizeof segments);
        cpu.regs.CR0|=0x20;cpu.regs.CR4=0x600;
        cpu.regs.EIP=entry;cpu.regs.EBP=7;cpu.regs.F.unpack(2);cpu.rf_pending_clear=false;
        cpu.fpu.init();cpu.mxcsr=0x1f80;
        for(auto &x:cpu.xmm)x={};
        std::memset(b.ram_data()+fpe::report,0,8);
        std::memset(b.ram_data()+fps::outputs,0xcc,fps::outputs_end-fps::outputs);fps::write_sources(b);
        cpu.native_mask_refresh();b.run_cycles(100'000);
        u32 saved{},vector{};
        std::memcpy(&saved,b.ram_data()+fpe::report,4);std::memcpy(&vector,b.ram_data()+fpe::report+4,4);
        ++t.checks;
        bool good=!b.stopped.valid && vector==c.vector && saved==(c.vector?entry:0) && cpu.regs.EBP==c.ebp &&
                  (!c.mxcsr || cpu.mxcsr==c.mxcsr);
        for(const auto &r:c.expect(entry))
            for(size_t k=0;k<r.bytes.size();++k)
                if(b.ram_data()[r.address+k]!=r.bytes[k]) {
                    good=false;
                    std::printf("FPS %s: byte %08x+%zu is %02x, expected %02x\n",c.name,r.address,k,
                        b.ram_data()[r.address+k],r.bytes[k]);
                    break;
                }
        std::printf("FPS %-34s vector=%u ip=%x ebp=%u mxcsr=%04x%s\n",c.name,vector,saved,cpu.regs.EBP,
            cpu.mxcsr,good?"":" FAIL");
        if(!good)++t.failures;
        if(!t.native)continue;
        ++t.checks;
        // Native blocks ran the case with no C cell; a CI resume only where the case hands its
        // cell to the CI.
        const auto after=cpu.native_debug();
        const u64 cells=after.para_helper_cells-before.para_helper_cells;
        if(after.entries_native==before.entries_native || cells!=0 ||
           (!c.exits && after.indexed_ci_resumes!=before.indexed_ci_resumes)) {
            ++t.failures;
            std::printf("FPS %s: native execution native=%llu resumes=%llu para-cells=%llu FAIL\n",c.name,
                (unsigned long long)(after.entries_native-before.entries_native),
                (unsigned long long)(after.indexed_ci_resumes-before.indexed_ci_resumes),
                (unsigned long long)cells);
        }
    }
    return t.failures?1:0;
}
