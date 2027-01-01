bool code_pool_ready() { return jsm::mir_code::allocator() != nullptr; }

// The lookup stubs are AArch64 code: none on other hosts.
#if defined(__aarch64__)
bool lookups_past_reset() { return cycle_tally; }
#else
bool lookups_past_reset() { return false; }
#endif

void *lookup_stub(void *target, u32 rs_count) {
    static std::mutex stubs_lock;
    static std::unordered_map<void *, void *> stubs;
    const std::lock_guard held(stubs_lock);
    if (auto found = stubs.find(target); found != stubs.end()) return found->second;
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
#if !defined(__aarch64__)
    alloc = nullptr; // AArch64 code
#endif
    if (!alloc || rs_count % 8 || rs_count >= 32768) return target;
    // 0: b 16 (the CI's dispatch, the run loop: on); 4: the count (x15) added to the run state's;
    // 16: ldr x16, the target (at 24); br x16. x16 and x17 are the dispatch's scratch.
    buffer a;
    const u32 on = a.b();
    a.ldr_off(D1, RS, rs_count, 8);
    a.add(D1, D1, BUD);
    a.str_off(D1, RS, rs_count, 8);
    a.bind(on, a.pos());
    a.put(0x58000000u | (2u << 5) | D0); // ldr x16, #8: the literal two words on
    a.br(D0);
    const u64 address = reinterpret_cast<u64>(target);
    a.put(static_cast<u32>(address));
    a.put(static_cast<u32>(address >> 32));
    const size_t bytes = 16 + a.w.size() * 4;
    u8 *mem;
    {
        const std::lock_guard pool_held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return target;
    const u64 header[2] = {0, 0};
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, header, 16);
    std::memcpy(mem + 16, a.w.data(), a.w.size() * 4);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + bytes));
    void *stub = mem + 16;
    stubs[target] = stub;
    return stub;
}

namespace {
// A few words of fixed code into the pool (16 bytes at most).
void *pool_stub(std::initializer_list<u32> words) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || words.size() > 4) return nullptr;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(16, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, words.begin(), words.size() * 4);
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_READ_EXEC, alloc->user_data);
    __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem) + 16);
    return mem;
}
// A few bytes of fixed code into the pool (16 at most).
[[maybe_unused]] void *pool_bytes_stub(std::initializer_list<u8> bytes) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || bytes.size() > 16) return nullptr;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(16, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, bytes.begin(), bytes.size());
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_READ_EXEC, alloc->user_data);
    return mem;
}
[[maybe_unused]] constexpr u8 disp_byte(u32 disp, unsigned n) { return static_cast<u8>(disp >> (8 * n)); }
constexpr u32 RS_SP_WORD = RS_ENTRY_SP / 8, RS_LR_WORD = RS_ENTRY_LR / 8;
static_assert(RS_ENTRY_SP % 8 == 0 && RS_ENTRY_LR == RS_ENTRY_SP + 8, "the entry words are a pair of u64s");
} // namespace

void *ret_stub() { return unwind_stub(); }

void *pool_keep(const void *code, size_t bytes) {
    static std::mutex kept_lock;
    static std::unordered_map<std::string, void *> kept;
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !code || !bytes) return nullptr;
    std::string key(static_cast<const char *>(code), bytes);
    const std::lock_guard held(kept_lock);
    if (auto found = kept.find(key); found != kept.end()) return found->second;
    u8 *mem;
    {
        const std::lock_guard pool_held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, code, bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem) + bytes);
    kept.emplace(std::move(key), mem);
    return mem;
}

#if defined(__x86_64__)
// x86-64 (preserve-none: the cell in r12, the CPU r13, the run state r14, the aperture r15, the handler rdi): the
// caller's rbp pushed, the chain's rsp (the return address of the call below on top) and rbp kept in the run state,
// the handler called; back (its own return, or the unwind stub's), the caller's rbp popped. Whatever the chain left in
// rbp, or a stale run state's restored (the run loop read its locals through a wrong rbp: a write to 0x41, 2026-12-21),
// the caller gets its own back.
void *entry_stub() {
    static void *stub = [] {
        std::vector<u8> code = {
            0x55,                                                                                                                       // push rbp
            0x48, 0x8D, 0x44, 0x24, 0xF8,                                                                                               // lea rax, [rsp-8]
            0x49, 0x89, 0x86, disp_byte(RS_ENTRY_SP, 0), disp_byte(RS_ENTRY_SP, 1), disp_byte(RS_ENTRY_SP, 2), disp_byte(RS_ENTRY_SP, 3), // mov [r14+sp], rax
            0x49, 0x89, 0xAE, disp_byte(RS_ENTRY_LR, 0), disp_byte(RS_ENTRY_LR, 1), disp_byte(RS_ENTRY_LR, 2), disp_byte(RS_ENTRY_LR, 3), // mov [r14+lr], rbp
            0xFF, 0xD7,                                                                                                                 // call rdi
            0x5D,                                                                                                                       // pop rbp
            0xC3,                                                                                                                       // ret
        };
        return pool_keep(code.data(), code.size());
    }();
    return stub;
}

void *unwind_stub() {
    static void *stub = pool_bytes_stub({
        0x49, 0x8B, 0xA6, disp_byte(RS_ENTRY_SP, 0), disp_byte(RS_ENTRY_SP, 1), disp_byte(RS_ENTRY_SP, 2), disp_byte(RS_ENTRY_SP, 3), // mov rsp, [r14+sp]
        0x49, 0x8B, 0xAE, disp_byte(RS_ENTRY_LR, 0), disp_byte(RS_ENTRY_LR, 1), disp_byte(RS_ENTRY_LR, 2), disp_byte(RS_ENTRY_LR, 3), // mov rbp, [r14+lr]
        0xC3,                                                                                                                        // ret
    });
    return stub;
}
#else
void *entry_stub() {
    static void *stub = pool_stub({
        0x910003F0u,                                              // mov x16, sp
        0xF9000000u | RS_SP_WORD << 10 | 22u << 5 | 16u,          // str x16, [x22, #entry_sp]
        0xF9000000u | RS_LR_WORD << 10 | 22u << 5 | 30u,          // str x30, [x22, #entry_lr]
        0xD61F0000u | 24u << 5,                                   // br x24
    });
    return stub;
}

void *unwind_stub() {
    static void *stub = pool_stub({
        0xF9400000u | RS_SP_WORD << 10 | 22u << 5 | 16u,          // ldr x16, [x22, #entry_sp]
        0x9100021Fu,                                              // mov sp, x16
        0xF9400000u | RS_LR_WORD << 10 | 22u << 5 | 30u,          // ldr x30, [x22, #entry_lr]
        0xD65F03C0u,                                              // ret
    });
    return stub;
}
#endif
