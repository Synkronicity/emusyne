#include "x86_cfg_memory_arithmetic_tests.inc"

// Status-only native operations must not reject otherwise fusible x87 graphs,
// acquire the payload bank, or forward a value from a skipped predecessor.
static void run_native_cfg_status_contract() {
    run_native_cfg_memory_arithmetic_contract();
#if defined(__APPLE__) && defined(__aarch64__)
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.native = true; x86_test::execution.asynchronous = false; x86_test::execution.hot_threshold = 0u;
    for (u8 precision : {X87::core::NATIVE_FP32, X87::core::NATIVE_FP64, X87::core::NATIVE_MIXED})
    for (u32 shape = 0; shape < 8; ++shape) for (u32 top = 0; top < 8; ++top)
    for (u32 condition : {0u,1u}) for (u64 deadline : {1ull,97ull})
    for (u32 policy : {0u,1u,2u,3u}) for (u32 terminal : {0u,1u,2u}) {
        if (terminal && (shape != 5 || deadline != 1 || policy)) continue;
        if (policy && (shape != 4 || top != 5 || deadline != 97)) continue;
        // Both join predecessors are deliberately represented, even when only
        // one is executed. Shapes 1/2 jump directly into the status/test chain.
        std::vector<u8> code{0x85,0xD2,0x74,0};
        if (shape == 5) code.insert(code.end(), {0x0F,0xEF,0xC1}); // PXOR mm0,mm1
        else if (shape != 3 && shape != 4 && shape != 7) {
            if (shape == 6) code.insert(code.end(), {0xD9,0xC0,0xDF,0xE0,0x89,0xC6}); // observe virtual TOP
            code.insert(code.end(), {0xD8,static_cast<u8>(shape == 6 ? 0xD9 : 0xD1)});
        }
        const u32 status = code.size();
        code.insert(code.end(), {0xDF,0xE0});
        const u32 test = code.size();
        code.insert(code.end(), {0xF6,0xC4,0x01});
        if (shape == 1 || shape == 2) code[3] = (shape == 1 ? status : test) - 4;
        else code[3] = 0; // same destination as fallthrough, still splits the BB
        if (shape == 3 || shape == 7) {
            // Set OF independently, then partial SAHF, all ordinary flag cells,
            // LAHF and SETO. CMC/DF must not be treated as a dispatch-key writer.
            code.insert(code.end(), {0xB9,0xFF,0xFF,0xFF,0x7F,0x41,
                0x9E,0x0F,0x90,0xC3,0xF8,0xF5,0xF9,0xFD,0xFC,0x9F});
        }
        if (shape == 4) code.insert(code.end(), {0xD9,0x3F}); // FNSTCW [EDI]
        code.insert(code.end(), {0x74,3,0x43,0xEB,1,0x4B,0x83,0xF2,1});
        if (terminal) code.insert(code.end(),{0xFF,static_cast<u8>(terminal == 1 ? 0xD3 : 0xE3)});
        else {
            code.insert(code.end(),{0xEB,0});
            code.back() = static_cast<u8>(-static_cast<i32>(code.size()));
        }
        p2_mmx_bench ci, jit;
        ci.prime(code.data(),code.size()); jit.prime(code.data(),code.size());
        for (auto *m : {&ci,&jit}) {
            m->cpu.set_x87_native_precision(precision);
            m->cpu.set_x87_note_publication(X87::core::NOTE_NONE);
            m->cpu.fpu.set_cw(shape == 7 ? 0x0240 : 0x007f);
            m->cpu.fpu.top = top;
            m->cpu.fpu.sw = shape == 7 ? 0x45A1 : 0x4000;
            m->cpu.fpu.mmx_raw_mask = shape == 5 ? 0xff : 0;
            m->cpu.fpu.native_wide_mask = shape == 7 ? 0xff : 0;
            m->cpu.regs.EAX = 0x78560023;
            if (terminal) m->cpu.regs.EBX = 0x4000;
            m->cpu.regs.EDX = condition;
            m->cpu.regs.EDI = policy == 3 ? 0x2fff : 0x100000;
            for (u32 n = 0; n < 8; ++n) {
                const u32 p = (top + n) & 7;
                m->cpu.fpu.st_f[p] = n + 1.25f;
                m->cpu.fpu.st_d[p] = n + 1.25;
                m->cpu.fpu.tag[p] = shape == 6 && n == 7 ? X87::TAG_empty : X87::TAG_valid;
                m->cpu.fpu.mmx[p] = UINT64_C(0x010203048567898a) * (n + 1);
            }
            m->cpu.native_mask_refresh();
        }
        std::array<region::snapshot_page,1> pages{};
        memcpy(pages[0].bytes.data(),ci.mem,4096);
        const u32 tier = policy == 1 ? 2 : 0;
        const auto control = access::execute_cfg(ci.cpu,region::snapshot(pages),deadline,false,
            false,0,true,tier);
        std::unique_ptr<cfg_shared_ram<p2_mmx_bench>> raw;
        if (policy == 2) {
            raw = std::make_unique<cfg_shared_ram<p2_mmx_bench>>(jit,0x1000000);
            if (el1_test_memory::mprotect(raw->window + 0x100000,getpagesize(),PROT_NONE)) abort();
        }
        const auto native = access::execute_cfg(jit.cpu,region::snapshot(pages),deadline,true,
            false,policy == 2 ? 1 : 0,true,tier);
        const auto gprs = [](const auto &r) {
            return std::array<u32,8>{r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
        };
        ++checks;
        bool ok = native.compiled && native.returned && control.returned && native.recovery_ok &&
            native.master == control.master && native.cycles == control.cycles &&
            native.retired == control.retired && native.instructions == control.instructions &&
            jit.cpu.regs.EIP == ci.cpu.regs.EIP && gprs(jit.cpu.regs) == gprs(ci.cpu.regs) &&
            jit.cpu.regs.F.pack() == ci.cpu.regs.F.pack() &&
            jit.cpu.fpu.top == ci.cpu.fpu.top && jit.cpu.fpu.sw == ci.cpu.fpu.sw &&
            jit.cpu.fpu.cw == ci.cpu.fpu.cw && jit.cpu.fpu.mmx_raw_mask == ci.cpu.fpu.mmx_raw_mask &&
            jit.cpu.fpu.native_wide_mask == ci.cpu.fpu.native_wide_mask &&
            !memcmp(jit.cpu.fpu.mmx,ci.cpu.fpu.mmx,sizeof ci.cpu.fpu.mmx) &&
            !memcmp(jit.cpu.fpu.tag,ci.cpu.fpu.tag,sizeof ci.cpu.fpu.tag) &&
            !memcmp(jit.cpu.fpu.st_f,ci.cpu.fpu.st_f,sizeof ci.cpu.fpu.st_f) &&
            !memcmp(jit.cpu.fpu.st_d,ci.cpu.fpu.st_d,sizeof ci.cpu.fpu.st_d) &&
            !memcmp(jit.mem + ci.cpu.regs.EDI,ci.mem + ci.cpu.regs.EDI,2) &&
            (!terminal || !memcmp(jit.mem + 0x1ffc,ci.mem + 0x1ffc,4));
        if (!policy) ok &= native.resume_cell == UINT32_MAX;
        if (shape == 3 || shape == 7) ok &= jit.cpu.regs.F.OF == 0; // following XOR clears OF
        if (!ok) {
            printf("FAIL cfg-status shape=%u precision=%u top=%u cond=%u deadline=%llu policy=%u terminal=%u "
                "compiled=%u cycles=%llu/%llu eax=%x/%x flags=%x/%x sw=%x/%x resume=%u\n",
                shape,precision,top,condition,(unsigned long long)deadline,policy,terminal,native.compiled,
                (unsigned long long)native.master,(unsigned long long)control.master,
                jit.cpu.regs.EAX,ci.cpu.regs.EAX,jit.cpu.regs.F.pack(),ci.cpu.regs.F.pack(),
                jit.cpu.fpu.sw,ci.cpu.fpu.sw,native.resume_cell);
            ++failures;
        }
    }
    x86_test::execution = saved_execution;
#else
    ++skipped;
#endif
}

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
static void run_cfg_trace_ram_hash_contract() {
    p2_mmx_bench m;
    const u8 code[]{0x85,0xD2,0x74,3,0x43,0xEB,1,0x4B,0xEB,0xF6};
    m.prime(code,sizeof code);
    for (u32 n = 0; n < 0x2000; ++n) m.mem[0x4000 + n] = static_cast<u8>(n * 37 + (n >> 9));
    std::array<region::snapshot_page,1> pages{};
    memcpy(pages[0].bytes.data(),m.mem,4096);
    ++checks;
    if (!X86::x86_region_test_access<v80686_p2>::cfg_trace_ram_hash(m.cpu,region::snapshot(pages))) {
        printf("FAIL cfg trace logical cells and bounded RAM digest\n");
        ++failures;
    }
}

#endif

static void run_native_cfg_hot_x87_shape() {
    using access = X86::x86_region_test_access<v80686_p2>;
    const auto saved_execution = x86_test::execution;

    x86_test::execution.hot_threshold = 0u;
    // Exact recorded guest bytes, not execution fixtures. Unrecorded branch
    // destinations end at synthetic RETs, so this proves the captured prefixes
    // remain together, not that the game's entire live graph ends there.
    const auto bytes = [](const char *hex) {
        std::vector<u8> out;
        for (; *hex; hex += 2) {
            char byte[]{hex[0],hex[1],0};
            out.push_back(static_cast<u8>(strtoul(byte,nullptr,16)));
        }
        return out;
    };
    const std::array<const char *,2> prefixes{
        "d94710d866088d4f08d95de8d94104d86604d95d0cd901d826d955e4d84de4d9450cd84d0cdec1d945e8d84de8dec1d955dcd95dec8b45ecc1e80b8b5dec25fc1f000081e30000007fd1eb8b80b8e1b31003c38945ecd9450cd84e24d945e8d84e288d5e20dec1d945e4d80bdec1d875ecdc0510a6b210d9c0d8c9dc2500a6b210d95d0cddd8d9450cdc1df0a5b210dfe0f6c4017407",
        "d945e8d8cad9855cffffffd8ca895588dee9d95dc08b45c08945848b45d88b558489458c8b4588895594ddd8ddd8894598d945c0d84dc0d9451cd84d1c8b558c89559cdec1d945d8d84dd8dec1d8052cacb210d95d1c8b451cc1e80d8b5d1cc1eb1725ff030000d904855036b310d80c9d84d3b310d95d1cd945c0d84d1c8a410c8a570c22c2d95d94d94598d84d1cd95d98d9459cd84d1cd95d9cd94594d84620d95e20d94598d84624d95e24d9459cd84628d95e28d94594d84720d95f20d94598d84724d95f24"
    };
    for (u32 which : {0u,1u}) for (u32 tier : {0u,1u,2u}) {
        const bool native = tier != 0;
        x86_test::execution.native = native;
        x86_test::execution.asynchronous = tier == 2;
        p2_mmx_bench m;
        const u8 dummy[]{0xEB,0xFE}; m.prime(dummy,sizeof dummy);
        m.cpu.set_native_enabled(native);
        m.cpu.set_native_async(tier == 2);
        m.cpu.set_x87_native_precision(X87::core::NATIVE_FP32);
        m.cpu.set_x87_note_publication(X87::core::NOTE_NONE);
        m.cpu.fpu.set_cw(0x007f); m.cpu.native_mask_refresh();
        m.cpu.regs.EIP = which ? 0x10b10228 : 0x10b028d0;
        std::array<region::snapshot_page,1> pages{};
        pages[0].linear = m.cpu.regs.EIP & ~4095u;
        pages[0].bytes.fill(0xC3);
        const auto install = [&](u32 pc,const char *hex) {
            const auto data = bytes(hex);
            memcpy(pages[0].bytes.data() + (pc & 4095),data.data(),data.size());
        };
        install(m.cpu.regs.EIP,prefixes[which]);
        if (!which) {
            // The live 10b028d0 graph continues through this MOV/PUSH/MOV into
            // FF /2. Operand addresses here are synthetic: the trace proves the
            // opcodes/lengths, not these unrecorded displacement bytes.
            install(0x10b02966,"c745e000000000518bcbff1500002000");
        }
        if (which) {
            install(0x10b102f0,"d9459cd84728d95f28d94594d84120d95920d94598d84124d95924d9459cd84128d9592884460c0f8579010000");
            install(0x10b1031d,"8b45acf6c401752c");
            install(0x10b10325,"d9459cd84e08d94594d80e8b4d08dec1d94598d84e04dec1d84920d81dc4a5b210dfe0f6c4010f8445010000");
        }
        u32 instructions{},blocks{},first_length{};
        const bool admitted = access::cfg_admission_shape(m.cpu,region::snapshot(pages),
            instructions,blocks,first_length,native);
        ++checks;
        if (!admitted || blocks < 3 || first_length != (which ? 78u : 49u) ||
            (!which && instructions != 53)) {
            printf("FAIL hot-x87-shape entry=%x tier=%u admitted=%u cells=%u bbs=%u first=%u\n",
                m.cpu.regs.EIP,tier,admitted,instructions,blocks,first_length);
            ++failures;
        }
    }
    x86_test::execution = saved_execution;
}
