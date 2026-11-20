// Shared CI/MIR policy: P6 IMUL defines CF/OF and preserves undefined SZPA.
// This is a permitted x86 result, not a claim that every physical CPU agrees
// on undefined flags. Keep the established pre-P6 CPU-model behavior.
template<variants V>
static void check_imul_flag_policy() {
    constexpr bool preserve=cpu_traits<V>::isa686;
    constexpr u32 values[]{0,1,0xffffffff,0x7fff,0x8000,0x7fffffff,0x80000000};
    for(bool native:{false,true})for(unsigned form=0;form<3;++form)
    for(bool word:{false,true})for(bool memory:{false,true}) {
        x86_test::execution.native = native;setenv("PC_CI_PARA","0",1);
        x86_test::execution.asynchronous = false;x86_test::execution.hot_threshold = 0u;

        simd_core_bench<V> m;std::vector<u8> code;
        if(word)code.push_back(0x66);
        if(!form)code.insert(code.end(),{0x0f,0xaf});else code.push_back(form==1?0x69:0x6b);
        code.push_back(memory?5:0xc3); // EAX destination; [3000] or EBX source
        if(memory)code.insert(code.end(),{0,0x30,0,0});
        if(form)for(unsigned n=0;n<(form==2?1u:word?2u:4u);++n)code.push_back(0xff); // -1
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        m.prime(code.data(),code.size());m.cpu.set_native_enabled(native);
        for(u32 left:values)for(u32 right:values)for(unsigned pattern=0;pattern<16;++pattern) {
            const u32 flags=2|((pattern&1)<<2)|((pattern&2)<<3)|((pattern&4)<<4)|((pattern&8)<<4);
            m.cpu.regs.EAX=left;m.cpu.regs.EBX=right;m.cpu.regs.EIP=0x100;
            m.cpu.regs.F.unpack(flags);m.cpu.cycles=0;memcpy(m.mem+0x3000,&right,4);
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            const i64 a=word?static_cast<i16>(form?right:left):static_cast<i32>(form?right:left);
            const i64 b=form?-1:word?static_cast<i16>(right):static_cast<i32>(right);
            const i64 product=a*b;
            const u32 low=word?static_cast<u16>(product):static_cast<u32>(product);
            const bool overflow=product!=(word?static_cast<i64>(static_cast<i16>(low)):static_cast<i64>(static_cast<i32>(low)));
            u32 expected_flags=flags|(overflow?0x801u:0u);
            if constexpr(!preserve) {
                const u32 high=word?static_cast<u16>(static_cast<u64>(product)>>16):static_cast<u32>(static_cast<u64>(product)>>32);
                const bool parity=(std::popcount(high&255)&1)==0;
                expected_flags=2|(overflow?0x801u:0u)|16|(high?0:64)|(parity?4:0)|((high>>(word?15:31))<<7);
            }
            const u32 expected=word?(left&0xffff0000)|low:low;
            ++checks;
            if(m.cpu.regs.EAX!=expected || (m.cpu.regs.F.pack()&0x8d5)!=(expected_flags&0x8d5)) {
                ++failures;printf("FAIL IMUL policy cpu=%u native=%u form=%u word=%u memory=%u a=%x b=%x flags=%x result=%x/%x flags-out=%x/%x\n",
                    unsigned(V),native,form,word,memory,left,right,flags,m.cpu.regs.EAX,expected,m.cpu.regs.F.pack(),expected_flags);
                return;
            }
        }
        if(native && cpu_traits<V>::native_tier) {++checks;if(!m.cpu.native_debug().compiles) {++failures;printf("FAIL IMUL policy native coverage\n");}}
    }
}

template<variants V>
static void check_mul_flag_policy() {
    constexpr bool preserve=cpu_traits<V>::isa686;
    constexpr u32 values[]{0,1,0xffffffff,0x7f,0x80,0x7fff,0x8000,0x7fffffff,0x80000000};
    for(bool native:{false,true})for(bool sign:{false,true})
    for(unsigned width:{8u,16u,32u})for(bool memory:{false,true}) {
        x86_test::execution.native = native;setenv("PC_CI_PARA","0",1);
        x86_test::execution.asynchronous = false;x86_test::execution.hot_threshold = 0u;

        simd_core_bench<V> m;std::vector<u8> code;
        if(width==16)code.push_back(0x66);
        code.push_back(width==8?0xf6:0xf7);
        code.push_back((sign?5:4)*8+(memory?5:0xc3));
        if(memory)code.insert(code.end(),{0,0x30,0,0});
        code.insert(code.end(),{0xeb,0,0xeb,0xfe});
        m.prime(code.data(),code.size());m.cpu.set_native_enabled(native);
        const u32 mask=width==32?~0u:(1u<<width)-1;
        const auto signed_value=[&](u32 value)->i64 {
            return width==8?static_cast<i8>(value):width==16?static_cast<i16>(value):static_cast<i32>(value);
        };
        for(u32 left:values)for(u32 right:values)for(unsigned pattern=0;pattern<16;++pattern) {
            const u32 flags=2|((pattern&1)<<2)|((pattern&2)<<3)|((pattern&4)<<4)|((pattern&8)<<4);
            constexpr u32 old_dx=0x12345678;
            m.cpu.regs.EAX=left;m.cpu.regs.EDX=old_dx;m.cpu.regs.EBX=right;m.cpu.regs.EIP=0x100;
            m.cpu.regs.F.unpack(flags);m.cpu.cycles=0;memcpy(m.mem+0x3000,&right,4);
            u64 master=0;const i64 deadline=64;
            m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
            const u64 product=sign?static_cast<u64>(signed_value(left)*signed_value(right)):
                                   static_cast<u64>(left&mask)*(right&mask);
            const u32 low=static_cast<u32>(product)&mask,high=static_cast<u32>(product>>width)&mask;
            const bool overflow=sign?static_cast<i64>(product)!=signed_value(low):high!=0;
            u32 expected_flags=flags|(overflow?0x801u:0u);
            if constexpr(!preserve)expected_flags=2|(overflow?0x801u:0u)|16|
                (high?0:64)|((std::popcount(high&255)&1)?0:4)|((high>>(width-1))<<7);
            const u32 expected_ax=width==8?(left&0xffff0000)|static_cast<u16>(product):
                                  width==16?(left&0xffff0000)|low:low;
            const u32 expected_dx=width==8?old_dx:width==16?(old_dx&0xffff0000)|high:high;
            ++checks;
            if(m.cpu.regs.EAX!=expected_ax || m.cpu.regs.EDX!=expected_dx ||
               (m.cpu.regs.F.pack()&0x8d5)!=(expected_flags&0x8d5)) {
                ++failures;printf("FAIL MUL policy cpu=%u native=%u sign=%u width=%u memory=%u a=%x b=%x flags=%x ax=%x/%x dx=%x/%x flags-out=%x/%x\n",
                    unsigned(V),native,sign,width,memory,left,right,flags,m.cpu.regs.EAX,expected_ax,
                    m.cpu.regs.EDX,expected_dx,m.cpu.regs.F.pack(),expected_flags);
                return;
            }
        }
        if(native && cpu_traits<V>::native_tier) {++checks;if(!m.cpu.native_debug().compiles) {++failures;printf("FAIL MUL policy native coverage\n");}}
    }
}

static void run_imul_flag_policy_contract() {
    check_imul_flag_policy<v80486>();
    check_mul_flag_policy<v80486>();
    check_imul_flag_policy<v80586>();
    check_imul_flag_policy<v80686_p2>();
    check_imul_flag_policy<v80686_p3>();
    check_mul_flag_policy<v80586>();
    check_mul_flag_policy<v80686_p2>();
    check_mul_flag_policy<v80686_p3>();
    x86_test::execution = {};
    unsetenv("PC_CI_PARA");
}
