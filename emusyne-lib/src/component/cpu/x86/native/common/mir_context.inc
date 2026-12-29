    static constexpr u32 default_mir_optimization_level = 2;

    static MIR_context_t create_mir_context() {
        MIR_context_t mc = MIR_init2(nullptr, native_code::allocator());
        MIR_set_error_func(mc, jsm::mir_code::end_on_error);
        MIR_set_thunk_prefix(mc, 16, 16);
        MIR_gen_init(mc);
#if X86_JIT_X64_PIN
        MIR_gen_set_x86_guest_xmm(mc, 1);
#endif
        const u32 level = default_mir_optimization_level;
        MIR_gen_set_optimize_level(mc, level);
        return mc;
    }
