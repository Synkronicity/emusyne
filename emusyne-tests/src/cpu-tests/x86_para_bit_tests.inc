// Windows direct bit-string instructions are compared with physical host instructions.
#if defined(EMUSYNE_X64_PARA)
static std::array<u64,2> physical_bit(unsigned kind, unsigned width, u32 value,
                                     u32 index, u8 *memory, bool locked, u64 seed) {
    u64 flags;
#define BIT_HW(regop, memop, lockop) do { \
    if (!memory) { asm volatile("pushfq; pushq %[seed]; popfq; " regop "; pushfq; popq %[flags]; popfq" \
        : "+b"(value), [flags] "=&r"(flags) : "c"(index), [seed] "r"(seed) : "cc", "memory"); } \
    else if (locked) { asm volatile("pushfq; pushq %[seed]; popfq; " lockop "; pushfq; popq %[flags]; popfq" \
        : [flags] "=&r"(flags) : "c"(index), "S"(memory), [seed] "r"(seed) : "cc", "memory"); } \
    else { asm volatile("pushfq; pushq %[seed]; popfq; " memop "; pushfq; popq %[flags]; popfq" \
        : [flags] "=&r"(flags) : "c"(index), "S"(memory), [seed] "r"(seed) : "cc", "memory"); } \
} while (false)
    if (kind==0) {
        if (width==16) { BIT_HW("btw %%cx,%%bx", "btw %%cx,(%%rsi)", "btw %%cx,(%%rsi)"); }
        else { BIT_HW("btl %%ecx,%%ebx", "btl %%ecx,(%%rsi)", "btl %%ecx,(%%rsi)"); }
    } else if (kind==1) {
        if (width==16) { BIT_HW("btsw %%cx,%%bx", "btsw %%cx,(%%rsi)", "lock btsw %%cx,(%%rsi)"); }
        else { BIT_HW("btsl %%ecx,%%ebx", "btsl %%ecx,(%%rsi)", "lock btsl %%ecx,(%%rsi)"); }
    } else if (kind==2) {
        if (width==16) { BIT_HW("btrw %%cx,%%bx", "btrw %%cx,(%%rsi)", "lock btrw %%cx,(%%rsi)"); }
        else { BIT_HW("btrl %%ecx,%%ebx", "btrl %%ecx,(%%rsi)", "lock btrl %%ecx,(%%rsi)"); }
    } else {
        if (width==16) { BIT_HW("btcw %%cx,%%bx", "btcw %%cx,(%%rsi)", "lock btcw %%cx,(%%rsi)"); }
        else { BIT_HW("btcl %%ecx,%%ebx", "btcl %%ecx,(%%rsi)", "lock btcl %%ecx,(%%rsi)"); }
    }
#undef BIT_HW
    return {value, flags & 0xcd5};
}
#endif

static void run_para_bit_contract() {
#if defined(EMUSYNE_X64_PARA)
    x86_test::execution.native=true;setenv("PC_CI_PARA","1",1);
    x86_test::execution.asynchronous=false;x86_test::execution.hot_threshold=0;x86_test::execution.tiered_compilation=false;x86_test::execution.shared_cfg=false;
    constexpr unsigned opcodes[]{0xa3,0xab,0xb3,0xbb};
    constexpr i32 indices[]{-65,-33,-17,-1,0,15,16,31,32,63,95,255};
    const bool force_checked=getenv("PC_BIT_CHECKED")!=nullptr;
    unsigned cases=0;
    for (unsigned kind=0;kind<4;++kind) for (unsigned width : {16u,32u})
    for (unsigned location=0;location<10;++location) for (unsigned source=0;source<9;++source)
    for (unsigned locked=0;locked<(kind && location>=8?2u:1u);++locked) {
        if(force_checked && location<8)continue;
        const bool memory=location>=8, address16=location==9, immediate=source==8;
        // Immediates select one bit within the original word/dword; high bits do
        // not extend the effective address. Register indices are signed strings.
        const u32 base=location==9?0x3fffu:0x3001u;
        std::vector<u8> code;
        if (locked) code.push_back(0xf0);
        if (width==16) code.push_back(0x66);
        if (address16) code.push_back(0x67);
        code.insert(code.end(),{0x0f,static_cast<u8>(immediate?0xba:opcodes[kind]),
            static_cast<u8>(((immediate?kind+4:source)<<3) | (memory?(address16?6:5):0xc0|location))});
        if (memory) for (unsigned n=0;n<(address16?2u:4u);++n) code.push_back(base>>(8*n));
        // A separate immediate fixture per offset makes decoded cells immutable.
        for (i32 index : indices) {
            if (!immediate && index==255) continue;
            auto bytes=code;
            if (immediate) bytes.push_back(static_cast<u8>(index));
            bytes.insert(bytes.end(),{0xeb,0,0xeb,0xfe});
            simd_core_bench<v80686_p3> m;m.prime(bytes.data(),bytes.size());
            m.cpu.set_native_enabled(true);m.cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
            for (unsigned pass=0;pass<(force_checked?4u:2u);++pass) {
                const u32 seed=pass&1?0xcd7u:2u;
                if(force_checked && pass==1) {
                    ++checks;
                    if(!X86::x86_region_test_access<v80686_p3>::para_checked_site(m.cpu,true)) {
                        ++failures;printf("FAIL checked bit promotion\n");goto bit_done;
                    }
                }
                auto &r=m.cpu.regs;u32 *regs[]{&r.EAX,&r.ECX,&r.EDX,&r.EBX,&r.ESP,&r.EBP,&r.ESI,&r.EDI};
                for (unsigned n=0;n<8;++n) *regs[n]=0x8badcafeu+n*0x10203u;
                if (!memory) *regs[location]=0xa55a3cc3;
                if (!immediate) *regs[source]=static_cast<u32>(index);
                std::array<u32,8> expected;for (unsigned n=0;n<8;++n) expected[n]=*regs[n];
                std::array<u8,128> reference;
                for (unsigned n=0;n<reference.size();++n) reference[n]=static_cast<u8>(n*57+13);
                if (memory) std::memcpy(m.mem+base-64,reference.data(),reference.size());
                const u32 bit=immediate?static_cast<u8>(index)&(width-1):*regs[source];
                const auto oracle=physical_bit(kind,width,memory?0:*regs[location],bit,
                                                memory?reference.data()+64:nullptr,locked,seed);
                if (!memory && kind) expected[location]=static_cast<u32>(oracle[0]);
                r.EIP=0x100;r.F.unpack(seed);m.cpu.cycles=0;m.cpu.native_mask_refresh();
                u64 master=0;const i64 deadline=64;
                const auto before=m.cpu.native_debug();
                m.cpu.begin_virtual_block();m.cpu.run_virtual_block(&master,&deadline,64,10000);m.cpu.end_virtual_block();
                const i32 signed_bit=immediate?static_cast<i32>(bit):width==16?static_cast<i16>(bit):static_cast<i32>(bit);
                u32 element=base+(signed_bit>>(width==32?5:4))*(width/8);
                if(address16)element&=0xffff;
                const bool crosspage=(element&4095)>4096-width/8;
                if(force_checked && pass>=2 && !crosspage) {
                    const auto after=m.cpu.native_debug();++checks;
                    if(after.entries_ci!=before.entries_ci || after.para_entries<=before.para_entries) {
                        ++failures;printf("FAIL warmed checked bit still falls to CI kind=%u width=%u src=%u index=%d\n",kind,width,source,index);goto bit_done;
                    }
                }
                bool ok=(r.F.pack()&0xcd5)==oracle[1];
                for (unsigned n=0;n<8;++n) ok &= *regs[n]==expected[n];
                if (memory) ok &= !std::memcmp(m.mem+base-64,reference.data(),reference.size());
                ++checks;
                if (!ok) {++failures;printf("FAIL bit semantics kind=%u width=%u dst=%u src=%u lock=%u index=%d seed=%x flags=%x/%llx\n",
                    kind,width,location,source,locked,index,seed,r.F.pack()&0xcd5,(unsigned long long)oracle[1]);goto bit_done;}
            }
            {const auto d=m.cpu.native_debug();++checks;
             if (!d.para_entries || d.compiles!=d.para_compiles || (!force_checked && (d.entries_ci || d.indexed_ci_resumes))) {++failures;printf("FAIL bit direct coverage kind=%u width=%u dst=%u src=%u lock=%u index=%d\n",
                kind,width,location,source,locked,index);printf("  para=%llu compiles=%llu/%llu CI=%llu indexed=%llu\n",(unsigned long long)d.para_entries,(unsigned long long)d.para_compiles,(unsigned long long)d.compiles,(unsigned long long)d.entries_ci,(unsigned long long)d.indexed_ci_resumes);goto bit_done;}}
            ++cases;
        }
    }
bit_done:
    printf("bit instruction fixtures completed: %u\n",cases);
    x86_test::execution={};unsetenv("PC_CI_PARA");
#else
    ++skipped;
#endif
}