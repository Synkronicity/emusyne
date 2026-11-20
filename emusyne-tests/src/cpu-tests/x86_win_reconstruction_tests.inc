// Validate final-code reconstruction locations against a real Windows fault,
// with more simultaneously live values than x86 has allocatable registers.
struct windows_reconstruction_probe {
    MIR_op_t locations[48]{};
    unsigned count{}, position_markers{}, access_markers{}, faults{}, bad{}, values{};
    uintptr_t code{}, fault_pc{};
    size_t fault_offset{};
    void *page{};
    u64 seed{};
    unsigned access{};
};
static windows_reconstruction_probe *windows_reconstruction_active;
static void windows_reconstruction_marker(void *opaque, uint64_t id, size_t offset,
                                           MIR_reg_t, MIR_insn_t insn) {
    auto &p = *static_cast<windows_reconstruction_probe *>(opaque);
    if (id != 7) { ++p.bad; return; }
    if (insn) {
        ++p.position_markers;
        if (insn->nops != 50) { ++p.bad; return; }
        p.count = 48;
        std::copy(insn->ops + 2, insn->ops + 50, p.locations);
    } else {
        ++p.access_markers;
        p.fault_offset = offset;
    }
}

static LONG CALLBACK windows_reconstruction_exception(EXCEPTION_POINTERS *exception) {
    auto *p = windows_reconstruction_active;
    const auto &r = *exception->ExceptionRecord;
    const auto &c = *exception->ContextRecord;
    if (!p || r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2 ||
        reinterpret_cast<void *>(r.ExceptionInformation[1]) != p->page)
        return EXCEPTION_CONTINUE_SEARCH;
    const u64 gpr[]{c.Rax,c.Rcx,c.Rdx,c.Rbx,c.Rsp,c.Rbp,c.Rsi,c.Rdi,
                    c.R8,c.R9,c.R10,c.R11,c.R12,c.R13,c.R14,c.R15};
    ++p->faults;
    p->fault_pc = c.Rip;
    if (c.Rip != p->code + p->fault_offset || r.ExceptionInformation[0] != (p->access ? 1u : 0u)) ++p->bad;
    for (unsigned n = 0; n < p->count; ++n) {
        const auto &op = p->locations[n];
        u64 value = 0;
        bool valid = true;
        if (op.mode == MIR_OP_REG || op.mode == MIR_OP_VAR) {
            const auto reg = op.mode == MIR_OP_REG ? op.u.reg : op.u.var;
            if (reg < 16) value = gpr[reg];
            else if (reg < 32) value = c.FltSave.XmmRegisters[reg - 16].Low;
            else valid = false;
        } else if (op.mode == MIR_OP_VAR_MEM) {
            const auto &m = op.u.var_mem;
            if ((m.base != 4 && m.base != 5) || m.index != MIR_NON_VAR ||
                (m.type != MIR_T_I64 && m.type != MIR_T_U64)) valid = false;
            else std::memcpy(&value, reinterpret_cast<void *>(gpr[m.base] + m.disp), 8);
        } else if (op.mode == MIR_OP_INT) value = op.u.i;
        else if (op.mode == MIR_OP_UINT) value = op.u.u;
        else valid = false;
        ++p->values;
        if (!valid || value != p->seed + n + 1) ++p->bad;
    }
    DWORD previous{};
    if (!VirtualProtect(p->page, 4096, PAGE_READWRITE, &previous)) return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void run_windows_reconstruction_fault_contract() {
    void *page = VirtualAlloc(nullptr, 4096, MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE);
    if (!page) { ++failures; return; }
    *static_cast<u64 *>(page) = 0xC0FFEE;
    void *handler = AddVectoredExceptionHandler(1, windows_reconstruction_exception);
    if (!handler) { ++failures; VirtualFree(page,0,MEM_RELEASE); return; }
    for (unsigned access = 0; access < 3; ++access)
    for (unsigned level = 0; level < 4; ++level) {
        windows_reconstruction_probe p{};
        p.page = page;
        p.access = access;
        MIR_context_t mc = MIR_init();
        MIR_module_t mod = MIR_new_module(mc,"windows_fault_recipe");
        MIR_type_t type = MIR_T_I64;
        MIR_item_t fi = MIR_new_func(mc,"windows_fault_recipe",1,&type,2,
                                    MIR_T_P,"page",MIR_T_I64,"seed");
        auto fn = fi->u.func;
        fn->machine_code_marker = windows_reconstruction_marker;
        fn->machine_code_marker_data = &p;
        MIR_reg_t seed = MIR_reg(mc,"seed",fn), address = MIR_reg(mc,"page",fn);
        MIR_op_t marker[50]{MIR_new_int_op(mc,static_cast<i64>(MIR_USE_CODE_MARKER)),MIR_new_int_op(mc,7)};
        for (unsigned n = 0; n < 48; ++n) {
            char name[16]; std::snprintf(name,sizeof(name),"value%u",n);
            auto value = MIR_new_func_reg(mc,fn,MIR_T_I64,name);
            marker[n+2] = MIR_new_reg_op(mc,value);
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_ADD,marker[n+2],
                MIR_new_reg_op(mc,seed),MIR_new_uint_op(mc,n+1)));
        }
        MIR_append_insn(mc,fi,MIR_new_insn_arr(mc,MIR_USE,50,marker));
        auto loaded = MIR_new_func_reg(mc,fn,MIR_T_I64,"loaded");
        auto memory = MIR_new_mem_op(mc,MIR_T_I64,0,address,0,1);
        memory.u.mem.code_marker = 8;
        if (access) {
            // Immediate stores can require target-generated operand setup between
            // the zero-code recipe and the faulting machine instruction.
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_MOV,memory,
                MIR_new_uint_op(mc,access == 1 ? 0xF1 : 0x123456789ABCDEF0ull)));
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_MOV,MIR_new_reg_op(mc,loaded),
                MIR_new_mem_op(mc,MIR_T_I64,0,address,0,1)));
        } else {
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_MOV,MIR_new_reg_op(mc,loaded),memory));
        }
        MIR_append_insn(mc,fi,MIR_new_ret_insn(mc,1,MIR_new_reg_op(mc,loaded)));
        MIR_finish_func(mc); MIR_finish_module(mc); MIR_load_module(mc,mod); MIR_gen_init(mc);
        MIR_gen_set_optimize_level(mc,level); MIR_link(mc,MIR_set_gen_interface,nullptr);
        auto code = reinterpret_cast<u64 (*)(void *,u64)>(MIR_gen(mc,fi));
        p.code = reinterpret_cast<uintptr_t>(fi->u.func->machine_code);
        windows_reconstruction_active = &p;
        for (u64 seed_value : {0ull, 0x1020304050607080ull, 0xFFFFFFFFFFFFFFE0ull}) {
            p.seed = seed_value;
            DWORD previous{};
            const bool protected_page = VirtualProtect(page,4096,PAGE_NOACCESS,&previous);
            const u64 result = protected_page ? code(page,seed_value) : 0;
            const u64 expected = access == 0 ? 0xC0FFEE : access == 1 ? 0xF1 : 0x123456789ABCDEF0ull;
            ++checks;
            if (!protected_page || result != expected) ++failures;
        }
        windows_reconstruction_active = nullptr;
        checks += p.values + 1;
        if (p.position_markers != 1 || p.access_markers != 1 || p.faults != 3 || p.values != 144 || p.bad) {
            std::printf("FAIL Windows fault recipe access=%u level=%u position=%u access=%u faults=%u values=%u bad=%u pc=%llx expected=%llx\n",
                access,level,p.position_markers,p.access_markers,p.faults,p.values,p.bad,
                (unsigned long long)p.fault_pc,(unsigned long long)(p.code+p.fault_offset));
            ++failures;
        }
        MIR_gen_finish(mc); MIR_finish(mc);
    }
    RemoveVectoredExceptionHandler(handler);
    VirtualFree(page,0,MEM_RELEASE);
}


// Keep both source carriers live after each operation so the result cannot
// silently rely on allocation to the first source's XMM register.
static void run_windows_mmx_carrier_contract() {
    constexpr MIR_insn_code_t operations[] = {MIR_MMX_PACKSSDW, MIR_MMX_PACKSSWB,
        MIR_MMX_PACKUSWB, MIR_MMX_PUNPCKHBW, MIR_MMX_PUNPCKHWD, MIR_MMX_PUNPCKHDQ};
    for (unsigned op = 0; op < 6; ++op) for (unsigned level = 0; level < 4; ++level) {
        MIR_context_t mc = MIR_init();
        MIR_module_t mod = MIR_new_module(mc,"mmx_carriers");
        MIR_item_t fi = MIR_new_func(mc,"mmx_carriers",0,nullptr,3,
            MIR_T_P,"out",MIR_T_I64,"a",MIR_T_I64,"b");
        const auto fn = fi->u.func;
        const auto out = MIR_reg(mc,"out",fn);
        const auto a = MIR_new_func_reg(mc,fn,MIR_T_D,"va");
        const auto b = MIR_new_func_reg(mc,fn,MIR_T_D,"vb");
        const auto result = MIR_new_func_reg(mc,fn,MIR_T_D,"result");
        const auto r = [&](MIR_reg_t v) { return MIR_new_reg_op(mc,v); };
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_I2DB,r(a),r(MIR_reg(mc,"a",fn))));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_I2DB,r(b),r(MIR_reg(mc,"b",fn))));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,operations[op],r(result),r(a),r(b)));
        MIR_reg_t values[]{result,a,b};
        for (unsigned n = 0; n < 3; ++n)
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_DMOV,
                MIR_new_mem_op(mc,MIR_T_D,n*8,out,0,1),r(values[n])));
        MIR_append_insn(mc,fi,MIR_new_ret_insn(mc,0));
        MIR_finish_func(mc); MIR_finish_module(mc); MIR_load_module(mc,mod); MIR_gen_init(mc);
        MIR_gen_set_optimize_level(mc,level); MIR_link(mc,MIR_set_gen_interface,nullptr);
        const auto run = reinterpret_cast<void (*)(u64 *,u64,u64)>(MIR_gen(mc,fi));
        u64 seed = 0x9234abcd1789ef56ull;
        for (unsigned sample = 0; sample < 128; ++sample) {
            auto random = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
            const u64 x = sample == 0 ? 0x800000007fffffffull : random();
            const u64 y = sample == 0 ? 0x00008000ffff7fffull : random();
            u64 expected = 0;
            if (op < 3) {
                const unsigned bits = op == 0 ? 32 : 16, narrow = bits/2, lanes = 64/bits;
                const u64 mask = (u64{1} << narrow)-1;
                for (unsigned source = 0; source < 2; ++source)
                    for (unsigned lane = 0; lane < lanes; ++lane) {
                        const u64 raw = (source ? y : x) >> (lane*bits);
                        const i64 signed_value = bits == 32 ? static_cast<i32>(raw) : static_cast<i16>(raw);
                        const i64 lo = op == 2 ? 0 : -(i64{1} << (narrow-1));
                        const i64 hi = op == 2 ? 255 : (i64{1} << (narrow-1))-1;
                        expected |= (static_cast<u64>(std::clamp(signed_value,lo,hi)) & mask)
                            << ((source*lanes+lane)*narrow);
                    }
            } else {
                const unsigned bits = 8u << (op-3), lanes = 32/bits;
                const u64 mask = (u64{1} << bits)-1;
                for (unsigned lane = 0; lane < lanes; ++lane) {
                    expected |= ((x >> (32+lane*bits)) & mask) << (2*lane*bits);
                    expected |= ((y >> (32+lane*bits)) & mask) << ((2*lane+1)*bits);
                }
            }
            u64 actual[3]{}; run(actual,x,y);
            checks += 3;
            if (actual[0] != expected || actual[1] != x || actual[2] != y) {
                if (sample < 3) std::printf("FAIL MMX carriers op=%u level=%u sample=%u result=%llx/%llx a=%llx/%llx b=%llx/%llx\n",
                    op,level,sample,(unsigned long long)actual[0],(unsigned long long)expected,
                    (unsigned long long)actual[1],(unsigned long long)x,
                    (unsigned long long)actual[2],(unsigned long long)y);
                ++failures;
            }
        }
        MIR_gen_finish(mc); MIR_finish(mc);
    }
}


static void run_windows_mmx_shift_count_contract() {
    constexpr MIR_insn_code_t operations[]{MIR_MMX_PSRLW,MIR_MMX_PSRAW,MIR_MMX_PSLLW,
        MIR_MMX_PSRLD,MIR_MMX_PSRAD,MIR_MMX_PSLLD,MIR_MMX_PSRLQ,MIR_MMX_PSLLQ};
    constexpr u64 counts[]{0,1,15,16,17,31,32,33,63,64,65,127,255,256,1ull<<32,~0ull};
    for (unsigned op=0;op<8;++op) for (unsigned level=0;level<4;++level)
    for (unsigned pressure : {0u,24u}) {
        MIR_context_t mc=MIR_init();
        MIR_module_t mod=MIR_new_module(mc,"mmx_shift_counts");
        MIR_item_t fi=MIR_new_func(mc,"mmx_shift_counts",0,nullptr,3,
            MIR_T_P,"out",MIR_T_I64,"value",MIR_T_I64,"count");
        const auto fn=fi->u.func;
        const auto out=MIR_reg(mc,"out",fn), value=MIR_reg(mc,"value",fn), count=MIR_reg(mc,"count",fn);
        const auto a=MIR_new_func_reg(mc,fn,MIR_T_D,"a"), result=MIR_new_func_reg(mc,fn,MIR_T_D,"result");
        const auto r=[&](MIR_reg_t v) {return MIR_new_reg_op(mc,v);};
        MIR_reg_t live[24]{};
        for (unsigned n=0;n<pressure;++n) {
            char name[32]; std::snprintf(name,sizeof(name),"live%u",n);
            live[n]=MIR_new_func_reg(mc,fn,MIR_T_D,name);
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_DMOV,r(live[n]),MIR_new_mem_op(mc,MIR_T_D,(n+3)*8,out,0,1)));
        }
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_I2DB,r(a),r(value)));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,operations[op],r(result),r(a),r(count)));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_DMOV,MIR_new_mem_op(mc,MIR_T_D,0,out,0,1),r(result)));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_DMOV,MIR_new_mem_op(mc,MIR_T_D,8,out,0,1),r(a)));
        MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_MOV,MIR_new_mem_op(mc,MIR_T_I64,16,out,0,1),r(count)));
        for (unsigned n=0;n<pressure;++n)
            MIR_append_insn(mc,fi,MIR_new_insn(mc,MIR_DMOV,MIR_new_mem_op(mc,MIR_T_D,(n+27)*8,out,0,1),r(live[n])));
        MIR_append_insn(mc,fi,MIR_new_ret_insn(mc,0));
        MIR_finish_func(mc); MIR_finish_module(mc); MIR_load_module(mc,mod); MIR_gen_init(mc);
        MIR_gen_set_optimize_level(mc,level); MIR_link(mc,MIR_set_gen_interface,nullptr);
        const auto run=reinterpret_cast<void (*)(u64 *,u64,u64)>(MIR_gen(mc,fi));
        u64 seed=0x8937abcd1234ef56ull;
        for (unsigned sample=0;sample<32;++sample) for (u64 count_value : counts) {
            seed^=seed<<13; seed^=seed>>7; seed^=seed<<17;
            const u64 x=sample==0 ? 0x8001ffff7fff0001ull : seed;
            const unsigned bits=op<3?16:op<6?32:64;
            const bool arithmetic=op==1 || op==4, left=op==2 || op==5 || op==7;
            const u64 mask=bits==64?~0ull:(1ull<<bits)-1;
            const u32 shift=static_cast<u32>(count_value);
            u64 expected=0;
            for(unsigned lane=0;lane<64/bits;++lane) {
                const u64 raw=(x>>(lane*bits))&mask;
                u64 shifted=0;
                if(arithmetic) {
                    const i64 signed_value=bits==16?static_cast<i16>(raw):static_cast<i32>(raw);
                    shifted=static_cast<u64>(signed_value >> std::min(shift,bits-1));
                } else if(shift<bits) shifted=left?raw<<shift:raw>>shift;
                expected|=(shifted&mask)<<(lane*bits);
            }
            u64 actual[51]{};
            for(unsigned n=0;n<pressure;++n) actual[n+3]=seed^(0x9abcdef012345678ull+n);
            run(actual,x,count_value);
            checks+=3+pressure;
            bool bad=actual[0]!=expected || actual[1]!=x || actual[2]!=count_value;
            for(unsigned n=0;n<pressure;++n) bad|=actual[n+27]!=actual[n+3];
            if(bad) {
                if(sample==0) std::printf("FAIL MMX shift op=%u level=%u pressure=%u count=%llu result=%llx/%llx\n",
                    op,level,pressure,(unsigned long long)count_value,(unsigned long long)actual[0],(unsigned long long)expected);
                ++failures;
            }
        }
        MIR_gen_finish(mc); MIR_finish(mc);
    }
}
