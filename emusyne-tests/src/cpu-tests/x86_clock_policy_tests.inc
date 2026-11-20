// Startup policy and the shared decode/caller ceiling, independent of instruction semantics.
template<X86::variants V>
static void check_cached_clock_variant() {
    for (bool explicit_duration : {false, true})
    for (bool explicit_size : {false, true}) for (bool cfg : {false, true}) {
        if (explicit_duration) x86_test::execution.duration_divisor = 1100u;
        else x86_test::execution.duration_divisor = {};
        if (explicit_size) x86_test::execution.instruction_limit = 17u;
        else x86_test::execution.instruction_limit = {};
        x86_test::execution.shared_cfg = cfg;
        auto cpu = std::make_unique<X86::core<V>>(x86_test::execution);
        const bool eligible = X86::cpu_traits<V>::timing_p5 || X86::cpu_traits<V>::timing_p6;
        const u32 bare_limit = explicit_size ? 17 : 64;
        bool ok = cpu->virtual_block_instruction_limit() == bare_limit &&
            cpu->native_policy_debug().text.find("shared CFG = off") != std::string::npos;
        const bool configured = cpu->configure_cached_block_clock(100'000'000);
        const bool rejected = explicit_duration && !eligible;
        const u32 expected_limit = explicit_size ? 17 : eligible ? 256 : 64;
        const auto policy = cpu->native_policy_debug();
        ok &= configured == !rejected && cpu->virtual_block_instruction_limit() == expected_limit &&
            policy.text.find("instructions=" + std::to_string(expected_limit) + ",") != std::string::npos &&
            policy.text.find(eligible && cfg ? "shared CFG = on" : "shared CFG = off") != std::string::npos &&
            (eligible ? policy.text.find("modeled-cycle-limit=") != std::string::npos
                      : policy.text.find("shared block duration = off") != std::string::npos);
        ++checks;
        if (!ok) {
            ++failures;
            printf("FAIL clock-policy variant=%u duration=%u size=%u cfg=%u configured=%u limit=%u/%u\n",
                   u32(V), explicit_duration, explicit_size, cfg, configured,
                   cpu->virtual_block_instruction_limit(), expected_limit);
        }
    }
}

static void run_cached_clock_policy_contract() {
    const auto saved = x86_test::execution;
    x86_test::execution.native = false;
    check_cached_clock_variant<X86::v8086>();
    check_cached_clock_variant<X86::v80286>();
    check_cached_clock_variant<X86::v80386>();
    check_cached_clock_variant<X86::v80486>();
    check_cached_clock_variant<X86::v80586>();
    check_cached_clock_variant<X86::v80686_p2>();
    check_cached_clock_variant<X86::v80686_p3>();
    // Configure the clock exactly as a machine does, then prove the default and
    // explicit cap agree at construction, first execution, and warmed CI/JIT entry.
    using access = X86::x86_region_test_access<v80586>;
    for (bool native : {false, true}) for (bool cfg : {false, true})
    for (u32 override_limit : {0u, 17u, 64u}) {
        x86_test::execution.duration_divisor = {};
        if (override_limit) x86_test::execution.instruction_limit = override_limit;
        else x86_test::execution.instruction_limit = {};
        x86_test::execution.shared_cfg = cfg;
        x86_test::execution.native = native;
        x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u;
        machine m;
        m.reset_flat(3, 0xC10C);
        m.cpu.set_cached_chain_enabled(true);
        const u32 limit = override_limit ? override_limit : 256;
        const bool configured = m.cpu.configure_cached_block_clock(300'000'000);
        const u32 start = CODE + 16;
        memset(m.mem + start, 0x40, 4104); // INC EAX, no natural boundary before the cap
        m.mem[start + 4104] = 0xEB; m.mem[start + 4105] = 0xFE;
        for (u32 pass = 0; pass < 3; ++pass) {
            m.cpu.regs.EIP = start; m.cpu.regs.EAX = 0;
            u64 master = 0; const i64 deadline = 1;
            const auto entries = m.cpu.native_debug().entries_native;
            const int fault = X86_FAULT_SETJMP(m.cpu.fault_context());
            if (!fault) {
                m.cpu.begin_virtual_block();
                m.cpu.run_virtual_block(&master, &deadline, 1, m.cpu.virtual_block_instruction_limit());
            }
            bool ok = configured && !fault && m.cpu.regs.EAX == limit &&
                m.cpu.regs.EIP == start + limit && master == limit &&
                m.cpu.virtual_block_instruction_limit() == limit &&
                access::first_unit_instructions(m.cpu, start, limit) &&
                !m.cpu.configure_cached_block_clock(300'000'001);
            if (native && pass == 2) ok &= m.cpu.native_debug().entries_native > entries;
            ++checks;
            if (!ok) {
                ++failures;
                printf("FAIL configured-budget native=%u cfg=%u override=%u pass=%u fault=%d eax=%u/%u eip=%x cycles=%llu\n",
                    native, cfg, override_limit, pass, fault, m.cpu.regs.EAX, limit,
                    m.cpu.regs.EIP, (unsigned long long)master);
            }
            m.cpu.end_virtual_block();
        }
    }
    // A default-sized owner must stop at 256 even when more code is available.
    // The next entry must link to another owner and preserve work in CI and JIT.
    u64 reference_cycles[2][3][2]{};
    for (bool native : {false, true}) for (bool cs32 : {false, true}) {
        x86_test::execution.instruction_limit = {};
        x86_test::execution.shared_cfg = true;
        x86_test::execution.native = native;
        x86_test::execution.asynchronous = false;
        x86_test::execution.hot_threshold = 0u;
        machine m;
        x86_test::execution.native = false;
        x86_test::execution.hot_threshold = 256;
        m.reset_flat(3, 0xC10D);
        m.cpu.segd[X86::SEG_CS].db = cs32;
        m.cpu.native_mask_refresh();
        m.cpu.set_cached_chain_enabled(true);
        const bool configured = m.cpu.configure_cached_block_clock(300'000'000);
        const u32 start = CODE + 16;
        const u32 prefix = cs32 ? 2 : 0;
        if (cs32) { m.mem[start] = 0xEB; m.mem[start + 1] = 0; }
        memset(m.mem + start + prefix, 0x40, 520); // INC AX/EAX
        m.mem[start + prefix + 520] = 0xEB;
        m.mem[start + prefix + 521] = 0xFE;
        for (u32 pass = 0; pass < 3; ++pass) {
            m.cpu.regs.EIP = start;
            m.cpu.regs.EAX = 0;
            for (u32 slice = 0; slice < 2; ++slice) {
                const u32 owner_start = start + (slice ? (cs32 ? 257 : 256) : 0);
                const u32 expected_eip = start + prefix + 255 + (slice ? 256 : 0);
                const u32 expected_eax = 255 + (slice ? 256 : 0);
                // In 16-bit code the first owner has 256 INC instructions.
                const u32 linear_eip = start + (slice + 1) * 256;
                const u32 linear_eax = (slice + 1) * 256;
                u64 master = 0;
                const i64 deadline = 1;
                const auto entries = m.cpu.native_debug().entries_native;
                const int fault = X86_FAULT_SETJMP(m.cpu.fault_context());
                if (!fault) {
                    m.cpu.begin_virtual_block();
                    m.cpu.run_virtual_block(&master, &deadline, 1,
                                            m.cpu.virtual_block_instruction_limit());
                }
                if (!native) reference_cycles[cs32][pass][slice] = master;
                const bool ok = configured && !fault &&
                    m.cpu.virtual_block_instruction_limit() == 256 &&
                    m.cpu.regs.EIP == (cs32 ? expected_eip : linear_eip) &&
                    m.cpu.regs.EAX == (cs32 ? expected_eax : linear_eax) &&
                    master > 0 && master == reference_cycles[cs32][pass][slice] &&
                    access::instruction_count(m.cpu, owner_start, 256) &&
                    access::production_region(m.cpu, owner_start) == (cs32 && slice == 0) &&
                    (!native || pass != 2 || m.cpu.native_debug().entries_native > entries);
                ++checks;
                if (!ok) {
                    ++failures;
                    printf("FAIL default owner boundary native=%u cs32=%u pass=%u slice=%u fault=%d "
                           "eip=%x eax=%u cycles=%llu/%llu\n", native, cs32, pass, slice,
                           fault, m.cpu.regs.EIP, m.cpu.regs.EAX,
                           (unsigned long long)master,
                           (unsigned long long)reference_cycles[cs32][pass][slice]);
                }
                m.cpu.end_virtual_block();
            }
        }
    }
    x86_test::execution = saved;
}
