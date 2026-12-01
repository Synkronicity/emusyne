bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out,
           u8 **read_window_out, u8 **write_window_out, u32 **physical_page_out) {
    if (g_backing.machine) return false;
#if defined(_WIN32)
    if (!g_backing.window_reserver) {
        std::fprintf(stderr, "[pc-hostmmu] Windows PC execution requires the resident WHP backend\n");
        return false;
    }
    const long host_page_size = win32::page_size();
#else
    const long host_page_size = sysconf(_SC_PAGESIZE);
#endif
    if (host_page_size < 4096 || (host_page_size & (host_page_size - 1))) return false;
    if (host_page_size != 4096 && !g_backing.window_reserver) {
        std::fprintf(stderr, "[pc-hostmmu] 4 KiB process pages required; use EL1 on Apple Silicon\n");
        return false;
    }
    if ((ram_size & (host_page_size - 1)) || (machine.lfb_bytes & (host_page_size - 1)))
        return false;
    g_dispatch.enabled = machine.host_dispatch;
    g_dispatch.fallback_bytes = (4096 * HOST_DISPATCH_FALLBACK_PAGES + host_page_size - 1) &
                                ~(static_cast<size_t>(host_page_size) - 1);
    g_backing.ram_bytes = ram_size;
    g_backing.lfb_bytes = machine.lfb_bytes;
    g_backing.lfb_file_offset = g_backing.ram_bytes;
    g_geometry.window_bytes = 0x1'0000'0000ull;
    g_geometry.window_span = g_geometry.window_bytes + host_page_size;
#if defined(PC_PARA_VIEWS)
    g_geometry.window_pool_bytes = X86::host_mmu_pool_bytes(g_geometry.window_span);
#else
    g_geometry.window_pool_bytes = g_geometry.window_span;
#endif
#if defined(EMUSYNE_X64_PARA)
    g_geometry.window_leading_guard = host_page_size;
#endif
    g_dispatch.file_offset = g_backing.ram_bytes + g_backing.lfb_bytes;
    g_dispatch.bytes = static_cast<u64>(ram_size) * sizeof(void *);
    g_dispatch.fallback_file_offset = g_dispatch.file_offset +
        g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS;

    const u64 backing_bytes = g_backing.ram_bytes + g_backing.lfb_bytes
        + (g_dispatch.enabled ? g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS +
                                 g_dispatch.fallback_bytes : 0)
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
    void *ram = map_memory(nullptr, g_backing.ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ram == MAP_FAILED) {
        perror("[pc-hostmmu] map RAM");
        close_backing(fd);
        return false;
    }
    void *lfb = g_backing.lfb_bytes ? map_memory(nullptr, g_backing.lfb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     static_cast<u64>(g_backing.lfb_file_offset)) : nullptr;
    if (lfb == MAP_FAILED) {
        perror("[pc-hostmmu] map LFB");
        unmap_memory(ram, g_backing.ram_bytes);
        close_backing(fd);
        return false;
    }
    void *window_pool = reserve_window_pool();
    if (window_pool == MAP_FAILED) {
        perror("[pc-hostmmu] reserve windows");
        if (lfb) unmap_memory(lfb, g_backing.lfb_bytes);
        unmap_memory(ram, g_backing.ram_bytes);
        close_backing(fd);
        return false;
    }
    void *dispatch_aperture = nullptr;
    void *dispatch_slow_aperture = nullptr;
    void *dispatch_physical = nullptr;
    void *dispatch_fallback_page = nullptr;
    if (g_dispatch.enabled) {
        dispatch_aperture = map_memory(nullptr, HOST_DISPATCH_TOTAL_BYTES, PROT_NONE,
                                 MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        dispatch_slow_aperture = map_memory(nullptr, HOST_DISPATCH_APERTURE_BYTES, PROT_NONE,
                                      MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
#if defined(_WIN32)
        constexpr i32 dispatch_physical_flags = MAP_SHARED | MAP_NORESERVE;
#else
        constexpr i32 dispatch_physical_flags = MAP_SHARED;
#endif
        dispatch_physical = map_memory(nullptr, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS,
                                 PROT_READ | PROT_WRITE,
                                 dispatch_physical_flags, fd, static_cast<u64>(g_dispatch.file_offset));
        dispatch_fallback_page = map_memory(nullptr,
                                      g_dispatch.fallback_bytes,
                                      PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                      static_cast<u64>(g_dispatch.fallback_file_offset));
        if (dispatch_aperture == MAP_FAILED ||
            dispatch_slow_aperture == MAP_FAILED ||
            dispatch_physical == MAP_FAILED ||
            dispatch_fallback_page == MAP_FAILED) {
            perror("[pc-hostmmu] reserve/map host dispatch");
            if (dispatch_aperture && dispatch_aperture != MAP_FAILED)
                unmap_memory(dispatch_aperture, HOST_DISPATCH_TOTAL_BYTES);
            if (dispatch_slow_aperture && dispatch_slow_aperture != MAP_FAILED)
                unmap_memory(dispatch_slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
            if (dispatch_physical && dispatch_physical != MAP_FAILED)
                unmap_memory(dispatch_physical,
                       g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS);
            if (dispatch_fallback_page && dispatch_fallback_page != MAP_FAILED)
                unmap_memory(dispatch_fallback_page,
                       g_dispatch.fallback_bytes);
            release_window_pool(window_pool);
            if (lfb) unmap_memory(lfb, g_backing.lfb_bytes);
            unmap_memory(ram, g_backing.ram_bytes);
            close_backing(fd);
            return false;
        }
    }
    auto *physical_page = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    auto *pte_address = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    auto *mapped_linear_page = static_cast<u32 *>(malloc((1u << 20) * sizeof(u32)));
    auto *mapping_flags = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    auto *translation_permissions = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    auto *listed_page = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    auto *context_table_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    auto *context_table_list = static_cast<u32 *>(malloc(ram_page_count() * sizeof(u32)));
    auto *cached_table_refs = static_cast<u16 *>(calloc(ram_page_count(), sizeof(u16)));
    auto *fetch_a_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    if (!physical_page || !mapped_linear_page || !mapping_flags || !listed_page ||
        !pte_address || !translation_permissions ||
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
        if (g_dispatch.enabled) {
            unmap_memory(dispatch_aperture, HOST_DISPATCH_TOTAL_BYTES);
            unmap_memory(dispatch_slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
            unmap_memory(dispatch_physical,
                   g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS);
            unmap_memory(dispatch_fallback_page,
                   g_dispatch.fallback_bytes);
        }
        if (lfb) unmap_memory(lfb, g_backing.lfb_bytes);
        unmap_memory(ram, g_backing.ram_bytes);
        close_backing(fd);
        return false;
    }
    memcpy(ram, old_ram, ram_size);

    g_backing.bound_client = machine;
#if defined(PC_PARA_VIEWS)
    g_geometry.zero_view = X86::host_zero_base;
    g_geometry.zero_para = ~0u;
#endif
    g_backing.machine = &g_backing.bound_client;
#if defined(PC_CODE_WRITE_PROFILE)
    g_code_fault_frame_current = {};
    g_code_fault_frames.clear();
    g_code_fault_frame_stamp.assign(ram_size >> 12, 0);
    g_code_fault_frame_epoch = 1;
#endif
    g_backing.ram = static_cast<u8 *>(ram);
#if !defined(_WIN32)
    if (!g_backing.window_reserver) {
        void *host = map_memory(nullptr, g_backing.ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        g_backing.host_ram = host == MAP_FAILED ? nullptr : static_cast<u8 *>(host);
    }
#endif
    g_backing.lfb = static_cast<u8 *>(lfb);
    if (machine.attach_lfb) machine.attach_lfb(machine.board, g_backing.lfb);
    g_context_set.window_pool = static_cast<u8 *>(window_pool);
#if defined(PC_PARA_VIEWS)
    g_context_set.read_window = g_context_set.write_window = g_context_set.window_pool + X86::host_mmu_para_view_offset(g_geometry.window_span, 0);
#else
    g_context_set.read_window = g_context_set.window_pool;
    g_context_set.write_window = g_context_set.window_pool;
#endif
    g_context_set.physical_page = physical_page;
    g_context_set.pte_address = pte_address;
    g_context_set.mapped_linear_page = mapped_linear_page;
    g_context_set.mapping_flags = mapping_flags;
    g_context_set.translation_permissions = translation_permissions;
    g_context_set.listed_page = listed_page;
    g_tables.cached_table_refs = cached_table_refs;
    g_fetch_a.page = fetch_a_page;
    g_fetch_a.dependents.clear();
    g_fetch_a.dependents.resize(ram_size >> 12);
    g_context_set.write_alias_possible.assign(ram_size >> 12, 0);
    g_write_log.protected_page.assign(ram_size >> 12, 0);
    g_backing.protection.reasons.assign(ram_size >> 12, 0);
    g_write_log.written.assign(((ram_size >> 12) + 63) / 64, 0);
#if !defined(_WIN32)
    if (g_backing.host_ram) {
        g_write_log.foreign = std::make_unique<std::atomic<u64>[]>(g_write_log.written.size());
        for (size_t w = 0; w < g_write_log.written.size(); ++w) g_write_log.foreign[w].store(0, std::memory_order_relaxed);
    }
    g_write_log.foreign_any.store(false);
    g_write_log.thread = 0;
#endif
    g_dispatch.physical = g_dispatch.enabled ? static_cast<u8 *>(dispatch_physical) : nullptr;
    g_dispatch.fallback_page =
        g_dispatch.enabled ? static_cast<u8 *>(dispatch_fallback_page) : nullptr;
    g_dispatch.slow_aperture =
        g_dispatch.enabled ? static_cast<u8 *>(dispatch_slow_aperture) : nullptr;
    for (u8 bank = 0; bank < HOST_DISPATCH_BANKS; bank++)
        store_dispatch_fallback(bank, nullptr);
    g_dispatch.generation = 1;
    g_dispatch.page_generation.assign((ram_size >> 12) * HOST_DISPATCH_BACKING_BANKS, 0);
#if defined(_WIN32)
    g_dispatch.chunk_committed.assign(
        (g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS + DISPATCH_COMMIT_CHUNK - 1) /
            DISPATCH_COMMIT_CHUNK, dispatch_chunk_reserved);
    g_dispatch.commit_reported = false;
#endif
    g_dispatch.linear_binding.assign((ram_size >> 12) * HOST_DISPATCH_BACKING_BANKS,
                                     DISPATCH_UNBOUND);
    g_dispatch.live_banks.assign(ram_size >> 12, 0u);
    g_dispatch.alias_live_pages.assign(ram_size >> 12, 0u);
    g_dispatch.code_write_quarantine.assign(ram_size >> 12, 0u);
    g_dispatch.published_slots.clear();
    g_dispatch.parked.clear();
    g_counters.dispatch_fault_maps = g_counters.dispatch_page_maps = 0;
    g_counters.dispatch_publish_requests = 0;
    g_counters.dispatch_publish_completions = 0;
    g_counters.dispatch_slot_updates = 0;
    g_counters.dispatch_same_target = 0;
    g_counters.dispatch_invalidates = g_counters.dispatch_alias_page_maps = 0;
    g_counters.dispatch_explicit_invalidates = 0;
    g_counters.dispatch_fetch_a_retires = 0;
    std::fill(std::begin(g_counters.dispatch_code_invalidates), std::end(g_counters.dispatch_code_invalidates), 0);
    g_counters.dispatch_global_invalidates = g_counters.dispatch_hard_resets = 0;
    g_counters.dispatch_bank_invalidates = g_counters.dispatch_bank_pages = g_counters.dispatch_bank_slots = 0;
    g_context_set.mapped_linear_pages = 0;
    g_context_set.all.clear();
    auto *initial_context = new window_context();
    g_context_set.token_clock = 0;
    initial_context->token = next_context_token();
    initial_context->pool = g_context_set.window_pool;
    initial_context->read = g_context_set.read_window;
    initial_context->write = g_context_set.write_window;
    initial_context->dispatch =
        g_dispatch.enabled ? static_cast<u8 *>(dispatch_aperture) : nullptr;
    initial_context->physical_page = g_context_set.physical_page;
    initial_context->pte_address = g_context_set.pte_address;
    initial_context->mapped_linear_page = g_context_set.mapped_linear_page;
    initial_context->mapping_flags = g_context_set.mapping_flags;
    initial_context->translation_permissions = g_context_set.translation_permissions;
    initial_context->listed_page = g_context_set.listed_page;
    initial_context->table_page = context_table_page;
    initial_context->table_list = context_table_list;
    initial_context->last_use = 1;
    g_context_set.all.push_back(initial_context);
    g_context_set.current = initial_context;
    g_context_set.clock = 1;
    g_backing.ram_fd = fd;
    g_counters.read_maps = g_counters.write_maps = g_counters.flushes = g_counters.flush_ranges = g_counters.bails = 0;
    g_counters.faults = g_counters.map_calls = g_counters.batched_pages = 0;
    g_counters.invlpgs = 0;
    g_counters.page_table_write_faults = g_counters.internal_ad_releases = 0;
    g_counters.fetch_a_watches = g_counters.fetch_a_write_faults = 0;
    g_counters.write_log_protections = g_counters.write_log_stores = 0;
    g_counters.context_switches = g_counters.context_hits = g_counters.context_misses = 0;
    g_counters.context_directory_invalidations = g_counters.context_table_invalidations = 0;
    g_counters.context_mutation_invalidations = g_counters.context_mutation_pages = 0;
    g_counters.context_suffix_invalidations = 0;
    g_counters.largest_batch = 0;
    memset(g_counters.bail_kinds, 0, sizeof g_counters.bail_kinds);
    memset(g_counters.fault_outcomes, 0, sizeof g_counters.fault_outcomes);
    memset(g_counters.code_stores, 0, sizeof g_counters.code_stores);
    memset(g_counters.code_store_undescribed_op, 0, sizeof g_counters.code_store_undescribed_op);
    memset(g_counters.code_store_undescribed_origin, 0, sizeof g_counters.code_store_undescribed_origin);
    g_string_runs = {};
    g_counters.mprotect_fallbacks = g_counters.code_revokes = 0;
    publish_context_token(g_context_set.current);
#if !defined(_WIN32)
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &g_fault_hooks.old_segv);
    sigaction(SIGBUS, &action, &g_fault_hooks.old_bus);
#endif
    if (console_diagnostics)
        fprintf(stderr,
            "[pc-hostmmu] read/write windows up: %p/%p (%llu GB each, contiguous 4 KiB pages), "
            "context cache, RAM backing %.0f MB, "
            "direct LFB backing %.0f MB"
            ", host dispatch %s"
            "\n",
            g_context_set.read_window, g_context_set.write_window,
            static_cast<unsigned long long>(g_geometry.window_bytes >> 30),
            static_cast<f64>(g_backing.ram_bytes) / 1048576.0,
            static_cast<f64>(g_backing.lfb_bytes) / 1048576.0
            , g_dispatch.enabled ? "on" : "off"
            );
    *ram_out = g_backing.ram;
    *read_window_out = g_context_set.read_window;
    *write_window_out = g_context_set.write_window;
    *physical_page_out = g_context_set.physical_page;
    return true;
}

void print_counters() {
    if (!g_backing.machine || !console_diagnostics) return;
    fprintf(stderr,
            "[pc-hostmmu] read-maps=%llu write-maps=%llu flushes=%llu ranges=%llu "
            "code-revokes=%llu mprotect-fallbacks=%llu software-block bails=%llu\n",
            static_cast<unsigned long long>(g_counters.read_maps),
            static_cast<unsigned long long>(g_counters.write_maps),
            static_cast<unsigned long long>(g_counters.flushes),
            static_cast<unsigned long long>(g_counters.flush_ranges),
            static_cast<unsigned long long>(g_counters.code_revokes),
            static_cast<unsigned long long>(g_counters.mprotect_fallbacks),
            static_cast<unsigned long long>(g_counters.bails));
    fprintf(stderr,
            "[pc-hostmmu] faults=%llu map-syscalls=%llu prefetched-pages=%llu max-batch=%u invlpg=%llu\n",
            static_cast<unsigned long long>(g_counters.faults),
            static_cast<unsigned long long>(g_counters.map_calls),
            static_cast<unsigned long long>(g_counters.batched_pages), g_counters.largest_batch,
            static_cast<unsigned long long>(g_counters.invlpgs));
    fprintf(stderr,
            "[pc-hostmmu-tables] pt-write-releases=%llu internal-ad-releases=%llu "
            "fetch-A-watches=%llu fetch-A-write-faults=%llu\n",
            static_cast<unsigned long long>(g_counters.page_table_write_faults),
            static_cast<unsigned long long>(g_counters.internal_ad_releases),
            static_cast<unsigned long long>(g_counters.fetch_a_watches),
            static_cast<unsigned long long>(g_counters.fetch_a_write_faults));
    if (g_counters.write_log_protections)
        fprintf(stderr, "[pc-hostmmu-write-log] arms=%llu first-stores=%llu\n",
                static_cast<unsigned long long>(g_counters.write_log_protections),
                static_cast<unsigned long long>(g_counters.write_log_stores));
    fprintf(stderr,
            "[pc-hostmmu-context] contexts=%zu switches=%llu hits=%llu misses=%llu "
            "directory-invalidations=%llu idle-table-writes=%llu mutation-invalidations=%llu "
            "mutation-pages=%llu suffix-invalidations=%llu\n",
            g_context_set.all.size(), static_cast<unsigned long long>(g_counters.context_switches),
            static_cast<unsigned long long>(g_counters.context_hits),
            static_cast<unsigned long long>(g_counters.context_misses),
            static_cast<unsigned long long>(g_counters.context_directory_invalidations),
            static_cast<unsigned long long>(g_counters.context_table_invalidations),
            static_cast<unsigned long long>(g_counters.context_mutation_invalidations),
            static_cast<unsigned long long>(g_counters.context_mutation_pages),
            static_cast<unsigned long long>(g_counters.context_suffix_invalidations));
    if (g_dispatch.enabled)
        fprintf(stderr,
                "[pc-host-dispatch] requests=%llu "
                "completions=%llu slot-updates=%llu "
                "same-target=%llu page-maps=%llu fault-page-maps=%llu "
                "invalidates=%llu global-invalidates=%llu hard-resets=%llu "
                "bank-invalidates=%llu bank-pages=%llu bank-slots=%llu "
                "alias-page-maps=%llu explicit-invalidates=%llu "
                "code-invalidates=%llu/%llu/%llu/%llu fetch-a-retires=%llu fetch-a-parks=%llu fetch-a-unparks=%llu\n",
                static_cast<unsigned long long>(
                    g_counters.dispatch_publish_requests),
                static_cast<unsigned long long>(
                    g_counters.dispatch_publish_completions),
                static_cast<unsigned long long>(
                    g_counters.dispatch_slot_updates),
                static_cast<unsigned long long>(
                    g_counters.dispatch_same_target),
                static_cast<unsigned long long>(g_counters.dispatch_page_maps),
                static_cast<unsigned long long>(g_counters.dispatch_fault_maps),
                static_cast<unsigned long long>(g_counters.dispatch_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_global_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_hard_resets),
                static_cast<unsigned long long>(g_counters.dispatch_bank_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_bank_pages),
                static_cast<unsigned long long>(g_counters.dispatch_bank_slots),
                static_cast<unsigned long long>(g_counters.dispatch_alias_page_maps),
                static_cast<unsigned long long>(g_counters.dispatch_explicit_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[0]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[1]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[2]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[3]),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_retires),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_parks),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_unparks));
    fprintf(stderr,
            "[pc-hostmmu] bail-kind: translation=%llu physical-range=%llu legacy-hole=%llu "
            "code-page=%llu host-map=%llu segment-tail=%llu pending-ram=%llu\n",
            static_cast<unsigned long long>(g_counters.bail_kinds[0]),
            static_cast<unsigned long long>(g_counters.bail_kinds[1]),
            static_cast<unsigned long long>(g_counters.bail_kinds[2]),
            static_cast<unsigned long long>(g_counters.bail_kinds[3]),
            static_cast<unsigned long long>(g_counters.bail_kinds[4]),
            static_cast<unsigned long long>(g_counters.bail_kinds[5]),
            static_cast<unsigned long long>(g_counters.bail_kinds[6]));
    {
        u32 top[12]{};
        u8 top_write[12]{};
        u32 found{};
        for (u8 write = 0; write < 2; ++write)
            for (u32 granule = 0; granule < 0x10000; ++granule) {
                const u32 count = g_counters.device_bails[write][granule];
                if (!count) continue;
                u32 at = found < 12 ? found++ : 12;
                while (at && g_counters.device_bails[top_write[at - 1]][top[at - 1]] < count) {
                    if (at < 12) top[at] = top[at - 1], top_write[at] = top_write[at - 1];
                    --at;
                }
                if (at < 12) top[at] = granule, top_write[at] = write;
            }
        if (found) {
            fprintf(stderr, "[pc-hostmmu] device-bails:");
            for (u32 n = 0; n < found; ++n)
                fprintf(stderr, " %c%08x=%u", top_write[n] ? 'W' : 'R', top[n] << 16,
                        g_counters.device_bails[top_write[n]][top[n]]);
            fprintf(stderr, "\n");
        }
    }
    fprintf(stderr, "[pc-hostmmu] pending-ram: alias-revokes=%llu write-revokes=%llu fault-settles=%llu\n",
            static_cast<unsigned long long>(g_counters.pending_revokes),
            static_cast<unsigned long long>(g_counters.pending_write_revokes),
            static_cast<unsigned long long>(g_counters.pending_settles));
    fprintf(stderr,
            "[pc-hostmmu] fault-outcome: validation-redirect=%llu write-probe=%llu "
            "code-unchanged=%llu code-offsource-commit=%llu code-source=%llu "
            "map-read=%llu map-write=%llu code-string-release=%llu code-string-early=%llu\n",
            static_cast<unsigned long long>(g_counters.fault_outcomes[0]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[1]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[2]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[3]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[4]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[5]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[6]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[7]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[8]));
    fprintf(stderr,
            "[pc-hostmmu] code-store: unchanged=%llu released=%llu offsource=%llu source=%llu "
            "load=%llu undescribed=%llu",
            static_cast<unsigned long long>(g_counters.code_stores[0]),
            static_cast<unsigned long long>(g_counters.code_stores[1]),
            static_cast<unsigned long long>(g_counters.code_stores[2]),
            static_cast<unsigned long long>(g_counters.code_stores[3]),
            static_cast<unsigned long long>(g_counters.code_stores[5]),
            static_cast<unsigned long long>(g_counters.code_stores[4]));
    fprintf(stderr, " origin gen=%llu helper=%llu ci=%llu other=%llu",
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[0]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[1]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[2]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[3]));
    for (u32 op = 0; op < 0x200; op++)
        if (g_counters.code_store_undescribed_op[op])
            fprintf(stderr, " %s%02x=%llu", op >= 0x100 ? "0f" : "", op & 0xffu,
                    static_cast<unsigned long long>(g_counters.code_store_undescribed_op[op]));
    fprintf(stderr, "\n");
}

void teardown() {
    if (!g_backing.machine) return;
    print_counters();
#if defined(PC_PARA_VIEWS)
    if (zero_active()) zero_flush();
    g_geometry.zero_view = false;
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
    if (g_backing.machine)
        g_backing.machine->context(g_backing.machine->cpu, 0, 0, nullptr, nullptr);
#if !defined(_WIN32)
    sigaction(SIGSEGV, &g_fault_hooks.old_segv, nullptr);
    sigaction(SIGBUS, &g_fault_hooks.old_bus, nullptr);
#endif
    if (g_backing.machine->attach_lfb) g_backing.machine->attach_lfb(g_backing.machine->board, nullptr);
    for (window_context *context : g_context_set.all) {
        release_window_pool(context->pool);
        if (context->dispatch) unmap_memory(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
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
    g_context_set.all.clear();
    if (g_backing.lfb) unmap_memory(g_backing.lfb, g_backing.lfb_bytes);
    unmap_memory(g_backing.ram, g_backing.ram_bytes);
    if (g_backing.host_ram) unmap_memory(g_backing.host_ram, g_backing.ram_bytes);
    if (g_dispatch.physical)
        unmap_memory(g_dispatch.physical, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS);
    if (g_dispatch.fallback_page)
        unmap_memory(g_dispatch.fallback_page,
               g_dispatch.fallback_bytes);
    if (g_dispatch.slow_aperture)
        unmap_memory(g_dispatch.slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
    free(g_tables.cached_table_refs);
    free(g_fetch_a.page);
    g_context_set.write_alias_possible.clear();
    g_write_log.protected_page.clear();
    g_backing.protection.reasons.clear();
    g_write_log.written.clear();
#if !defined(_WIN32)
    g_write_log.foreign.reset();
    g_write_log.foreign_any.store(false);
    g_write_log.thread = 0;
#endif
    g_fetch_a.dependents.clear();
    close_backing(g_backing.ram_fd);
    g_backing.machine = nullptr;
    g_backing.ram = g_backing.host_ram = g_backing.lfb = g_context_set.read_window = g_context_set.write_window = g_context_set.window_pool = nullptr;
    g_context_set.physical_page = nullptr;
    g_context_set.pte_address = nullptr;
    g_context_set.mapped_linear_page = nullptr;
    g_context_set.mapping_flags = g_context_set.listed_page = nullptr;
    g_context_set.translation_permissions = nullptr;
    g_tables.cached_table_refs = nullptr;
    g_fetch_a.page = nullptr;
    g_context_set.current = nullptr;
    g_context_set.mapped_linear_pages = 0;
    g_backing.ram_bytes = g_backing.lfb_bytes = g_backing.lfb_file_offset = 0;
    g_geometry.window_bytes = g_geometry.window_span = g_geometry.window_pool_bytes = 0;
    g_geometry.window_leading_guard = 0;
    g_dispatch.physical = g_dispatch.fallback_page = nullptr;
    g_dispatch.slow_aperture = nullptr;
    for (u8 bank = 0; bank < HOST_DISPATCH_BANKS; bank++)
        store_dispatch_fallback(bank, nullptr);
    g_dispatch.file_offset = g_dispatch.bytes = g_dispatch.fallback_file_offset = 0;
    g_dispatch.page_generation.clear();
#if defined(_WIN32)
    if (!g_dispatch.chunk_committed.empty() && console_diagnostics)
        std::fprintf(stderr, "[pc-hostmmu] dispatch banks %llu MiB: %llu MiB committed on use\n",
                     static_cast<unsigned long long>(g_dispatch.chunk_committed.size() *
                                                     (DISPATCH_COMMIT_CHUNK >> 20)),
                     static_cast<unsigned long long>(std::count(g_dispatch.chunk_committed.begin(),
                                                                g_dispatch.chunk_committed.end(), dispatch_chunk_committed) *
                                                     (DISPATCH_COMMIT_CHUNK >> 20)));
    g_dispatch.chunk_committed.clear();
#endif
    g_dispatch.linear_binding.clear();
    g_dispatch.live_banks.clear();
    g_dispatch.alias_live_pages.clear();
    g_dispatch.code_write_quarantine.clear();
    g_dispatch.published_slots.clear();
    g_dispatch.parked.clear();
    g_dispatch.fallback_bytes = 0;
    g_dispatch.enabled = false;
    g_backing.ram_fd = -1;
}
