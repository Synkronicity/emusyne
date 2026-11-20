void cpu_dispatch::set_fast_ram(u8 *ptr, u32 limit) {
    auto apply = [&](auto &cpu) {
        cpu.set_fast_ram(ptr, limit);
    };
    visit_bank(apply);
}

void cpu_dispatch::set_host_mmu(u8 *read_window, u8 *write_window,
                                u32 *physical_page, u8 *mapping_flags,
                                u32 *pte_address, u8 *translation_permissions,
                                void (*flush)(void *),
                                X86::x86_host_mmu_invalidate_t invalidate,
                                X86::x86_host_mmu_internal_write_t internal_write,
                                X86::x86_host_mmu_code_page_t code_page,
                                X86::x86_host_mmu_track_page_table_t track_page_table,
                                X86::x86_host_mmu_map_t map
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                                , X86::x86_host_dispatch_publish_t dispatch_publish,
                                X86::x86_host_dispatch_invalidate_t dispatch_invalidate,
                                X86::x86_host_dispatch_code_write_t dispatch_code_write,
                                X86::x86_host_dispatch_invalidate_bank_t dispatch_invalidate_bank,
                                X86::x86_host_dispatch_invalidate_all_t dispatch_invalidate_all,
                                X86::x86_host_dispatch_reset_t dispatch_reset
#endif
                                , X86::x86_host_mmu_flush_t flush_all) {
    auto apply = [&](auto &cpu) {
        cpu.host_mmu_set_windows(read_window, write_window,
#if defined(PC_CI_ONE_WINDOW) && defined(PC_CI_SUPERVISOR_WINDOWS)
            read_window ? u64{1} << 32 : 0
#elif defined(PC_CI_SUPERVISOR_WINDOWS)
            read_window && write_window ? static_cast<u64>(write_window - read_window) : 0
#else
            0
#endif
        );
        cpu.host_mmu_write_load_proves_write = write_window != nullptr && write_window != read_window;
        cpu.host_mmu_physical_page = physical_page;
        cpu.host_mmu_mapping_flags = mapping_flags;
        cpu.host_mmu_pte_address = pte_address;
        cpu.host_mmu_permissions = translation_permissions;
        cpu.host_mmu_flush = flush;
        cpu.host_mmu_flush_all = flush_all;
        cpu.host_mmu_invalidate = invalidate;
        cpu.host_mmu_internal_write = internal_write;
        cpu.host_mmu_code_page = code_page;
        cpu.host_mmu_track_page_table = track_page_table;
        cpu.host_mmu_map = map;
#if defined(PC_MEMORY_TIMING)
        cpu.memory_timing_projection = &X86::host_mmu::memory_timing_projection;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (std::remove_reference_t<decltype(cpu)>::host_dispatch) {
            cpu.host_dispatch_publish = dispatch_publish;
            cpu.host_dispatch_invalidate = dispatch_invalidate;
            cpu.host_dispatch_code_write = dispatch_code_write;
            cpu.host_dispatch_invalidate_bank = dispatch_invalidate_bank;
            cpu.host_dispatch_invalidate_all = dispatch_invalidate_all;
            cpu.host_dispatch_reset = dispatch_reset;
        }
#endif
        cpu.invalidate_stack_cache();
        cpu.native_mask_refresh();
    };
    visit_bank(apply);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (dispatch_publish)
        visit([](auto &cpu) {
            if constexpr (std::remove_reference_t<decltype(cpu)>::hot_slow)
                cpu.native_host_dispatch_backend_ready();
        });
#endif
}

void cpu_dispatch::set_el1_mmu_callbacks(X86::x86_host_mmu_flush_t flush,
                                         X86::x86_host_mmu_invalidate_t invalidate) {
    auto apply = [&](auto &cpu) {
        cpu.host_mmu_flush = flush;
        cpu.host_mmu_invalidate = invalidate;
    };
    visit_bank(apply);
}

void cpu_dispatch::configure_bus(void *ptr, const X86::x86_bus_access &normal,
                                 const X86::x86_bus_access &debug,
                                 X86::x86_intr_ack_t ack, bool (*hyper)(void *, u8),
                                 X86::x86_native_hypercall_plan_t native_hyper,
                                 X86::x86_ferr_t ferr,
                                 X86::x86_block_boundary_t block_boundary,
                                 X86::x86_block_boundary_t interrupt_boundary) {
    auto configure = [&](auto &cpu) {
        cpu.bus_ptr = ptr;
        cpu.bus_access[0] = normal;
        cpu.bus_access[1] = debug;
        cpu.template select_bus_access<false>();
        cpu.intr_ack = ack;
        cpu.hyper_ctx = ptr; cpu.hypercall = hyper;
        cpu.set_native_hypercall_planner(native_hyper);
        cpu.ferr = ferr;
        cpu.block_boundary = block_boundary;
        cpu.interrupt_boundary = interrupt_boundary;
    };
    visit_bank(configure);
}

