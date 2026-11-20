// P6 quotient bounds through the real Xbox EL1 aperture and guest #DE delivery.
// Expected results use wide signed arithmetic, independently of either CPU tier.
void prepare_idiv(XBOX::core &b) {
    const u64 descriptors[]{0x00cffa000000ffffull,0x00cff2000000ffffull};
    std::memcpy(b.ram_data()+0x4018,descriptors,sizeof descriptors);
    const u64 gate=0x0000ee00001b6000ull;
    std::memcpy(b.ram_data()+0x5000,&gate,8);
    // Record the fault IP without clobbering the quotient/remainder registers.
    const u8 handler[]{0x8b,0x0c,0x24,0x89,0x0d,0,0,0x31,0,0xeb,0xfe};
    std::memcpy(b.ram_data()+0x6000,handler,sizeof handler);
    for(bool word:{false,true})for(bool memory:{false,true}) {
        std::vector<u8> code{0x45}; // INC EBP must retire before #DE.
        if(word)code.push_back(0x66);
        code.push_back(word?0xf7:0xf6);code.push_back(memory?0x3d:0xfb);
        if(memory)code.insert(code.end(),{0,0,0x30,0});
        code.insert(code.end(),{0xeb,0xfe});
        std::memcpy(b.ram_data()+0x18000+(word*2+memory)*256,code.data(),code.size());
    }
}

struct idiv_context { XBOX::core *board; bool native; u32 checks{},failures{}; };
int idiv_payload(void *ptr) {
    auto &t=*static_cast<idiv_context *>(ptr);auto &b=*t.board;auto &cpu=b.cpu;
    cpu.set_native_enabled(t.native);
    const auto initial=cpu.regs;
    decltype(cpu.segd) segments;std::memcpy(segments,cpu.segd,sizeof segments);
    for(bool word:{false,true})for(bool memory:{false,true}) {
        const u32 width=word?16:8,entry=0x18000+(word*2+memory)*256;
        const i64 sbit=1ll<<(width-1),mask=(1ll<<width)-1;
        std::vector<std::pair<i64,i64>> inputs;
        for(i64 divisor:std::initializer_list<i64>{-sbit,-7,-2,-1,1,2,7,sbit-1})
        for(i64 quotient:std::initializer_list<i64>{-sbit-1,-sbit,-sbit+1,-1,0,1,sbit-1,sbit,sbit+1})
        for(i64 delta:{-1ll,0ll,1ll}) {
            const i64 dividend=quotient*divisor+delta;
            if(dividend>=-(1ll<<(2*width-1)) && dividend<(1ll<<(2*width-1)))
                inputs.emplace_back(dividend,divisor);
        }
        for(i64 dividend:std::initializer_list<i64>{-(1ll<<(2*width-1)),(1ll<<(2*width-1))-1,-3*sbit,-sbit,0,sbit,3*sbit})
            for(i64 divisor:{-1ll,0ll,1ll})inputs.emplace_back(dividend,divisor);
        const auto before=cpu.native_debug();
        for(auto [dividend,divisor]:inputs) {
            cpu.regs=initial;std::memcpy(cpu.segd,segments,sizeof segments);
            const u32 ax=0xabcd0000u|(u32(dividend)&0xffff),dx=0x12340000u|((u64(dividend)>>16)&0xffff);
            cpu.regs.EIP=entry;cpu.regs.EAX=ax;cpu.regs.EDX=dx;cpu.regs.EBX=u32(divisor)&mask;
            cpu.regs.EBP=7;cpu.regs.F.unpack(2);cpu.rf_pending_clear=false;
            std::memcpy(b.ram_data()+0x300000,&cpu.regs.EBX,4);std::memset(b.ram_data()+0x310000,0,4);
            cpu.native_mask_refresh();b.run_cycles(100'000);
            const i64 quotient=divisor?dividend/divisor:0,remainder=divisor?dividend%divisor:0;
            const bool fault=!divisor || quotient < -sbit || quotient>=sbit;
            const u32 result_ax=word?(ax&0xffff0000u)|(u32(quotient)&0xffff):
                (ax&0xffff0000u)|((u32(remainder)&255)<<8)|(u32(quotient)&255);
            const u32 result_dx=word?(dx&0xffff0000u)|(u32(remainder)&0xffff):dx;
            u32 saved{};std::memcpy(&saved,b.ram_data()+0x310000,4);++t.checks;
            if(b.stopped.valid || cpu.regs.EBP!=8 || saved!=(fault?entry+1:0) ||
               cpu.regs.EAX!=(fault?ax:result_ax) || cpu.regs.EDX!=(fault?dx:result_dx)) {
                ++t.failures;
                std::printf("IDIV width=%u memory=%u dividend=%lld divisor=%lld fault=%u ip=%x saved=%x ax=%x dx=%x prefix=%u FAIL\n",
                    width,memory,(long long)dividend,(long long)divisor,fault,cpu.regs.EIP,saved,cpu.regs.EAX,cpu.regs.EDX,cpu.regs.EBP);
                return 1;
            }
        }
        ++t.checks;
        const auto after=cpu.native_debug();
        // Every build counts tier entries: the forms ran in native blocks that never entered or
        // resumed the CI, and none was compiled with a generic C cell. The division census is a
        // profile-build diagnostic (it counts both tiers), checked only where it exists.
        bool native=after.entries_native!=before.entries_native &&
            after.entries_ci==before.entries_ci &&
            after.indexed_ci_resumes==before.indexed_ci_resumes &&
            after.ccall_cells==before.ccall_cells;
#if defined(PC_CI_RUNTIME_PROFILES)
        native=native && after.div[word?3:1]!=before.div[word?3:1];
#endif
        if(t.native && !native) {
            ++t.failures;
            std::printf("IDIV missing native execution width=%u memory=%u native=%llu ci=%llu resumes=%llu ccall=%llu FAIL\n",
                width,memory,(unsigned long long)(after.entries_native-before.entries_native),
                (unsigned long long)(after.entries_ci-before.entries_ci),
                (unsigned long long)(after.indexed_ci_resumes-before.indexed_ci_resumes),
                (unsigned long long)(after.ccall_cells-before.ccall_cells));
            return 1;
        }
    }
    return 0;
}
