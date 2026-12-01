static i32 classify_fault(u8 *address, u32 &linear, bool &write, u64 error = ~0ull, bool resident = false, u64 pc = 0,
                          const u64 *gprs = nullptr) {
    if (g_backing.machine && handle_host_dispatch_fault(address)) return true;
    if (g_backing.machine && address >= g_backing.ram && address < g_backing.ram + g_backing.ram_bytes) {
#if !defined(_WIN32)
        if (foreign_protected_store(static_cast<u32>(address - g_backing.ram) >> 12)) return true;
#endif
        return page_table_write_fault(static_cast<u32>(address - g_backing.ram));
    }
#if defined(PC_PARA_VIEWS)
    if (g_backing.machine && zero_active() && resident) {
        const u64 at = reinterpret_cast<u64>(address);
        const bool guest = at >= 4096 || (g_backing.machine->native && g_backing.machine->native(g_backing.machine->cpu)) ||
                           (g_backing.machine->ci_site && g_backing.machine->ci_site(g_backing.machine->cpu, pc, gprs));
        if (guest && (at < (64ull << 30) || at >= (0xffffull << 48))) {
            if (error == ~0ull) return false;
            write = (error & 2) != 0;
            if (at >= zero_view_bytes || zero_excluded(at >> 12)) {
                if (at < zero_view_bytes) {
                    static bool said{};
                    if (!said)
                        std::fprintf(stderr, "[pc-hostmmu] the guest uses page %08llx, at a host shared page's "
                                     "address: the CI serves its accesses\n", (unsigned long long)(at & ~u64{0xfff}));
                    said = true;
                }
                linear = UINT32_MAX;
                return 3;
            }
            linear = static_cast<u32>(at);
            return 2;
        }
    }
#endif
    if (g_backing.machine && g_geometry.window_leading_guard && address >= g_context_set.window_pool - g_geometry.window_leading_guard &&
       address < g_context_set.window_pool) {
        linear = UINT32_MAX; write = false;
        return 3;
    }
    if (!g_backing.machine || address < g_context_set.window_pool ||
        address >= g_context_set.window_pool + g_geometry.window_pool_bytes)
        return false;
#if defined(PC_PARA_VIEWS)
    // In a view the error code tells a read from a write (W, bit 1).
    if (const u64 first = X86::host_mmu_para_view_offset(g_geometry.window_span, 0);
        static_cast<u64>(address - g_context_set.window_pool) >= first - X86::host_mmu_para_guard) {
        if (error == ~0ull) return false;
        write = (error & 2) != 0;
        const u64 slot = (1ull << 32) + X86::host_mmu_para_guard;
        const u64 at = static_cast<u64>(address - g_context_set.window_pool) - (first - X86::host_mmu_para_guard);
        if (at % slot < X86::host_mmu_para_guard) {
            linear = UINT32_MAX;
            return 3;
        }
        linear = static_cast<u32>(at % slot - X86::host_mmu_para_guard);
        return 2;
    }
#endif
    const u32 view = static_cast<u32>((address - g_context_set.window_pool) / g_geometry.window_span);
    if (error == ~0ull) return false;
    write = (error & 2) != 0;
    u8 *window = g_context_set.window_pool + view * g_geometry.window_span;
    const u64 offset = static_cast<u64>(address - window);
    if (offset >= g_geometry.window_bytes) {
        linear = UINT32_MAX;
        return 3;
    }
    linear = static_cast<u32>(offset);
    return 2;
}

#if defined(EMUSYNE_X64_PARA)
bool handle_resident_alignment_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                     const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->alignment_error) return false;
    return g_backing.machine->alignment_error(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_divide_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                  const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->divide_error) return false;
    return g_backing.machine->divide_error(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_device_unavailable(u64 pc, const u64 *gprs, const u64 *simd_low,
                                        const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->device_unavailable) return false;
    return g_backing.machine->device_unavailable(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_fp_error(u8 vector, u64 pc, const u64 *gprs, const u64 *simd_low,
                              const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->fp_error) return false;
    return g_backing.machine->fp_error(g_backing.machine->cpu, vector, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_debug_trap(u64 pc, u64 *gprs, u64 *resume_pc) {
    if (!g_backing.machine || !g_backing.machine->debug_trap) return false;
    return g_backing.machine->debug_trap(g_backing.machine->cpu, pc, gprs, resume_pc);
}
#endif

bool handle_resident_fault(u64 address, const u64 *gprs, u64 pc,
                           const u64 *simd_low, u64 *resume_pc, const u64 *host_flags,
                           const void *host_fxsave, u64 error) {
    u32 linear{};
    bool write{};
    const i32 kind = classify_fault(reinterpret_cast<u8 *>(address), linear, write, error, true, pc, gprs);
    if (kind < 2) return kind == 1;
    g_counters.faults++;
    return g_backing.machine->fault(g_backing.machine->board, linear, write, gprs, pc, simd_low, resume_pc, kind == 3,
                            host_flags, host_fxsave);
}

static std::atomic<const u8 *> g_checkpoint_page{};
static std::atomic<checkpoint_handler> g_checkpoint_handler{};
static std::atomic<void *> g_checkpoint_opaque{};
void set_checkpoint_handler(const void *page, checkpoint_handler handler, void *opaque) {
    g_checkpoint_handler.store(nullptr, std::memory_order_release);
    g_checkpoint_page.store(static_cast<const u8 *>(page), std::memory_order_relaxed);
    g_checkpoint_opaque.store(opaque, std::memory_order_relaxed);
    g_checkpoint_handler.store(page ? handler : nullptr, std::memory_order_release);
}

#if !defined(_WIN32)
// A fault's direction, as a #PF error code's W bit. x86-64: the error code itself. arm64: WnR (bit 6)
// of the syndrome, on Linux in a record of the context's reserved area (the kernel's esr_context:
// magic, size, then ESR).
#if defined(__APPLE__)
static u64 fault_direction(const void *context) {
    return ((static_cast<const ucontext_t *>(context)->uc_mcontext->__es.__esr >> 6) & 1) << 1;
}
#else
static u64 fault_direction(const void *context) {
#if defined(__x86_64__)
    return static_cast<u64>(static_cast<const ucontext_t *>(context)->uc_mcontext.gregs[REG_ERR]);
#else
    constexpr u32 esr_magic = 0x45535201;
    const auto *uc = static_cast<const ucontext_t *>(context);
    const u8 *reserved = reinterpret_cast<const u8 *>(uc->uc_mcontext.__reserved);
    for (size_t at = 0; at + 8 <= sizeof uc->uc_mcontext.__reserved;) {
        u32 magic, size;
        memcpy(&magic, reserved + at, 4);
        memcpy(&size, reserved + at + 4, 4);
        if (!magic || size < 8 || at + size > sizeof uc->uc_mcontext.__reserved) break;
        if (magic == esr_magic && size >= 16) {
            u64 esr;
            memcpy(&esr, reserved + at + 8, 8);
            return ((esr >> 6) & 1) << 1;
        }
        at += size;
    }
    return ~0ull;
#endif
}
#endif

static bool handle(siginfo_t *info, void *context) {
    u8 *address = static_cast<u8 *>(info->si_addr);
#if defined(__aarch64__) && !defined(__APPLE__)
    // Android tags heap pointers in their top byte, which the kernel leaves out of
    // a fault's address.
    const checkpoint_handler checkpoint = g_checkpoint_handler.load(std::memory_order_acquire);
    const u8 *const checkpoint_page = checkpoint ? g_checkpoint_page.load(std::memory_order_relaxed) : nullptr;
    constexpr u64 untagged = 0x00ffffffffffffffull;
    const u64 checkpoint_offset = (reinterpret_cast<u64>(address) & untagged) - (reinterpret_cast<u64>(checkpoint_page) & untagged);
    if (checkpoint && checkpoint_offset < 4096) {
        auto *uc = static_cast<ucontext_t *>(context);
        u64 gprs[32]{};
        for (u32 n = 0; n < 31; n++) gprs[n] = uc->uc_mcontext.regs[n];
        gprs[31] = uc->uc_mcontext.sp;
        u64 pc = uc->uc_mcontext.pc;
        void *const opaque = g_checkpoint_opaque.load(std::memory_order_relaxed);
        if (!checkpoint(opaque, reinterpret_cast<u64>(checkpoint_page) + checkpoint_offset, gprs, pc)) return false;
        for (u32 n = 0; n < 31; n++) uc->uc_mcontext.regs[n] = gprs[n];
        uc->uc_mcontext.pc = pc;
        return true;
    }
#endif
    u32 linear{};
    bool write{};
    const i32 kind = classify_fault(address, linear, write, fault_direction(context));
    if (kind < 2) return kind == 1;
    const u64 *host_gprs = nullptr;
    const u64 *host_vregs = nullptr;
    u64 host_pc{};
    g_counters.faults++;
#if defined(__aarch64__)
    // Any ordinary C call is allowed to use x21-x28 for its own callee-saved locals.
    u64 gprs[32]{};
    u64 vregs[64]{};
    u64 pstate{};
    auto *uc = static_cast<ucontext_t *>(context);
#if defined(__APPLE__)
    for (u32 n = 0; n < 29; n++) gprs[n] = uc->uc_mcontext->__ss.__x[n];
    gprs[29] = uc->uc_mcontext->__ss.__fp;
    gprs[30] = uc->uc_mcontext->__ss.__lr;
    gprs[31] = uc->uc_mcontext->__ss.__sp;
    host_pc = uc->uc_mcontext->__ss.__pc;
    pstate = uc->uc_mcontext->__ss.__cpsr;
    for (u32 n = 0; n < 32; n++) {
        memcpy(&vregs[n], &uc->uc_mcontext->__ns.__v[n], sizeof(vregs[n]));
        memcpy(&vregs[32 + n], reinterpret_cast<const u8 *>(&uc->uc_mcontext->__ns.__v[n]) + 8,
               sizeof(vregs[n]));
    }
    host_vregs = vregs;
#else
    for (u32 n = 0; n < 31; n++) gprs[n] = uc->uc_mcontext.regs[n];
    gprs[31] = uc->uc_mcontext.sp;
    host_pc = uc->uc_mcontext.pc;
    pstate = uc->uc_mcontext.pstate;
    // Linux keeps every SIMD register in a record of the context's reserved area, the kernel's
    // fpsimd_context: magic, size, FPSR, FPCR, then the 32 128-bit registers.
    constexpr u32 fpsimd_magic = 0x46508001;
    const u8 *reserved = reinterpret_cast<const u8 *>(uc->uc_mcontext.__reserved);
    for (size_t at = 0; at + 8 <= sizeof uc->uc_mcontext.__reserved;) {
        u32 magic, size;
        memcpy(&magic, reserved + at, 4);
        memcpy(&size, reserved + at + 4, 4);
        if (!magic || size < 8 || at + size > sizeof uc->uc_mcontext.__reserved) break;
        if (magic == fpsimd_magic && size >= 16 + 32 * 16) {
            for (u32 n = 0; n < 32; n++) {
                memcpy(&vregs[n], reserved + at + 16 + n * 16, sizeof(vregs[n]));
                memcpy(&vregs[32 + n], reserved + at + 16 + n * 16 + 8, sizeof(vregs[n]));
            }
            host_vregs = vregs;
            break;
        }
        at += size;
    }
#endif
    host_gprs = gprs;
#endif
    u64 resume_pc = host_pc;
    const bool handled =
        g_backing.machine->fault(g_backing.machine->board, linear, write, host_gprs, host_pc, host_vregs, &resume_pc, kind == 3,
#if defined(__aarch64__)
                         &pstate,
#else
                         nullptr,
#endif
                         nullptr);
#if defined(__aarch64__)
    if (handled && resume_pc != host_pc) {
#if defined(__APPLE__)
        uc->uc_mcontext->__ss.__pc = resume_pc;
#else
        uc->uc_mcontext.pc = resume_pc;
#endif
    }
#endif
    return handled;
}

static void chain(struct sigaction *old, i32 signal, siginfo_t *info, void *context) {
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) {
            old->sa_sigaction(signal, info, context);
            return;
        }
    } else if (old->sa_handler == SIG_IGN) {
        return;
    } else if (old->sa_handler && old->sa_handler != SIG_DFL) {
        old->sa_handler(signal);
        return;
    }
    ::signal(signal, SIG_DFL);
    ::raise(signal);
}

static unsigned long long fault_pc(void *context) {
#if defined(__aarch64__) && defined(__APPLE__)
    return static_cast<ucontext_t *>(context)->uc_mcontext->__ss.__pc;
#elif defined(__aarch64__)
    return static_cast<ucontext_t *>(context)->uc_mcontext.pc;
#elif defined(__x86_64__) && defined(__linux__)
    return static_cast<u64>(static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_RIP]);
#else
    return 0;
#endif
}
#if defined(__x86_64__) && defined(__linux__) // TEMP: who faulted
static void say_memory_at(const char *name, unsigned long long at) {
    if (at < 0x10000 || at >> 47) return;
    u64 words[8]{};
    iovec to{words, sizeof words}, from{reinterpret_cast<void *>((at & ~7ull) - 32), sizeof words};
    if (process_vm_readv(getpid(), &to, 1, &from, 1, 0) != ssize_t(sizeof words)) return;
    static u8 page[4096];
    iovec page_to{page, sizeof page}, page_from{reinterpret_cast<void *>(at & ~0xfffull), sizeof page};
    size_t zero = 0;
    if (process_vm_readv(getpid(), &page_to, 1, &page_from, 1, 0) == ssize_t(sizeof page))
        for (const u8 byte : page) zero += !byte;
    std::fprintf(stderr, "[pc-hostmmu] %s=%llx: -32 %llx %llx %llx %llx | %llx %llx %llx %llx; page %zu/4096 zero\n", name, at,
                 (unsigned long long)words[0], (unsigned long long)words[1], (unsigned long long)words[2], (unsigned long long)words[3],
                 (unsigned long long)words[4], (unsigned long long)words[5], (unsigned long long)words[6], (unsigned long long)words[7], zero);
}

static void say_fault_context(void *context) {
    const auto &g = static_cast<ucontext_t *>(context)->uc_mcontext.gregs;
    char name[32] = {};
    pthread_getname_np(pthread_self(), name, sizeof name);
    std::fprintf(stderr, "[pc-hostmmu] thread '%s' rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n", name,
                 (unsigned long long)g[REG_RAX], (unsigned long long)g[REG_RBX], (unsigned long long)g[REG_RCX], (unsigned long long)g[REG_RDX], (unsigned long long)g[REG_RSI], (unsigned long long)g[REG_RDI], (unsigned long long)g[REG_RBP], (unsigned long long)g[REG_RSP],
                 (unsigned long long)g[REG_R8], (unsigned long long)g[REG_R9], (unsigned long long)g[REG_R10], (unsigned long long)g[REG_R11], (unsigned long long)g[REG_R12], (unsigned long long)g[REG_R13], (unsigned long long)g[REG_R14], (unsigned long long)g[REG_R15]);
    say_memory_at("rax", g[REG_RAX]); say_memory_at("rbx", g[REG_RBX]); say_memory_at("rcx", g[REG_RCX]); say_memory_at("rdx", g[REG_RDX]);
    say_memory_at("rsi", g[REG_RSI]); say_memory_at("rdi", g[REG_RDI]); say_memory_at("r12", g[REG_R12]); say_memory_at("r13", g[REG_R13]);
    say_memory_at("r14", g[REG_R14]); say_memory_at("r15", g[REG_R15]);
    void *frames[32];
    const i32 n = backtrace(frames, 32);
    backtrace_symbols_fd(frames, n, 2);
    Dl_info self{};
    if (dladdr(reinterpret_cast<void *>(&say_fault_context), &self)) std::fprintf(stderr, "[pc-hostmmu] image base %p\n", self.dli_fbase);
}
#endif

// longjmp restores no signal mask, and a signal left blocked ends the process at the next fault
// with no word at all.
static void on_signal(i32 signal, siginfo_t *info, void *context) {
    const pthread_t self_thread = pthread_self();
    u64 self{};
    std::memcpy(&self, &self_thread, std::min(sizeof self, sizeof self_thread));
    if (X86::host_fault_handler_thread.load(std::memory_order_relaxed) == self) {
        std::fprintf(stderr, "\n[pc-hostmmu] signal %d at %p (pc %llx) inside the fault handler\n", signal,
                     info->si_addr, fault_pc(context));
    } else {
        X86::host_fault_handler_thread.store(self, std::memory_order_relaxed);
        const bool handled = handle(info, context);
        X86::host_fault_handler_thread.store(0, std::memory_order_relaxed);
        if (handled) return;
        std::fprintf(stderr, "\n[pc-hostmmu] signal %d at %p (pc %llx) is not the host MMU's\n", signal,
                     info->si_addr, fault_pc(context));
#if defined(__x86_64__) && defined(__linux__) // TEMP
        say_fault_context(context);
#endif
    }
    chain(signal == SIGBUS ? &g_old_bus : &g_old_segv, signal, info, context);
}
#endif

