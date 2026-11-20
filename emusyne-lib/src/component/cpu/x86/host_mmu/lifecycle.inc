bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out,
           u8 **read_window_out, u8 **write_window_out, u32 **physical_page_out) {
    if (g_machine) return false;
#if defined(_WIN32)
    if (!g_window_reserver) {
        std::fprintf(stderr, "[pc-hostmmu] Windows PC execution requires the resident WHP backend\n");
        return false;
    }
    const long host_page_size = win32::page_size();
#else
    const long host_page_size = sysconf(_SC_PAGESIZE);
#endif
    if (host_page_size < 4096 || (host_page_size & (host_page_size - 1))) return false;
    if (host_page_size != 4096 && !g_window_reserver) {
        std::fprintf(stderr, "[pc-hostmmu] 4 KiB process pages required; use EL1 on Apple Silicon\n");
        return false;
    }
    if ((ram_size & (host_page_size - 1)) || (machine.lfb_bytes & (host_page_size - 1)))
        return false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_host_dispatch = machine.host_dispatch;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_dispatch_fallback_bytes = (4096 * HOST_DISPATCH_FALLBACK_PAGES + host_page_size - 1) &
                                ~(static_cast<size_t>(host_page_size) - 1);
#endif
    g_ram_bytes = ram_size;
    g_lfb_bytes = machine.lfb_bytes;
    g_lfb_file_offset = g_ram_bytes;
    g_window_bytes = 0x1'0000'0000ull;
    g_window_span = g_window_bytes + host_page_size;
#if defined(PC_PARA_VIEWS)
    g_window_pool_bytes = X86::host_mmu_pool_bytes(g_window_span);
#elif defined(PC_CI_ONE_WINDOW)
    g_window_pool_bytes = g_window_span;
#else
    g_window_pool_bytes = g_window_span * WINDOW_VIEWS;
#endif
#if defined(EMUSYNE_X64_PARA)
    g_window_leading_guard = host_page_size;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_dispatch_file_offset = g_ram_bytes + g_lfb_bytes;
    g_dispatch_bytes = static_cast<u64>(ram_size) * sizeof(void *);
    g_dispatch_fallback_file_offset = g_dispatch_file_offset +
        g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS;
#endif

    const u64 backing_bytes = g_ram_bytes + g_lfb_bytes
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        + (g_host_dispatch ? g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS +
                                 g_dispatch_fallback_bytes : 0)
#endif
        ;
#if defined(_WIN32)
    const i32 fd = win32::create_backing(backing_bytes);
#elif defined(__APPLE__)
    char name[64];
    snprintf(name, sizeof(name), "/emusynepc.%d", static_cast<i32>(getpid()));
    i32 fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(name);
    if (fd < 0) {
        // Sandboxed macOS processes can reject POSIX shared-memory names while still allowing
        // an unlinked temporary file to back the same MAP_SHARED aliases.
        char file_name[] = "/tmp/emusynepc.XXXXXX";
        fd = mkstemp(file_name);
        if (fd >= 0) unlink(file_name);
    }
#else
    const i32 fd = static_cast<i32>(syscall(SYS_memfd_create, "emusynepc", 0u));
#endif
    if (fd < 0) {
        perror("[pc-hostmmu] shared memory");
        return false;
    }
#if !defined(_WIN32)
    if (ftruncate(fd, static_cast<off_t>(backing_bytes)) != 0) {
        perror("[pc-hostmmu] size RAM/LFB");
        close_backing(fd);
        return false;
    }
#endif
    void *ram = map_memory(nullptr, g_ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ram == MAP_FAILED) {
        perror("[pc-hostmmu] map RAM");
        close_backing(fd);
        return false;
    }
    void *lfb = g_lfb_bytes ? map_memory(nullptr, g_lfb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     static_cast<u64>(g_lfb_file_offset)) : nullptr;
    if (lfb == MAP_FAILED) {
        perror("[pc-hostmmu] map LFB");
        unmap_memory(ram, g_ram_bytes);
        close_backing(fd);
        return false;
    }
    void *window_pool = reserve_window_pool();
    if (window_pool == MAP_FAILED) {
        perror("[pc-hostmmu] reserve windows");
        if (lfb) unmap_memory(lfb, g_lfb_bytes);
        unmap_memory(ram, g_ram_bytes);
        close_backing(fd);
        return false;
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    void *dispatch_aperture = nullptr;
    void *dispatch_slow_aperture = nullptr;
    void *dispatch_physical = nullptr;
    void *dispatch_fallback_page = nullptr;
    if (g_host_dispatch) {
        dispatch_aperture = map_memory(nullptr, HOST_DISPATCH_TOTAL_BYTES, PROT_NONE,
                                 MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        dispatch_slow_aperture = map_memory(nullptr, HOST_DISPATCH_APERTURE_BYTES, PROT_NONE,
                                      MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
#endif
#if defined(_WIN32)
        constexpr i32 dispatch_physical_flags = MAP_SHARED | MAP_NORESERVE;
#else
        constexpr i32 dispatch_physical_flags = MAP_SHARED;
#endif
        dispatch_physical = map_memory(nullptr, g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS,
                                 PROT_READ | PROT_WRITE,
                                 dispatch_physical_flags, fd, static_cast<u64>(g_dispatch_file_offset));
        dispatch_fallback_page = map_memory(nullptr,
                                      g_dispatch_fallback_bytes,
                                      PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                      static_cast<u64>(g_dispatch_fallback_file_offset));
        if (dispatch_aperture == MAP_FAILED ||
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            dispatch_slow_aperture == MAP_FAILED ||
#endif
            dispatch_physical == MAP_FAILED ||
            dispatch_fallback_page == MAP_FAILED) {
            perror("[pc-hostmmu] reserve/map host dispatch");
            if (dispatch_aperture && dispatch_aperture != MAP_FAILED)
                unmap_memory(dispatch_aperture, HOST_DISPATCH_TOTAL_BYTES);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if (dispatch_slow_aperture && dispatch_slow_aperture != MAP_FAILED)
                unmap_memory(dispatch_slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
#endif
            if (dispatch_physical && dispatch_physical != MAP_FAILED)
                unmap_memory(dispatch_physical,
                       g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS);
            if (dispatch_fallback_page && dispatch_fallback_page != MAP_FAILED)
                unmap_memory(dispatch_fallback_page,
                       g_dispatch_fallback_bytes);
            release_window_pool(window_pool);
            if (lfb) unmap_memory(lfb, g_lfb_bytes);
            unmap_memory(ram, g_ram_bytes);
            close_backing(fd);
            return false;
        }
    }
#endif
    auto *physical_page = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
    auto *pte_address = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
#else
    u32 *pte_address = nullptr;
#endif
    auto *mapped_linear_page = static_cast<u32 *>(malloc((1u << 20) * sizeof(u32)));
    auto *mapping_flags = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
    auto *translation_permissions = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
#else
    u8 *translation_permissions = nullptr;
#endif
    auto *listed_page = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    auto *context_table_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    auto *context_table_list = static_cast<u32 *>(malloc(ram_page_count() * sizeof(u32)));
    auto *cached_table_refs = static_cast<u16 *>(calloc(ram_page_count(), sizeof(u16)));
    auto *fetch_a_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
#endif
    if (!physical_page || !mapped_linear_page || !mapping_flags || !listed_page ||
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        !pte_address || !translation_permissions ||
#endif
        !context_table_page ||
        !context_table_list || !cached_table_refs || !fetch_a_page
        ) {
        free(fetch_a_page);
        free(cached_table_refs);
        free(context_table_list);
        free(context_table_page);
        free(listed_page);
        free(translation_permissions);
        free(mapping_flags);
        free(mapped_linear_page);
        free(pte_address);
        free(physical_page);
        release_window_pool(window_pool);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (g_host_dispatch) {
            unmap_memory(dispatch_aperture, HOST_DISPATCH_TOTAL_BYTES);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            unmap_memory(dispatch_slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
#endif
            unmap_memory(dispatch_physical,
                   g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS);
            unmap_memory(dispatch_fallback_page,
                   g_dispatch_fallback_bytes);
        }
#endif
        if (lfb) unmap_memory(lfb, g_lfb_bytes);
        unmap_memory(ram, g_ram_bytes);
        close_backing(fd);
        return false;
    }
    memcpy(ram, old_ram, ram_size);

    g_client = machine;
#if defined(PC_PARA_VIEWS)
    g_zero_view = X86::host_zero_base;
    g_zero_para = ~0u;
#endif
    g_machine = &g_client;
#if defined(PC_CODE_WRITE_PROFILE)
    g_code_fault_frame_current = {};
    g_code_fault_frames.clear();
    g_code_fault_frame_stamp.assign(ram_size >> 12, 0);
    g_code_fault_frame_epoch = 1;
#endif
    g_ram = static_cast<u8 *>(ram);
#if !defined(_WIN32)
    if (!g_window_reserver) {
        void *host = map_memory(nullptr, g_ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        g_host_ram = host == MAP_FAILED ? nullptr : static_cast<u8 *>(host);
    }
#endif
    g_lfb = static_cast<u8 *>(lfb);
    if (machine.attach_lfb) machine.attach_lfb(machine.board, g_lfb);
    g_window_pool = static_cast<u8 *>(window_pool);
#if defined(PC_PARA_VIEWS)
    g_read_window = g_write_window = g_window_pool + X86::host_mmu_para_view_offset(g_window_span, 0);
#elif defined(PC_CI_ONE_WINDOW)
    g_read_window = g_window_pool;
    g_write_window = g_window_pool;
#else
    g_read_window = g_window_pool;
    g_write_window = g_window_pool + g_window_span;
#endif
    g_physical_page = physical_page;
    g_pte_address = pte_address;
    g_mapped_linear_page = mapped_linear_page;
    g_mapping_flags = mapping_flags;
    g_translation_permissions = translation_permissions;
    g_listed_page = listed_page;
    g_cached_table_refs = cached_table_refs;
    g_fetch_a_page = fetch_a_page;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_fetch_a_dependents.clear();
    g_fetch_a_dependents.resize(ram_size >> 12);
#endif
    g_write_alias_possible.assign(ram_size >> 12, 0);
    g_write_log_protected.assign(ram_size >> 12, 0);
    g_write_log_written.assign(((ram_size >> 12) + 63) / 64, 0);
#if !defined(_WIN32)
    if (g_host_ram) {
        g_write_log_foreign = std::make_unique<std::atomic<u64>[]>(g_write_log_written.size());
        for (size_t w = 0; w < g_write_log_written.size(); ++w) g_write_log_foreign[w].store(0, std::memory_order_relaxed);
    }
    g_write_log_foreign_any.store(false);
    g_write_log_thread = 0;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_dispatch_physical = g_host_dispatch ? static_cast<u8 *>(dispatch_physical) : nullptr;
    g_dispatch_fallback_page =
        g_host_dispatch ? static_cast<u8 *>(dispatch_fallback_page) : nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    g_dispatch_slow_aperture =
        g_host_dispatch ? static_cast<u8 *>(dispatch_slow_aperture) : nullptr;
#endif
    for (u8 bank = 0; bank < HOST_DISPATCH_BANKS; bank++)
        store_dispatch_fallback(bank, nullptr);
    g_dispatch_generation = 1;
    g_dispatch_page_generation.assign((ram_size >> 12) * HOST_DISPATCH_BACKING_BANKS, 0);
#if defined(_WIN32)
    g_dispatch_chunk_committed.assign(
        (g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS + DISPATCH_COMMIT_CHUNK - 1) /
            DISPATCH_COMMIT_CHUNK, dispatch_chunk_reserved);
    g_dispatch_commit_reported = false;
#endif
    g_dispatch_linear_binding.assign((ram_size >> 12) * HOST_DISPATCH_BACKING_BANKS,
                                     DISPATCH_UNBOUND);
    g_dispatch_live_banks.assign(ram_size >> 12, 0u);
    g_dispatch_alias_live_pages.assign(ram_size >> 12, 0u);
    g_dispatch_code_write_quarantine.assign(ram_size >> 12, 0u);
    g_dispatch_published_slots.clear();
    g_dispatch_parked.clear();
    g_dispatch_fault_maps = g_dispatch_page_maps = 0;
    g_dispatch_publish_requests = 0;
    g_dispatch_publish_completions = 0;
    g_dispatch_slot_updates = 0;
    g_dispatch_same_target = 0;
    g_dispatch_invalidates = g_dispatch_alias_page_maps = 0;
    g_dispatch_explicit_invalidates = 0;
    g_dispatch_fetch_a_retires = 0;
    std::fill(std::begin(g_dispatch_code_invalidates), std::end(g_dispatch_code_invalidates), 0);
    g_dispatch_global_invalidates = g_dispatch_hard_resets = 0;
    g_dispatch_bank_invalidates = g_dispatch_bank_pages = g_dispatch_bank_slots = 0;
#endif
    g_mapped_linear_pages = 0;
    g_contexts.clear();
    auto *initial_context = new window_context();
    g_context_token_clock = 0;
    initial_context->token = next_context_token();
    initial_context->pool = g_window_pool;
    initial_context->read = g_read_window;
    initial_context->write = g_write_window;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    initial_context->dispatch =
        g_host_dispatch ? static_cast<u8 *>(dispatch_aperture) : nullptr;
#endif
    initial_context->physical_page = g_physical_page;
    initial_context->pte_address = g_pte_address;
    initial_context->mapped_linear_page = g_mapped_linear_page;
    initial_context->mapping_flags = g_mapping_flags;
    initial_context->translation_permissions = g_translation_permissions;
    initial_context->listed_page = g_listed_page;
    initial_context->table_page = context_table_page;
    initial_context->table_list = context_table_list;
    initial_context->last_use = 1;
    g_contexts.push_back(initial_context);
    g_current_context = initial_context;
    g_context_clock = 1;
    g_ram_fd = fd;
    g_read_maps = g_write_maps = g_flushes = g_flush_ranges = g_bails = 0;
    g_faults = g_map_calls = g_batched_pages = 0;
    g_invlpgs = 0;
    g_page_table_write_faults = g_internal_ad_releases = 0;
    g_fetch_a_watches = g_fetch_a_write_faults = 0;
    g_write_log_protections = g_write_log_stores = 0;
    g_context_switches = g_context_hits = g_context_misses = 0;
    g_context_directory_invalidations = g_context_table_invalidations = 0;
    g_context_mutation_invalidations = g_context_mutation_pages = 0;
    g_context_suffix_invalidations = 0;
    g_largest_batch = 0;
    memset(g_bail_kind, 0, sizeof g_bail_kind);
    memset(g_fault_outcome, 0, sizeof g_fault_outcome);
    memset(g_code_store, 0, sizeof g_code_store);
    memset(g_code_store_undescribed_op, 0, sizeof g_code_store_undescribed_op);
    memset(g_code_store_undescribed_origin, 0, sizeof g_code_store_undescribed_origin);
    g_string_runs = {};
    g_mprotect_fallbacks = g_code_revokes = 0;
    publish_context_token(g_current_context);
#if !defined(_WIN32)
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &g_old_segv);
    sigaction(SIGBUS, &action, &g_old_bus);
#endif
    if (console_diagnostics)
        fprintf(stderr,
            "[pc-hostmmu] read/write windows up: %p/%p (%llu GB each, contiguous 4 KiB pages), "
            "context cache, RAM backing %.0f MB, "
            "direct LFB backing %.0f MB"
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            ", host dispatch %s"
#endif
            "\n",
            g_read_window, g_write_window,
            static_cast<unsigned long long>(g_window_bytes >> 30),
            static_cast<f64>(g_ram_bytes) / 1048576.0,
            static_cast<f64>(g_lfb_bytes) / 1048576.0
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            , g_host_dispatch ? "on" : "off"
#endif
            );
    *ram_out = g_ram;
    *read_window_out = g_read_window;
    *write_window_out = g_write_window;
    *physical_page_out = g_physical_page;
    return true;
}

void print_counters() {
    if (!g_machine || !console_diagnostics) return;
    fprintf(stderr,
            "[pc-hostmmu] read-maps=%llu write-maps=%llu flushes=%llu ranges=%llu "
            "code-revokes=%llu mprotect-fallbacks=%llu software-block bails=%llu\n",
            static_cast<unsigned long long>(g_read_maps),
            static_cast<unsigned long long>(g_write_maps),
            static_cast<unsigned long long>(g_flushes),
            static_cast<unsigned long long>(g_flush_ranges),
            static_cast<unsigned long long>(g_code_revokes),
            static_cast<unsigned long long>(g_mprotect_fallbacks),
            static_cast<unsigned long long>(g_bails));
    fprintf(stderr,
            "[pc-hostmmu] faults=%llu map-syscalls=%llu prefetched-pages=%llu max-batch=%u invlpg=%llu\n",
            static_cast<unsigned long long>(g_faults),
            static_cast<unsigned long long>(g_map_calls),
            static_cast<unsigned long long>(g_batched_pages), g_largest_batch,
            static_cast<unsigned long long>(g_invlpgs));
    fprintf(stderr,
            "[pc-hostmmu-tables] pt-write-releases=%llu internal-ad-releases=%llu "
            "fetch-A-watches=%llu fetch-A-write-faults=%llu\n",
            static_cast<unsigned long long>(g_page_table_write_faults),
            static_cast<unsigned long long>(g_internal_ad_releases),
            static_cast<unsigned long long>(g_fetch_a_watches),
            static_cast<unsigned long long>(g_fetch_a_write_faults));
    if (g_write_log_protections)
        fprintf(stderr, "[pc-hostmmu-write-log] arms=%llu first-stores=%llu\n",
                static_cast<unsigned long long>(g_write_log_protections),
                static_cast<unsigned long long>(g_write_log_stores));
    fprintf(stderr,
            "[pc-hostmmu-context] contexts=%zu switches=%llu hits=%llu misses=%llu "
            "directory-invalidations=%llu idle-table-writes=%llu mutation-invalidations=%llu "
            "mutation-pages=%llu suffix-invalidations=%llu\n",
            g_contexts.size(), static_cast<unsigned long long>(g_context_switches),
            static_cast<unsigned long long>(g_context_hits),
            static_cast<unsigned long long>(g_context_misses),
            static_cast<unsigned long long>(g_context_directory_invalidations),
            static_cast<unsigned long long>(g_context_table_invalidations),
            static_cast<unsigned long long>(g_context_mutation_invalidations),
            static_cast<unsigned long long>(g_context_mutation_pages),
            static_cast<unsigned long long>(g_context_suffix_invalidations));
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if (g_host_dispatch)
        fprintf(stderr,
                "[pc-host-dispatch] requests=%llu "
                "completions=%llu slot-updates=%llu "
                "same-target=%llu page-maps=%llu fault-page-maps=%llu "
                "invalidates=%llu global-invalidates=%llu hard-resets=%llu "
                "bank-invalidates=%llu bank-pages=%llu bank-slots=%llu "
                "alias-page-maps=%llu explicit-invalidates=%llu "
                "code-invalidates=%llu/%llu/%llu/%llu fetch-a-retires=%llu fetch-a-parks=%llu fetch-a-unparks=%llu\n",
                static_cast<unsigned long long>(
                    g_dispatch_publish_requests),
                static_cast<unsigned long long>(
                    g_dispatch_publish_completions),
                static_cast<unsigned long long>(
                    g_dispatch_slot_updates),
                static_cast<unsigned long long>(
                    g_dispatch_same_target),
                static_cast<unsigned long long>(g_dispatch_page_maps),
                static_cast<unsigned long long>(g_dispatch_fault_maps),
                static_cast<unsigned long long>(g_dispatch_invalidates),
                static_cast<unsigned long long>(g_dispatch_global_invalidates),
                static_cast<unsigned long long>(g_dispatch_hard_resets),
                static_cast<unsigned long long>(g_dispatch_bank_invalidates),
                static_cast<unsigned long long>(g_dispatch_bank_pages),
                static_cast<unsigned long long>(g_dispatch_bank_slots),
                static_cast<unsigned long long>(g_dispatch_alias_page_maps),
                static_cast<unsigned long long>(g_dispatch_explicit_invalidates),
                static_cast<unsigned long long>(g_dispatch_code_invalidates[0]),
                static_cast<unsigned long long>(g_dispatch_code_invalidates[1]),
                static_cast<unsigned long long>(g_dispatch_code_invalidates[2]),
                static_cast<unsigned long long>(g_dispatch_code_invalidates[3]),
                static_cast<unsigned long long>(g_dispatch_fetch_a_retires),
                static_cast<unsigned long long>(g_dispatch_fetch_a_parks),
                static_cast<unsigned long long>(g_dispatch_fetch_a_unparks));
#endif
    fprintf(stderr,
            "[pc-hostmmu] bail-kind: translation=%llu physical-range=%llu legacy-hole=%llu "
            "code-page=%llu host-map=%llu segment-tail=%llu pending-ram=%llu\n",
            static_cast<unsigned long long>(g_bail_kind[0]),
            static_cast<unsigned long long>(g_bail_kind[1]),
            static_cast<unsigned long long>(g_bail_kind[2]),
            static_cast<unsigned long long>(g_bail_kind[3]),
            static_cast<unsigned long long>(g_bail_kind[4]),
            static_cast<unsigned long long>(g_bail_kind[5]),
            static_cast<unsigned long long>(g_bail_kind[6]));
    {
        u32 top[12]{};
        u8 top_write[12]{};
        u32 found{};
        for (u8 write = 0; write < 2; ++write)
            for (u32 granule = 0; granule < 0x10000; ++granule) {
                const u32 count = g_device_bails[write][granule];
                if (!count) continue;
                u32 at = found < 12 ? found++ : 12;
                while (at && g_device_bails[top_write[at - 1]][top[at - 1]] < count) {
                    if (at < 12) top[at] = top[at - 1], top_write[at] = top_write[at - 1];
                    --at;
                }
                if (at < 12) top[at] = granule, top_write[at] = write;
            }
        if (found) {
            fprintf(stderr, "[pc-hostmmu] device-bails:");
            for (u32 n = 0; n < found; ++n)
                fprintf(stderr, " %c%08x=%u", top_write[n] ? 'W' : 'R', top[n] << 16,
                        g_device_bails[top_write[n]][top[n]]);
            fprintf(stderr, "\n");
        }
    }
    fprintf(stderr, "[pc-hostmmu] pending-ram: alias-revokes=%llu write-revokes=%llu fault-settles=%llu\n",
            static_cast<unsigned long long>(g_pending_revokes),
            static_cast<unsigned long long>(g_pending_write_revokes),
            static_cast<unsigned long long>(g_pending_settles));
    fprintf(stderr,
            "[pc-hostmmu] fault-outcome: validation-redirect=%llu write-probe=%llu "
            "code-unchanged=%llu code-offsource-commit=%llu code-source=%llu "
            "map-read=%llu map-write=%llu code-string-release=%llu code-string-early=%llu\n",
            static_cast<unsigned long long>(g_fault_outcome[0]),
            static_cast<unsigned long long>(g_fault_outcome[1]),
            static_cast<unsigned long long>(g_fault_outcome[2]),
            static_cast<unsigned long long>(g_fault_outcome[3]),
            static_cast<unsigned long long>(g_fault_outcome[4]),
            static_cast<unsigned long long>(g_fault_outcome[5]),
            static_cast<unsigned long long>(g_fault_outcome[6]),
            static_cast<unsigned long long>(g_fault_outcome[7]),
            static_cast<unsigned long long>(g_fault_outcome[8]));
    fprintf(stderr,
            "[pc-hostmmu] code-store: unchanged=%llu released=%llu offsource=%llu source=%llu "
            "load=%llu undescribed=%llu",
            static_cast<unsigned long long>(g_code_store[0]),
            static_cast<unsigned long long>(g_code_store[1]),
            static_cast<unsigned long long>(g_code_store[2]),
            static_cast<unsigned long long>(g_code_store[3]),
            static_cast<unsigned long long>(g_code_store[5]),
            static_cast<unsigned long long>(g_code_store[4]));
    fprintf(stderr, " origin gen=%llu helper=%llu ci=%llu other=%llu",
            static_cast<unsigned long long>(g_code_store_undescribed_origin[0]),
            static_cast<unsigned long long>(g_code_store_undescribed_origin[1]),
            static_cast<unsigned long long>(g_code_store_undescribed_origin[2]),
            static_cast<unsigned long long>(g_code_store_undescribed_origin[3]));
    for (u32 op = 0; op < 0x200; op++)
        if (g_code_store_undescribed_op[op])
            fprintf(stderr, " %s%02x=%llu", op >= 0x100 ? "0f" : "", op & 0xffu,
                    static_cast<unsigned long long>(g_code_store_undescribed_op[op]));
    fprintf(stderr, "\n");
}

void teardown() {
    if (!g_machine) return;
    print_counters();
#if defined(PC_PARA_VIEWS)
    if (zero_active()) zero_flush();
    g_zero_view = false;
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    if (!g_code_fault_frames.empty()) {
        fprintf(stderr, "[pc-hostmmu-code-fault-frame] samples=%zu\n",
                g_code_fault_frames.size());
        const auto report = [&](const char *name, auto member) {
            std::vector<u64> sorted;
            sorted.reserve(g_code_fault_frames.size());
            u64 total = 0, maximum = 0, zero = 0;
            size_t max_frame = 0;
            for (size_t n = 0; n < g_code_fault_frames.size(); n++) {
                const u64 value = g_code_fault_frames[n].*member;
                sorted.push_back(value);
                total += value;
                zero += value == 0;
                if (value > maximum) { maximum = value; max_frame = n + 1; }
            }
            std::sort(sorted.begin(), sorted.end());
            const auto pct = [&](u32 p) { return sorted[((sorted.size() - 1) * p) / 100]; };
            fprintf(stderr,
                    "[pc-hostmmu-code-fault-frame] %-12s total=%llu mean=%.3f p50=%llu "
                    "p95=%llu p99=%llu max=%llu@frame%zu zero=%llu\n",
                    name, static_cast<unsigned long long>(total),
                    static_cast<f64>(total) / sorted.size(),
                    static_cast<unsigned long long>(pct(50)),
                    static_cast<unsigned long long>(pct(95)),
                    static_cast<unsigned long long>(pct(99)),
                    static_cast<unsigned long long>(maximum), max_frame,
                    static_cast<unsigned long long>(zero));
        };
        report("faults", &code_fault_frame_sample::faults);
        report("unique-pages", &code_fault_frame_sample::unique_pages);
        report("decoded-span", &code_fault_frame_sample::decoded_span);
        report("offspan", &code_fault_frame_sample::offspan);
    }
#endif
    publish_context_token(nullptr);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (g_machine)
        g_machine->context(g_machine->cpu, 0, 0, nullptr, nullptr);
#endif
#if !defined(_WIN32)
    sigaction(SIGSEGV, &g_old_segv, nullptr);
    sigaction(SIGBUS, &g_old_bus, nullptr);
#endif
    if (g_machine->attach_lfb) g_machine->attach_lfb(g_machine->board, nullptr);
    for (window_context *context : g_contexts) {
        release_window_pool(context->pool);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (context->dispatch) unmap_memory(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
#endif
        free(context->physical_page);
        free(context->pte_address);
        free(context->mapped_linear_page);
        free(context->mapping_flags);
        free(context->translation_permissions);
        free(context->listed_page);
        free(context->alias_head);
        free(context->alias_next);
        free(context->alias_prev);
        free(context->alias_listed);
        free(context->table_page);
        free(context->table_list);
        delete context;
    }
    g_contexts.clear();
    if (g_lfb) unmap_memory(g_lfb, g_lfb_bytes);
    unmap_memory(g_ram, g_ram_bytes);
    if (g_host_ram) unmap_memory(g_host_ram, g_ram_bytes);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if (g_dispatch_physical)
        unmap_memory(g_dispatch_physical, g_dispatch_bytes * HOST_DISPATCH_BACKING_BANKS);
    if (g_dispatch_fallback_page)
        unmap_memory(g_dispatch_fallback_page,
               g_dispatch_fallback_bytes);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (g_dispatch_slow_aperture)
        unmap_memory(g_dispatch_slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
#endif
#endif
    free(g_cached_table_refs);
    free(g_fetch_a_page);
    g_write_alias_possible.clear();
    g_write_log_protected.clear();
    g_write_log_written.clear();
#if !defined(_WIN32)
    g_write_log_foreign.reset();
    g_write_log_foreign_any.store(false);
    g_write_log_thread = 0;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_fetch_a_dependents.clear();
#endif
    close_backing(g_ram_fd);
    g_machine = nullptr;
    g_ram = g_host_ram = g_lfb = g_read_window = g_write_window = g_window_pool = nullptr;
    g_physical_page = nullptr;
    g_pte_address = nullptr;
    g_mapped_linear_page = nullptr;
    g_mapping_flags = g_listed_page = nullptr;
    g_translation_permissions = nullptr;
    g_cached_table_refs = nullptr;
    g_fetch_a_page = nullptr;
    g_current_context = nullptr;
    g_mapped_linear_pages = 0;
    g_ram_bytes = g_lfb_bytes = g_lfb_file_offset = 0;
    g_window_bytes = g_window_span = g_window_pool_bytes = 0;
    g_window_leading_guard = 0;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    g_dispatch_physical = g_dispatch_fallback_page = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    g_dispatch_slow_aperture = nullptr;
#endif
    for (u8 bank = 0; bank < HOST_DISPATCH_BANKS; bank++)
        store_dispatch_fallback(bank, nullptr);
    g_dispatch_file_offset = g_dispatch_bytes = g_dispatch_fallback_file_offset = 0;
    g_dispatch_page_generation.clear();
#if defined(_WIN32)
    if (!g_dispatch_chunk_committed.empty() && console_diagnostics)
        std::fprintf(stderr, "[pc-hostmmu] dispatch banks %llu MiB: %llu MiB committed on use\n",
                     static_cast<unsigned long long>(g_dispatch_chunk_committed.size() *
                                                     (DISPATCH_COMMIT_CHUNK >> 20)),
                     static_cast<unsigned long long>(std::count(g_dispatch_chunk_committed.begin(),
                                                                g_dispatch_chunk_committed.end(), dispatch_chunk_committed) *
                                                     (DISPATCH_COMMIT_CHUNK >> 20)));
    g_dispatch_chunk_committed.clear();
#endif
    g_dispatch_linear_binding.clear();
    g_dispatch_live_banks.clear();
    g_dispatch_alias_live_pages.clear();
    g_dispatch_code_write_quarantine.clear();
    g_dispatch_published_slots.clear();
    g_dispatch_parked.clear();
    g_dispatch_fallback_bytes = 0;
    g_host_dispatch = false;
#endif
    g_ram_fd = -1;
}
