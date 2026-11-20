// Standalone consumer test; no CPU instantiation, VM, or instruction helper.
// Build with the MIR objects and the production feature definitions below.
#define PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER 1
#define PC_CI_NATIVE_X87_COMPARE_INLINE 1
#include "component/cpu/x86/x86.h"
#include "component/cpu/x86/x86_internal.h"
#include "component/cpu/x86/native/mir/cold_exit_sharing.h"
#include "component/cpu/x86/native/native_jit.h"
#if defined(__APPLE__) && defined(__aarch64__)
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using J = X86::x86_native_jit<X86::v80686_p3>;
static unsigned failures;
static void expect(bool ok, const char *why) {
    if (!ok) { std::fprintf(stderr, "FAIL native-fault-metadata: %s\n", why); ++failures; }
}

#if defined(__APPLE__) && defined(__aarch64__)
static struct {
    const J::native_block *block{};
    u8 *page{};
    size_t page_size{};
    u64 expected_bits{};
    unsigned width{};
    volatile sig_atomic_t faults{};
} fault;

static void protected_store(int signal, siginfo_t *, void *opaque) {
    if ((signal != SIGBUS && signal != SIGSEGV) || !fault.block) _exit(101);
    auto *context = static_cast<ucontext_t *>(opaque);
    auto &machine = context->uc_mcontext->__ss;
    const auto pc = __darwin_arm_thread_state64_get_pc(machine);
    const auto base = reinterpret_cast<uintptr_t>(fault.block->machine_code);
    if (pc < base || pc - base >= fault.block->machine_code_len) _exit(102);
    const auto offset = pc - base;
    const J::fault_marker *marker = nullptr;
    for (const auto &candidate : fault.block->fault_markers)
        if (candidate.code_offset == offset) { marker = &candidate; break; }
    if (!marker || marker->access >= fault.block->memory_access_recipes.size()) _exit(102);
    u64 gprs[32]{}, vectors[32]{};
    for (unsigned n = 0; n < 29; ++n) gprs[n] = machine.__x[n];
    gprs[29] = __darwin_arm_thread_state64_get_fp(machine);
    gprs[30] = __darwin_arm_thread_state64_get_lr(machine);
    gprs[31] = __darwin_arm_thread_state64_get_sp(machine);
    for (unsigned n = 0; n < 32; ++n)
        std::memcpy(&vectors[n], &context->uc_mcontext->__ns.__v[n], sizeof(u64));
    X86::host_fault::access access{};
    if (!J::decode_memory_access(fault.block->memory_access_recipes[marker->access],
                                 gprs, vectors, access) || !access.store ||
        access.address != reinterpret_cast<uintptr_t>(fault.page + 24) ||
        access.size != fault.width) _exit(103);
    for (unsigned n = 0; n < fault.width; ++n)
        if (access.bytes[n] != static_cast<u8>(fault.expected_bits >> (n * 8))) _exit(104);
    // Substitute for the writable physical backing alias, preserve protection,
    // then skip this ordinary store. The caller returns through normal MIR.
    if (mprotect(fault.page, fault.page_size, PROT_READ | PROT_WRITE)) _exit(105);
    for (unsigned n = 0; n < fault.width; ++n) fault.page[24 + n] = access.bytes[n];
    if (mprotect(fault.page, fault.page_size, PROT_READ)) _exit(106);
    fault.faults = fault.faults + 1;
    context->uc_mcontext->__ss.__pc = pc + 4;
}
#endif

static void exercise_store(unsigned level, MIR_type_t type, unsigned width) {
    MIR_context_t ctx = MIR_init();
    MIR_gen_init(ctx);
    MIR_gen_set_optimize_level(ctx, level);
    MIR_module_t module = MIR_new_module(ctx, "metadata");
    MIR_type_t result = MIR_T_I64;
    const MIR_type_t value_type = type == MIR_T_F || type == MIR_T_D ? type : MIR_T_I64;
    MIR_item_t fn = MIR_new_func(ctx, "body", 1, &result, 2,
                                MIR_T_P, "destination", value_type, "value");
    const auto dest = MIR_reg(ctx, "destination", fn->u.func);
    const auto value = MIR_reg(ctx, "value", fn->u.func);
    MIR_op_t memory = MIR_new_mem_op(ctx, type, 24, dest, 0, 1);
    memory.u.mem.code_marker = 1;
    MIR_insn_t store = MIR_new_insn(ctx,
        type == MIR_T_F ? MIR_FMOV : type == MIR_T_D ? MIR_DMOV : MIR_MOV,
        memory, MIR_new_reg_op(ctx, value));
    MIR_append_insn(ctx, fn, store);
    MIR_append_insn(ctx, fn, MIR_new_ret_insn(ctx, 1, MIR_new_int_op(ctx, 11)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    J::native_block block{};
    block.fault_sites.resize(1);
    J::machine_marker_sink sink{&block};
    fn->u.func->machine_code_marker = &J::note_machine_marker;
    fn->u.func->machine_code_marker_data = &sink;
    MIR_load_module(ctx, module);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    (void)MIR_gen(ctx, fn);
    block.machine_code = fn->u.func->machine_code;
    block.machine_code_len = fn->u.func->machine_code_len;
    expect(block.fault_markers.size() == 1, "one final access marker");
    expect(block.memory_access_recipes.size() == 1, "ordinary store has one allocated access recipe");
    if (block.fault_markers.size() == 1 && block.memory_access_recipes.size() == 1 &&
        block.fault_markers[0].access == 0) {
        const auto &marker = block.fault_markers[0];
        const auto &recipe = block.memory_access_recipes[0];
        uint32_t word{};
        std::memcpy(&word, static_cast<const u8 *>(block.machine_code) + marker.code_offset, 4);
        expect(marker.site == 0 && marker.access == 0, "marker names frontend site and allocated recipe");
        expect(recipe.store && recipe.size == width, "scalar memory type preserved");
        // Address simplification may have folded +24 into the allocated base.
        // Compare to the final STR encoding, not the original frontend operand.
        const bool encoded_displacement =
            ((word & 0x3b000000u) == 0x39000000u &&
             recipe.displacement == static_cast<i64>(((word >> 10) & 4095) * width)) ||
            ((word & 0x3b200c00u) == 0x38200800u && ((word >> 16) & 31) == 31 &&
             recipe.displacement == 0);
        if (!encoded_displacement)
            std::fprintf(stderr, "level=%u type=%u word=%08x disp=%lld size=%u\n",
                         level, unsigned(type), word,
                         static_cast<long long>(recipe.displacement), recipe.size);
        expect(encoded_displacement,
               "recipe displacement matches the actual store word");
        expect(recipe.base == ((word >> 5) & 31), "recipe base matches emitted store register");
        expect(recipe.index == UINT16_MAX, "displaced access has no index");
        const bool fp = type == MIR_T_F || type == MIR_T_D;
        expect(!recipe.constant_value && recipe.value_register == (word & 31) + (fp ? 32 : 0),
               "recipe source matches emitted GPR/SIMD register");
    }
    alignas(8) u8 output[40]{};
    uint64_t returned{};
    if (type == MIR_T_F) {
        returned = reinterpret_cast<uint64_t (*)(void *, float)>(block.machine_code)(output, 1.5f);
        float actual{}; std::memcpy(&actual, output + 24, 4);
        expect(actual == 1.5f, "normal float store executes");
    } else if (type == MIR_T_D) {
        returned = reinterpret_cast<uint64_t (*)(void *, double)>(block.machine_code)(output, 1.5);
        double actual{}; std::memcpy(&actual, output + 24, 8);
        expect(actual == 1.5, "normal double store executes");
    } else {
        constexpr uint64_t bits = UINT64_C(0x8877665544332211);
        returned = reinterpret_cast<uint64_t (*)(void *, uint64_t)>(block.machine_code)(output, bits);
        expect(std::memcmp(output + 24, &bits, width) == 0, "normal integer store executes");
    }
    expect(returned == 11, "ordinary store returns through normal path");
#if defined(__APPLE__) && defined(__aarch64__)
    if (fault.page) {
        expect(mprotect(fault.page, fault.page_size, PROT_READ | PROT_WRITE) == 0,
               "reset protected-store fixture");
        std::memset(fault.page, 0xa5, 40);
        fault.block = &block;
        fault.width = width;
        fault.faults = 0;
        fault.expected_bits = 0;
        std::memcpy(&fault.expected_bits, output + 24, width);
        expect(mprotect(fault.page, fault.page_size, PROT_READ) == 0,
               "protect native store target");
        if (type == MIR_T_F)
            returned = reinterpret_cast<uint64_t (*)(void *, float)>(block.machine_code)(fault.page, 1.5f);
        else if (type == MIR_T_D)
            returned = reinterpret_cast<uint64_t (*)(void *, double)>(block.machine_code)(fault.page, 1.5);
        else
            returned = reinterpret_cast<uint64_t (*)(void *, uint64_t)>(block.machine_code)(
                fault.page, UINT64_C(0x8877665544332211));
        expect(returned == 11 && fault.faults == 1,
               "captured ordinary store commits once and resumes after its host instruction");
        expect(std::memcmp(fault.page + 24, output + 24, width) == 0,
               "real signal register snapshot reconstructs exact stored bytes");
        for (unsigned n = 0; n < 40; ++n)
            if (n < 24 || n >= 24 + width)
                expect(fault.page[n] == 0xa5, "captured store preserves surrounding bytes");
        fault.block = nullptr;
    }
#endif
    MIR_gen_finish(ctx);
    MIR_finish(ctx);
}

static void exercise_load(unsigned level, MIR_type_t type, unsigned width) {
    MIR_context_t ctx = MIR_init();
    MIR_gen_init(ctx);
    MIR_gen_set_optimize_level(ctx, level);
    MIR_module_t module = MIR_new_module(ctx, "load_metadata");
    const bool fp = type == MIR_T_F || type == MIR_T_D;
    MIR_type_t result = fp ? type : MIR_T_I64;
    MIR_item_t fn = MIR_new_func(ctx, "load", 1, &result, 1, MIR_T_P, "source");
    const auto source = MIR_reg(ctx, "source", fn->u.func);
    const auto value = MIR_new_func_reg(ctx, fn->u.func, result, "loaded");
    MIR_op_t memory = MIR_new_mem_op(ctx, type, 24, source, 0, 1);
    memory.u.mem.code_marker = 1;
    MIR_append_insn(ctx, fn, MIR_new_insn(ctx,
        type == MIR_T_F ? MIR_FMOV : type == MIR_T_D ? MIR_DMOV : MIR_MOV,
        MIR_new_reg_op(ctx, value), memory));
    MIR_append_insn(ctx, fn, MIR_new_ret_insn(ctx, 1, MIR_new_reg_op(ctx, value)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    J::native_block block{};
    block.fault_sites.resize(1);
    J::machine_marker_sink sink{&block};
    fn->u.func->machine_code_marker = &J::note_machine_marker;
    fn->u.func->machine_code_marker_data = &sink;
    MIR_load_module(ctx, module);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    (void)MIR_gen(ctx, fn);
    block.machine_code = fn->u.func->machine_code;
    block.machine_code_len = fn->u.func->machine_code_len;
    expect(block.fault_markers.size() == 1 && block.memory_access_recipes.size() == 1,
           "ordinary load exports one final allocated access");
    if (block.fault_markers.size() == 1 && block.memory_access_recipes.size() == 1 &&
        block.fault_markers[0].access == 0) {
        const auto &marker = block.fault_markers[0];
        const auto &recipe = block.memory_access_recipes[marker.access];
        expect(marker.site == 0 && marker.access == 0 && !recipe.store &&
                   recipe.size == width && recipe.base < 31 &&
                   recipe.index == UINT16_MAX,
               "load marker preserves site, width and allocated address register");
        u64 gprs[32]{};
        gprs[recipe.base] = 0x1000;
        X86::host_fault::access access{};
        expect(J::decode_memory_access(recipe, gprs, nullptr, access) &&
                   !access.store && access.size == width &&
                   access.address == 0x1000u + static_cast<u64>(recipe.displacement),
               "ordinary load recipe decodes its allocated address");
    }
    alignas(8) u8 input[40]{};
    constexpr u64 bits = UINT64_C(0x8877665544332211);
    std::memcpy(input + 24, &bits, width);
    if (type == MIR_T_F) {
        const float value = 1.5f;
        std::memcpy(input + 24, &value, width);
        expect(reinterpret_cast<float (*)(void *)>(block.machine_code)(input) == value,
               "ordinary float load executes");
    } else if (type == MIR_T_D) {
        const double value = 1.5;
        std::memcpy(input + 24, &value, width);
        expect(reinterpret_cast<double (*)(void *)>(block.machine_code)(input) == value,
               "ordinary double load executes");
    } else {
        const u64 mask = width == 8 ? UINT64_MAX : (u64{1} << (width * 8)) - 1;
        expect(reinterpret_cast<u64 (*)(void *)>(block.machine_code)(input) == (bits & mask),
               "ordinary integer load executes");
    }
    MIR_gen_finish(ctx);
    MIR_finish(ctx);
}

int main() {
#if defined(__APPLE__) && defined(__aarch64__)
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return 1;
    fault.page_size = static_cast<size_t>(page_size);
    fault.page = static_cast<u8 *>(mmap(nullptr, fault.page_size, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANON, -1, 0));
    if (fault.page == MAP_FAILED) return 1;
    struct sigaction action{}, old_bus{}, old_segv{};
    action.sa_sigaction = protected_store;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, &action, &old_bus) || sigaction(SIGSEGV, &action, &old_segv)) return 1;
#endif
    for (unsigned level : {0u, 2u}) {
        exercise_store(level, MIR_T_U8, 1);
        exercise_store(level, MIR_T_U16, 2);
        exercise_store(level, MIR_T_U32, 4);
        exercise_store(level, MIR_T_U64, 8);
        exercise_store(level, MIR_T_F, 4);
        exercise_store(level, MIR_T_D, 8);
        exercise_load(level, MIR_T_U8, 1);
        exercise_load(level, MIR_T_U16, 2);
        exercise_load(level, MIR_T_U32, 4);
        exercise_load(level, MIR_T_U64, 8);
        exercise_load(level, MIR_T_F, 4);
        exercise_load(level, MIR_T_D, 8);
    }
#if defined(__APPLE__) && defined(__aarch64__)
    expect(sigaction(SIGBUS, &old_bus, nullptr) == 0 &&
           sigaction(SIGSEGV, &old_segv, nullptr) == 0, "restore signal handlers");
    expect(munmap(fault.page, fault.page_size) == 0, "release protected-store fixture");
#endif
    if (!failures) std::puts("native-fault-metadata: PASS");
    return failures ? 1 : 0;
}
