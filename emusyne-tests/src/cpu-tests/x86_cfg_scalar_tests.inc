// Directed native CFG scalar coverage. Included by x86_native_tests.cpp after
// its machine, graph execution and exact host-fault fixtures.
#if defined(__APPLE__) && defined(__aarch64__)
template<class Machine> struct cfg_shared_ram {
    Machine &m;
    const u32 size;
    u8 *original, *backing, *window;
    explicit cfg_shared_ram(Machine &m, u32 size) : m(m), size(size), original(m.mem) {
        // Two views of one memory: the RAM the C paths use and the JIT's host window.
        backing = el1_test_memory::block(size);
        window = el1_test_memory::view(backing,size,PROT_READ|PROT_WRITE);
        memcpy(backing,original,size); m.mem = backing;
        m.cpu.set_fast_ram(backing,size);
        m.cpu.host_mmu_window = m.cpu.host_mmu_write_window = window;
    }

    ~cfg_shared_ram() {
        m.mem = original; m.cpu.set_fast_ram(original,size);
        m.cpu.host_mmu_window = m.cpu.host_mmu_write_window = original;
        el1_test_memory::release(window); el1_test_memory::release_block(backing);
    }
};
#endif

// Terminal transfers must retain the target across a faultable return-address
// push. In particular CALL ESP and CALL [ESP] use the pre-push stack pointer.
static void run_native_cfg_transfer_contract() {
#if defined(__APPLE__) && defined(__aarch64__)
    {
        machine m;
        ++checks;
        if (!m.cpu.native_test_reconstruction_marker_clones()) {
            printf("FAIL native fault markers: a per-host-PC recipe or its lookup was lost\n");
            ++failures;
        }
    }
    using access = X86::x86_region_test_access<v80586>;
    // Rejected interrupt-shadow discoveries retain their graph for diagnostics
    // but deliberately do not export cells. Never report that empty cell list
    // as native coverage (or index it while describing the rejected graph).
    for (const auto &shadow : {std::vector<u8>{0xFB,0x90,0xC3},
                              std::vector<u8>{0x17,0x90,0xC3},
                              std::vector<u8>{0x8E,0xD0,0x90,0xC3}}) {
        machine m;
        m.reset_flat(3,0xCF655);
        m.cpu.regs.EIP = CODE;
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = CODE;
        pages[0].bytes.fill(0xCC);
        pages[0].bytes[0] = 0xEB; pages[0].bytes[1] = 0;
        std::copy(shadow.begin(),shadow.end(),pages[0].bytes.begin()+2);
        u32 instructions{}, blocks{}, first_length{};
        const bool admitted = access::cfg_admission_shape(m.cpu,region::snapshot(pages),
            instructions,blocks,first_length);
        ++checks;
        if (admitted || instructions || blocks < 2) {
            printf("FAIL rejected CFG shadow op=%02x admitted=%u cells=%u blocks=%u\n",
                shadow[0],admitted,instructions,blocks);
            ++failures;
        }
    }
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false;
    x86_test::execution.hot_threshold = 0u;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    x86_test::execution.native_diagnostics.checked_writes = false;
#endif
    // Live frame-751 owner 78952473. Its two earlier CALL EDI terminals
    // are skipped on the failing path; EDI's import-table value must survive
    // the later MOV ESI / CALL ESI. Relocate only the two import-slot addresses.
    for (u32 path = 0; path < 4; ++path) for (u32 policy = 0; policy < 3; ++policy) {
        std::vector<u8> code{
            0x8B,0xD8,0x85,0xDB,0x75,0x52,0x39,0x45,0x14,0x8B,0x3D,0x44,0x10,0x95,0x78,0x74,
            0x21,0x39,0x45,0x10,0x74,0x1C,0xFF,0x75,0x14,0xFF,0xD7,0x40,0x50,0x89,0x45,0xF8,
            0xFF,0x75,0x14,0x6A,0x01,0x53,0x68,0x48,0x11,0x95,0x78,0xFF,0x75,0xFC,0xFF,0xD6,
            0x8B,0xD8,0x83,0x7D,0x18,0x00,0x74,0x20,0x85,0xDB,0x75,0x1C,0xFF,0x75,0x18,0xFF,
            0xD7,0x40,0x50,0x89,0x45,0xF8,0xFF,0x75,0x18,0x6A,0x01,0x53,0x68,0x3C,0x11,0x95,
            0x78,0xFF,0x75,0xFC,0xFF,0xD6,0x8B,0xD8,0xFF,0x75,0xFC,0x8B,0x35,0x14,0x10,0x95,
            0x78,0xFF,0xD6};
        const u32 edi_slot = DATA+0x44, esi_slot = DATA+0x14;
        memcpy(code.data()+11,&edi_slot,4); memcpy(code.data()+93,&esi_slot,4);
        machine ci,jit;
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = CODE;
        pages[0].bytes.fill(0xCC);
        std::copy(code.begin(),code.end(),pages[0].bytes.begin());
        const u32 edi_value = 0xbff773a9, esi_value = 0xbfe81644, entry_edi = 0x78951130;
        for (machine *m : {&ci,&jit}) {
            m->reset_flat(3,0xCF655);
            memcpy(m->mem+CODE,pages[0].bytes.data(),4096);
            memset(m->mem+DATA,0,32768);
            memcpy(m->mem+edi_slot,&edi_value,4); memcpy(m->mem+esi_slot,&esi_value,4);
            m->cpu.regs.EIP=CODE; m->cpu.regs.EAX=path==1;
            m->cpu.regs.EBX=0; m->cpu.regs.EDI=entry_edi; m->cpu.regs.ESI=0xbfe815ea;
            m->cpu.regs.EBP=DATA+0x100; m->cpu.regs.ESP=DATA+0x400;
            m->mem[DATA+0x110]=path==2; m->mem[DATA+0x114]=path==2;
            m->mem[DATA+0x118]=path==3;
            m->enable_identity_host_mmu();
        }
        cfg_shared_ram ca(ci,MEM_SIZE), ja(jit,MEM_SIZE);
        if (policy==2) {
            access::warm_checked_range(ci.cpu,DATA,32768);
            access::warm_checked_range(jit.cpu,DATA,32768);
        }
        const auto a=access::execute_cfg(ci.cpu,region::snapshot(pages),1,false,false,0,false,policy?2:0);
        const auto b=access::execute_cfg(jit.cpu,region::snapshot(pages),1,true,false,0,false,policy?2:0);
        const auto regs=[](const auto &r) {
            return std::array<u32,8>{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
        };
        const u32 expected_edi=path==1?entry_edi:edi_value;
        ++checks;
        if (!b.compiled || !a.returned || !b.returned || !b.recovery_ok ||
            a.cycles!=b.cycles || regs(ci.cpu.regs)!=regs(jit.cpu.regs) ||
            ci.cpu.regs.EIP!=jit.cpu.regs.EIP || ci.cpu.regs.F.pack()!=jit.cpu.regs.F.pack() ||
            ci.cpu.regs.EDI!=expected_edi || jit.cpu.regs.EDI!=expected_edi ||
            memcmp(ci.mem+DATA,jit.mem+DATA,32768)) {
            printf("FAIL CFG live import-call path=%u policy=%u compiled=%u edi=%08x/%08x expected=%08x "
                "esi=%08x/%08x pc=%08x/%08x resume=%u\n",path,policy,b.compiled,
                ci.cpu.regs.EDI,jit.cpu.regs.EDI,expected_edi,ci.cpu.regs.ESI,jit.cpu.regs.ESI,
                ci.cpu.regs.EIP,jit.cpu.regs.EIP,b.resume_cell);
            ++failures;
        }
    }
    // rel32, register, [EDI], [ESP], ESP, absolute memory CALLs; register
    // and [EDI] JMPs. No far transfer or callee traversal is admitted here.
    for (u32 kind = 0; kind < 8; ++kind)
    for (u32 floating = 0; floating < 5; ++floating)
    for (u32 top = 0; top < 8; ++top) for (bool taken : {false,true})
    for (u32 policy = 0; policy < 13; ++policy) {
        if (top != 5 && (policy != 0 || floating == 0)) continue;
        const bool call = kind < 6;
        const bool memory = kind == 2 || kind == 3 || kind == 5 || kind == 7;
        const bool target_case = policy == 3 || policy == 5 || policy == 7 ||
                                 policy == 9 || policy == 11;
        const bool stack_case = policy == 4 || policy == 6 || policy == 8 ||
                                policy == 10 || policy == 12;
        if ((target_case && !memory) || (stack_case && !call)) continue;
        const bool guest_fault = policy >= 11;
        const u32 tier = policy == 1 || policy == 2 || guest_fault ? 2 : 0;
        const u32 fault = policy == 3 || policy == 4 ? 1 :
                          policy == 5 || policy == 6 ? 2 :
                          policy == 7 || policy == 8 ? 3 : guest_fault ? 1 : 0;
        const u32 host_page = getpagesize();
        const u32 stack = DATA + host_page + (policy == 10 ? 4098 :
            kind == 3 ? (policy == 9 ? 4094 : 0) : 32);
        const u32 operand = kind == 3 ? stack : DATA + (policy == 9 ? 4094 : 32);
        const u32 target = kind == 4 ? stack : CODE + 0x2000;
        const u32 fault_address = stack_case ? stack - 4 : operand;
        // Diamond keeps NZCV and unrelated GPRs live into the transfer, with
        // a dirty FP bank joining immediately before its first memory access.
        std::vector<u8> code{0x83,0xFA,1,0x74,3,0x40,0xEB,1,0x48};
        if (floating == 4) code.insert(code.end(),{0xDD,0x06,0xDD,0x06,0xDE,0xC1});
        else if (floating) code.insert(code.end(),{0xD9,0xC0,0xD9,0xC0,0xDE,0xC1});
        const u32 terminal = CODE + code.size();
        const auto imm32 = [&](u32 value) {
            for (u32 byte = 0; byte < 4; ++byte) code.push_back(value >> (8 * byte));
        };
        switch (kind) {
            case 0: code.push_back(0xE8); imm32(target - terminal - 5); break;
            case 1: code.insert(code.end(),{0xFF,0xD3}); break;
            case 2: code.insert(code.end(),{0xFF,0x17}); break;
            case 3: code.insert(code.end(),{0xFF,0x14,0x24}); break;
            case 4: code.insert(code.end(),{0xFF,0xD4}); break;
            case 5: code.insert(code.end(),{0xFF,0x15}); imm32(operand); break;
            case 6: code.insert(code.end(),{0xFF,0xE3}); break;
            case 7: code.insert(code.end(),{0xFF,0x27}); break;
        }
        const u32 return_address = CODE + code.size();
        machine ci,jit;
        ci.reset_flat(3,0xCF655); jit.reset_flat(3,0xCF655);
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = CODE; pages[0].bytes.fill(0xCC);
        std::copy(code.begin(),code.end(),pages[0].bytes.begin());
        for (machine *m : {&ci,&jit}) {
            memcpy(m->mem+CODE,pages[0].bytes.data(),4096);
            memset(m->mem+DATA,0x81,2 * host_page);
            memcpy(m->mem+operand,&target,4);
            m->cpu.regs.EIP = CODE; m->cpu.regs.EAX = 0x7fffffff;
            m->cpu.regs.EBX = target; m->cpu.regs.EDX = taken;
            m->cpu.regs.ESP = stack; m->cpu.regs.EDI = operand;
            // FLD m64 makes the provenance fixture a dual-bank graph, not an
            // intentionally narrow-only graph that rejects wide entry state.
            m->cpu.regs.ESI = DATA + 2 * host_page + 32;
            const double wide = 1.25 + 0x1p-30;
            memcpy(m->mem+m->cpu.regs.ESI,&wide,sizeof wide);
            m->cpu.set_x87_mode(2);
            m->cpu.set_x87_native_precision(floating == 2 ? X87::core::NATIVE_FP64 :
                floating == 3 ? X87::core::NATIVE_MIXED : X87::core::NATIVE_FP32);
            m->cpu.set_x87_note_publication(X87::core::NOTE_NONE);
            m->cpu.fpu.set_cw(floating == 3 ? 0x027f : 0x007f);
            m->cpu.fpu.top = top;
            m->cpu.fpu.native_wide_mask = floating == 4 ? 0xff : 0;
            for (u32 n = 0; n < 8; ++n) {
                m->cpu.fpu.st_f[n] = n + 1.25f;
                m->cpu.fpu.st_d[n] = n + 1.25;
                // Leave room for both FLDs; a full stack intentionally takes
                // the exceptional x87 path and would not test a native join.
                m->cpu.fpu.tag[n] = n == ((top + 7) & 7) || n == ((top + 6) & 7)
                    ? X87::TAG_empty : X87::TAG_valid;
            }
            m->enable_identity_host_mmu();
            if (guest_fault) {
                u32 pte;
                memcpy(&pte,m->mem+PT+(fault_address >> 12)*4,4);
                pte &= ~1u;
                memcpy(m->mem+PT+(fault_address >> 12)*4,&pte,4);
                // This fixture writes page tables directly. Withdraw its
                // synthetic eager alias too, as real PTE invalidation does.
                m->identity_host_flags[fault_address >> 12] = 0;
                m->identity_host_physical[fault_address >> 12] = 0;
                m->identity_host_permissions[fault_address >> 12] = 0;
            }
        }
        cfg_shared_ram ca(ci,MEM_SIZE), ja(jit,MEM_SIZE);
        if (policy == 2) {
            access::warm_checked_range(ci.cpu,DATA,2 * host_page);
            access::warm_checked_range(jit.cpu,DATA,2 * host_page);
        }
        if (fault && !guest_fault &&
            el1_test_memory::mprotect(ja.window+(fault_address & ~(host_page-1)),host_page,PROT_NONE)) abort();
        const auto a = access::execute_cfg(ci.cpu,region::snapshot(pages),1,false,false,0,stack_case,tier);
        const auto b = access::execute_cfg(jit.cpu,region::snapshot(pages),1,true,false,fault,stack_case,tier);
        const auto regs = [](const auto &r) {
            return std::array<u32,8>{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
        };
        const auto &af = ci.cpu.fpu; const auto &bf = jit.cpu.fpu;
        u32 pushed{}; memcpy(&pushed,jit.mem+stack-4,4);
        bool ok = b.compiled && a.returned && b.returned && b.recovery_ok &&
            a.master == b.master && a.cycles == b.cycles && a.retired == b.retired &&
            a.instructions == b.instructions && a.guest_fault == b.guest_fault &&
            ci.cpu.regs.EIP == jit.cpu.regs.EIP && regs(ci.cpu.regs) == regs(jit.cpu.regs) &&
            ci.cpu.regs.F.pack() == jit.cpu.regs.F.pack() &&
            af.top == bf.top && af.sw == bf.sw && af.cw == bf.cw &&
            af.mmx_raw_mask == bf.mmx_raw_mask && af.native_wide_mask == bf.native_wide_mask &&
            !memcmp(af.mmx,bf.mmx,sizeof af.mmx) && !memcmp(af.tag,bf.tag,sizeof af.tag) &&
            !memcmp(af.st_f,bf.st_f,sizeof af.st_f) && !memcmp(af.st_d,bf.st_d,sizeof af.st_d) &&
            !memcmp(ci.mem+DATA,jit.mem+DATA,2 * host_page);
        if (guest_fault) ok &= b.guest_fault == 1 && ci.cpu.regs.CR2 == fault_address &&
            jit.cpu.regs.CR2 == fault_address && !memcmp(ci.mem+STACK0-64,jit.mem+STACK0-64,64);
        else ok &= !b.guest_fault && jit.cpu.regs.EIP == target &&
            jit.cpu.regs.ESP == stack - (call ? 4 : 0) && (!call || pushed == return_address);
        if (!policy) ok &= b.resume_cell == UINT32_MAX;
        if (fault && !guest_fault) ok &= b.faults == (policy == 7 || policy == 8 ? 2u : 1u);
        if (policy == 5 || policy == 6) ok &= b.resume_cell != UINT32_MAX && b.resume_cell != 0;
        ++checks;
        if (!ok) {
            ++failures;
            printf("FAIL CFG transfer kind=%u fp=%u top=%u taken=%u policy=%u compiled=%u "
                "cycles=%llu/%llu pc=%x/%x esp=%x/%x pf=%u/%u cr2=%x/%x resume=%u faults=%u\n",
                kind,floating,top,taken,policy,b.compiled,(unsigned long long)b.master,
                (unsigned long long)a.master,jit.cpu.regs.EIP,ci.cpu.regs.EIP,
                jit.cpu.regs.ESP,ci.cpu.regs.ESP,b.guest_fault,a.guest_fault,
                jit.cpu.regs.CR2,ci.cpu.regs.CR2,b.resume_cell,b.faults);
        }
    }
    x86_test::execution = saved_execution;
#else
    ++skipped;
#endif
}

static void run_native_cfg_scalar_contract() {
#if defined(__APPLE__) && defined(__aarch64__)
    using access = X86::x86_region_test_access<v80586>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false;
    x86_test::execution.hot_threshold = 0u;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    x86_test::execution.native_diagnostics.checked_writes = false;
#endif
    struct operation {
        std::vector<u8> bytes; bool memory{}, write{}, stack{};
        u8 count{3};
        bool zero_skips_memory{};
    };
    std::vector<operation> ops{
        {{0x66,0x41}}, {{0x66,0x49}}, {{0xB4,0x81}}, {{0x66,0xB8,0x81,0xFF}},
        {{0x88,0xE3}}, {{0x66,0x89,0xC3}}, {{0x66,0x8D,0x47,0x7F}},
        {{0x98}}, {{0x99}}, {{0x66,0x98}}, {{0x66,0x99}}, {{0x93}},
        {{0x0F,0x94,0xC4}}, {{0x0F,0xB6,0xC4}}, {{0x66,0x0F,0xBE,0xC4}},
        {{0x6B,0xC3,0xFD}}, {{0x66,0x6B,0xC3,0xFD}}, {{0x0F,0xAF,0xC3}},
        {{0x8A,0x27},true}, {{0x66,0x8B,0x07},true},
        {{0x88,0x27},true,true}, {{0x66,0x89,0x07},true,true},
        {{0xC6,0x07,0x80},true,true}, {{0xC7,0x07,0x78,0x56,0x34,0x92},true,true},
        {{0x66,0xC7,0x07,0x34,0x92},true,true},
        {{0x0F,0xB6,0x07},true}, {{0x0F,0xBE,0x07},true},
        {{0x0F,0xB7,0x07},true}, {{0x66,0x0F,0xBF,0x07},true},
        {{0x0F,0x94,0x07},true,true}, {{0x6B,0x07,0xFD},true},
        {{0x87,0x07},true,true}, {{0x66,0x87,0x07},true,true},
        {{0x50},true,true,true}, {{0x66,0x50},true,true,true},
        {{0x58},true,false,true}, {{0x66,0x58},true,false,true},
        {{0x6A,0x81},true,true,true}, {{0x66,0x68,0x34,0x92},true,true,true},
        {{0x9C},true,true,true}, {{0x66,0x9C},true,true,true},
        {{0x06},true,true,true}, {{0x0E},true,true,true}, {{0x16},true,true,true},
        {{0x1E},true,true,true}, {{0x0F,0xA0},true,true,true}, {{0x0F,0xA8},true,true,true},
        {{0x89,0xFD,0xC9},true}, // LEAVE: set its frame address on each iteration
        {{0x8F,0x07},true,true,true}, {{0x8F,0xC0},true,false,true},
        {{0x8C,0xD8}}, {{0x8C,0x1F},true,true}, {{0x66,0x8C,0xD8}},
        {{0x0F,0xC8}}, {{0x0F,0xCB}}, {{0x0F,0xA2}},
        {{0x0F,0xC7,0x0F},true,true}, // CMPXCHG8B [EDI]
    };
    // Cover the remaining ordinary scalar families together, including internal
    // conditionals and compound read/modify/write operations at the graph join.
    for (u8 width : {8,16,32}) for (bool memory : {false,true}) {
        const std::vector<u8> prefix = width == 16 ? std::vector<u8>{0x66} : std::vector<u8>{};
        for (u8 sub : {4,5}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0xF6 : 0xF7),
                static_cast<u8>((memory ? 7 : 0xC3) | (sub << 3))});
            ops.push_back({bytes,memory});
        }
        for (u8 base : {0xB0,0xC0}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {0x0F,static_cast<u8>(base + (width != 8)),
                static_cast<u8>(memory ? 0x1F : 0xD8)});
            ops.push_back({bytes,memory,memory});
        }
        if (width == 8) continue;
        for (u8 op : {0xBC,0xBD,0xA3,0xAB,0xB3,0xBB}) {
            if (memory && op != 0xBC && op != 0xBD) continue; // signed bit offsets stay linear
            auto bytes = prefix;
            bytes.insert(bytes.end(), {0x0F,op,static_cast<u8>(memory ? 7 : 0xC3)});
            ops.push_back({bytes,memory});
        }
        for (u8 sub : {4,5,6,7}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {0x0F,0xBA,static_cast<u8>((memory ? 7 : 0xC0) | (sub << 3)),31});
            ops.push_back({bytes,memory,memory && sub != 4});
        }
        for (u8 op : {0xA4,0xA5,0xAC,0xAD}) for (u8 count : {0,1,17,31}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {0x0F,op,static_cast<u8>(memory ? 0x1F : 0xD8)});
            if (!(op & 1)) bytes.push_back(count);
            ops.push_back({bytes,memory,memory,false,count,true});
        }
    }
    for (u8 alu = 0; alu < 8; ++alu) for (u8 width : {8,16,32}) {
        const std::vector<u8> prefix = width == 16 ? std::vector<u8>{0x66} : std::vector<u8>{};
        for (bool to_memory : {false,true}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {static_cast<u8>(alu * 8 + (width != 8) + (to_memory ? 0 : 2)),0x07});
            ops.push_back({bytes,true,to_memory && alu != 7});
        }
        auto bytes = prefix;
        bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0x80 : 0x83),
                                  static_cast<u8>((alu << 3) | 7),0x81});
        ops.push_back({bytes,true,alu != 7});
    }
    for (u8 width : {8,16,32}) for (u8 sub : {0,1,2,3}) {
        std::vector<u8> bytes;
        if (width == 16) bytes.push_back(0x66);
        if (sub < 2) bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0xFE : 0xFF),
                                               static_cast<u8>((sub << 3) | 7)});
        else bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0xF6 : 0xF7),
                                        static_cast<u8>((sub << 3) | 7)});
        ops.push_back({bytes,true,true});
    }
    for (u8 width : {8,16,32}) for (u8 sub : {0,1,2,3,4,5,7})
    for (u8 count : {0,1,17,31}) {
        std::vector<u8> bytes;
        if (width == 16) bytes.push_back(0x66);
        bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0xD2 : 0xD3),
                                  static_cast<u8>((sub << 3) | 7)});
        ops.push_back({bytes,true,true,false,count});
    }
    for (u8 width : {8,16,32}) for (u8 sub : {0,1,2,3,4,5,7}) {
        std::vector<u8> bytes;
        if (width == 16) bytes.push_back(0x66);
        bytes.insert(bytes.end(), {static_cast<u8>(width == 8 ? 0xC0 : 0xC1),
                                  static_cast<u8>((sub << 3) | 7),3});
        ops.push_back({bytes,true,true});
    }
    for (u32 kind = 0; kind < ops.size(); ++kind)
    for (bool taken : {false,true}) for (bool loop : {false,true})
    for (u32 policy : {0u,1u,2u,3u,4u,5u}) {
        const auto &op = ops[kind];
        if (!op.memory && policy) continue;
        // Raw; cold/warm checked; exact-PC mapping repair; reflected MMIO;
        // or an architectural page straddle handled by the same CI cell.
        const u32 tier = policy == 1 || policy == 2 ? 2 : 0;
        const u32 fault = policy == 3 ? 1 : policy == 4 ? 2 : 0;
        machine ci, jit;
        ci.reset_flat(3,0xCF652); jit.reset_flat(3,0xCF652);
        // CMP gives the two incoming paths different carry as well as ZF;
        // INC/DEC preserve it through the join into ADC/SBB/RCL/RCR.
        std::vector<u8> code{0x83,0xFA,1,0x74,3,0x43,0xEB,1,0x4B};
        code.insert(code.end(),op.bytes.begin(),op.bytes.end());
        code.insert(code.end(),{0x75,1,0x46}); // consume the operation's flags at a join
        if (loop) {
            code.insert(code.end(),{0x4D,0x75,0});
            code.back() = static_cast<u8>(-static_cast<int>(code.size()));
        }
        // Both tiers stop at a due guest checkpoint, not at an incidental native
        // return. An external target would let CI continue outside this fixture.
        code.insert(code.end(),{0xEB,0xFE});
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = pages[0].physical = CODE; pages[0].bytes.fill(0xCC);
        std::copy(code.begin(),code.end(),pages[0].bytes.begin());
        for (machine *m : {&ci,&jit}) {
            memcpy(m->mem+CODE,pages[0].bytes.data(),4096);
            memset(m->mem+DATA,0x81,32768);
            m->cpu.regs.EIP = CODE; m->cpu.regs.EAX = 0x92345678;
            m->cpu.regs.EBX = 0x7FFFFFFF; m->cpu.regs.ECX = op.count;
            m->cpu.regs.EDX = taken ? 0 : 1; m->cpu.regs.ESI = 11;
            m->cpu.regs.EDI = DATA + (policy == 5 ? 4095 : 16);
            m->cpu.regs.EBP = 3;
            if (op.stack) m->cpu.regs.ESP = DATA + (policy == 5 ? 4095 : 16) + (op.write ? 4 : 0);
            m->enable_identity_host_mmu();
        }
        cfg_shared_ram ca(ci,MEM_SIZE), ja(jit,MEM_SIZE);
        if (policy == 2) {
            access::warm_checked_range(ci.cpu,DATA,32768);
            access::warm_checked_range(jit.cpu,DATA,32768);
        }
        const bool expects_access = !(op.zero_skips_memory && op.count == 0);
        if (fault && el1_test_memory::mprotect(ja.window+DATA,getpagesize(),PROT_NONE)) abort();
        const auto control = access::execute_cfg(ci.cpu,region::snapshot(pages),100,false,false,0,op.write,tier);
        const auto native = access::execute_cfg(jit.cpu,region::snapshot(pages),100,true,false,fault,op.write,tier);
        ++checks;
        if (!native.compiled || !native.returned || !control.returned || !native.recovery_ok ||
            native.master != control.master || native.cycles != control.cycles ||
            native.retired != control.retired || native.guest_fault != control.guest_fault ||
            jit.cpu.regs.EIP != ci.cpu.regs.EIP || jit.cpu.regs.EAX != ci.cpu.regs.EAX ||
            jit.cpu.regs.EBX != ci.cpu.regs.EBX || jit.cpu.regs.ECX != ci.cpu.regs.ECX ||
            jit.cpu.regs.EDX != ci.cpu.regs.EDX || jit.cpu.regs.ESI != ci.cpu.regs.ESI ||
            jit.cpu.regs.EDI != ci.cpu.regs.EDI || jit.cpu.regs.EBP != ci.cpu.regs.EBP ||
            jit.cpu.regs.ESP != ci.cpu.regs.ESP || jit.cpu.regs.F.pack() != ci.cpu.regs.F.pack() ||
            (fault && (native.faults != 0) != expects_access) ||
            memcmp(ci.mem+DATA,jit.mem+DATA,32768)) {
            printf("FAIL CFG scalar kind=%u taken=%u loop=%u policy=%u compiled=%u returned=%u/%u "
                   "cycles=%llu/%llu flags=%x/%x pc=%x/%x faults=%u resume=%u\n",
                   kind,taken,loop,policy,native.compiled,native.returned,control.returned,
                   (unsigned long long)native.master,(unsigned long long)control.master,
                   jit.cpu.regs.F.pack(),ci.cpu.regs.F.pack(),jit.cpu.regs.EIP,ci.cpu.regs.EIP,
                   native.faults,native.resume_cell);
            ++failures;
        }
    }
    x86_test::execution = saved_execution;
#endif
}
