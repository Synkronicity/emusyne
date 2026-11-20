// Architectural quotient bounds, independently computed in 64-bit arithmetic.
// Undefined arithmetic flags are deliberately not part of this contract.
template<variants V>
static void check_divide_bounds() {
    for(bool native:{false,true}) for(unsigned width:{8u,16u}) for(bool memory:{false,true}) {
        x86_test::execution.native = native;setenv("PC_CI_PARA","0",1);
        x86_test::execution.asynchronous = false;x86_test::execution.hot_threshold = 0u;

        simd_core_bench<V> m;std::vector<u8> code{0x45}; // retired INC EBP prefix
        if(width==16)code.push_back(0x66);
        code.push_back(width==8?0xf6:0xf7);code.push_back(memory?0x3d:0xfb);
        if(memory)code.insert(code.end(),{0,0x30,0,0});
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        m.prime(code.data(),code.size());m.cpu.set_native_enabled(native);
        const u8 code_desc[]{0xff,0xff,0,0,0,0xfa,0xcf,0};
        const u8 data_desc[]{0xff,0xff,0,0,0,0xf2,0xcf,0};
        memcpy(m.mem+0x4018,code_desc,8);memcpy(m.mem+0x4020,data_desc,8);
        const u8 gate[]{0,0x60,0x1b,0,0,0x8e,0,0};memcpy(m.mem+0x5000,gate,8);
        m.cpu.regs.GDTR.base=0x4000;m.cpu.regs.GDTR.limit=0x27;
        m.cpu.regs.IDTR.base=0x5000;m.cpu.regs.IDTR.limit=7;
        const auto initial=m.cpu.regs;
        decltype(m.cpu.segd) segments;memcpy(segments,m.cpu.segd,sizeof segments);
        const i64 sbit=1ll<<(width-1),mask=(1ll<<width)-1;
        std::vector<std::pair<i64,i64>> inputs;
        for(i64 divisor:std::initializer_list<i64>{-sbit,-7,-2,-1,1,2,7,sbit-1})
        for(i64 quotient:std::initializer_list<i64>{-sbit-1,-sbit,-sbit+1,-1,0,1,sbit-1,sbit,sbit+1})
        for(i64 delta:{-1ll,0ll,1ll}) {
            const i64 dividend=quotient*divisor+delta;
            if(dividend>=-(1ll<<(2*width-1)) && dividend<(1ll<<(2*width-1)))
                inputs.emplace_back(dividend,divisor);
        }
        // Truncated quotient equal to SBIT must never erase a real overflow.
        for(i64 dividend:std::initializer_list<i64>{-(1ll<<(2*width-1)),(1ll<<(2*width-1))-1,-3*sbit,-sbit,0,sbit,3*sbit})
            for(i64 divisor:{-1ll,0ll,1ll})inputs.emplace_back(dividend,divisor);
        u64 native_entries=0;
        for(auto [dividend,divisor]:inputs) {
            m.cpu.end_virtual_block();m.cpu.regs=initial;memcpy(m.cpu.segd,segments,sizeof segments);
            const u32 ax=0xabcd0000u|(u32(dividend)&0xffffu);
            const u32 dx=0x12340000u|((u64(dividend)>>16)&0xffffu);
            m.cpu.regs.EAX=ax;m.cpu.regs.EDX=dx;m.cpu.regs.EBX=u32(divisor)&mask;
            m.cpu.regs.EBP=7;m.cpu.cycles=0;m.cpu.rf_pending_clear=false;
            memcpy(m.mem+0x3000,&m.cpu.regs.EBX,4);m.cpu.native_mask_refresh();
            u64 master=0;const i64 deadline=64;
            const int reason=X86_FAULT_SETJMP(m.cpu.fault_context());
            if(!reason) {
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);
            } else {
                const u32 cost=m.cpu.finish_fault_step();
                (void)m.cpu.settle_virtual_block_escape(cost,true);
            }
            m.cpu.end_virtual_block();
            const i64 quotient=divisor?dividend/divisor:0,remainder=divisor?dividend%divisor:0;
            const bool fault=!divisor || quotient < -sbit || quotient>=sbit;
            u32 saved_eip=0;memcpy(&saved_eip,m.mem+m.cpu.regs.ESP,4);
            const u32 result_ax=width==8?(ax&0xffff0000u)|((u32(remainder)&255)<<8)|(u32(quotient)&255):
                                                        (ax&0xffff0000u)|(u32(quotient)&0xffff);
            const u32 result_dx=width==8?dx:(dx&0xffff0000u)|(u32(remainder)&0xffff);
            const bool ok=(reason==1)==fault && m.cpu.regs.EBP==8 &&
                m.cpu.regs.EAX==(fault?ax:result_ax) && m.cpu.regs.EDX==(fault?dx:result_dx) &&
                (!fault || (m.cpu.regs.EIP==0x6000 && saved_eip==0x101));
            ++checks;
            if(!ok) {
                ++failures;printf("FAIL IDIV bounds cpu=%u native=%u width=%u memory=%u dividend=%lld divisor=%lld reason=%d/%u eip=%x saved=%x ax=%x dx=%x prefix=%u\n",
                    unsigned(V),native,width,memory,(long long)dividend,(long long)divisor,reason,fault,
                    m.cpu.regs.EIP,saved_eip,m.cpu.regs.EAX,m.cpu.regs.EDX,m.cpu.regs.EBP);
                return;
            }
            native_entries=m.cpu.native_debug().entries_native;
        }
        if(native){++checks;if(!native_entries){++failures;printf("FAIL IDIV bounds MIR coverage\n");}}
    }
}

static void run_divide_bounds_contract() {
    check_divide_bounds<v80686_p2>();check_divide_bounds<v80686_p3>();
    x86_test::execution.native = false;unsetenv("PC_CI_PARA");x86_test::execution.asynchronous = true;
    x86_test::execution.hot_threshold = 256;
}
