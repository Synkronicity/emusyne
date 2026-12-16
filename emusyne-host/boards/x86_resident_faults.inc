// The guest code's x86 exceptions and page faults on an x86-64 resident host, handed to the x86
// host MMU: #NM, #DB, #DE, #GP (alignment), #MF and #XM, then the page fault. A fragment: included
// inside the adapter's unnamed namespace after the host's hooks (resume_fault, fault_fatal,
// fpu_guard_faults, the #NM notes), with its own adapter, code_memory and fill_memory.
[[noreturn]] void fault_continuation(adapter *s) {
    fault_context saved = s->pending;
    const uint64_t address = s->pending_address;
    // FXSAVE stores each XMM lane at offset 160 with a 16-byte stride.
    uint64_t xmm_low[16];
    for (size_t n = 0; n < 16; ++n)
        std::memcpy(&xmm_low[n], saved.fxsave.data() + 160 + 16 * n, sizeof(uint64_t));
#if EMUSYNE_HAS_CORE(xbox)
    if (saved.error < 0x10000 && DSP56300::JIT::handle_window_fault(address, saved.gpr.data(), saved.pc))
        resume_fault(&saved);
#endif
    // #NM, real CR0.TS.
    if (saved.error == fault_context::device_not_available) {
        if (!x86_guest_ts || !code_memory::contains(saved.pc, 4)) {
            note_nm_from_c();
            saved.resume_ts(false);
            resume_fault(&saved);
        }
        note_nm_from_para();
        (void)X86::host_mmu::handle_resident_device_unavailable(saved.pc, saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data());
        note_nm_own(saved.pc);
        saved.flags |= 0x100;
        saved.resume_ts(false);
        resume_fault(&saved);
    }
    // The FPU guard page.
    if constexpr (fpu_guard_faults) {
        if (saved.error == fault_context::fpu_guard) {
            (void)X86::host_mmu::handle_resident_device_unavailable(saved.pc, saved.gpr.data(), xmm_low, &saved.flags,
                                                                    saved.fxsave.data());
            std::fprintf(stderr, X86_BOARD_TAG " FPU guard store at %llx: no guest FPU instruction claims it\n",
                         static_cast<unsigned long long>(saved.pc));
            std::fflush(stderr);
            fault_fatal(saved);
        }
    }
    // TF in the trapped flags is that step ending.
    const bool stepped = saved.error == fault_context::debug_trap && (saved.flags & 0x100);
    if (stepped) {
        saved.flags &= ~uint64_t{0x100};
        saved.resume_ts(true);
    }
    const bool handled = saved.error == fault_context::divide_error
        ? X86::host_mmu::handle_resident_divide_error(saved.pc, saved.gpr.data(), xmm_low,
                                                   &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::general_protection
        ? X86::host_mmu::handle_resident_alignment_error(saved.pc, saved.gpr.data(), xmm_low,
                                                      &saved.flags, saved.fxsave.data())
        : saved.error == fault_context::debug_trap
        ? stepped | X86::host_mmu::handle_resident_debug_trap(saved.pc, saved.gpr.data(), &saved.pc)
        : saved.error == fault_context::x87_error || saved.error == fault_context::simd_error
        ? X86::host_mmu::handle_resident_fp_error(saved.error == fault_context::x87_error ? 16 : 19, saved.pc,
                                                saved.gpr.data(), xmm_low, &saved.flags, saved.fxsave.data())
        : X86::host_mmu::handle_resident_fault(address, saved.gpr.data(), saved.pc,
                                             xmm_low, &saved.pc, &saved.flags, saved.fxsave.data(),
                                             saved.error);
    const bool page_fault = saved.error < 0x10000;
    const bool zero_view = X86::host_zero_base && address < (uint64_t{64} << 30);
    if (!handled && page_fault && !(saved.error & 1) && !zero_view && fill_memory(address))
        resume_fault(&saved);
    if (!handled) fault_fatal(saved);
    resume_fault(&saved);
}
