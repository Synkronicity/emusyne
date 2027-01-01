bool install_mapping_backend(const mapping_backend &backend) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.machine || g_backing.backend.map || !backend.backing || !backend.window ||
        !backend.map || !backend.protect || !backend.unmap ||
        (VCPUS == 1 ? vcpu().mapped_linear_pages : vcpu().current ? vcpu().current->mapped_linear_pages : 0))
        return false;
    for (auto *context : g_context_set.all) {
        if (context->mapped_linear_pages) return false;
        if (!context->dispatch_pages.empty()) return false;
    }
    if (!backend.backing(backend.opaque, g_backing.ram_fd, 0, g_backing.ram, g_backing.ram_bytes) ||
        (g_backing.lfb_bytes && !backend.backing(backend.opaque, g_backing.ram_fd, g_backing.lfb_file_offset, g_backing.lfb, g_backing.lfb_bytes)))
        return false;
    if (g_dispatch.enabled &&
        (!backend.backing(backend.opaque, g_backing.ram_fd, g_dispatch.file_offset,
                          g_dispatch.physical, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS) ||
         !backend.backing(backend.opaque, g_backing.ram_fd, g_dispatch.fallback_file_offset,
                          g_dispatch.fallback_page, g_dispatch.fallback_bytes)))
        return false;
    if (g_dispatch.slow_aperture &&
        !backend.window(backend.opaque, g_dispatch.slow_aperture, HOST_DISPATCH_APERTURE_BYTES))
        return false;
    for (auto *context : g_context_set.all) {
        if (!backend.window(backend.opaque, context->pool - g_geometry.window_leading_guard,
                            g_geometry.window_pool_bytes + g_geometry.window_leading_guard)) return false;
        if (context->dispatch &&
            !backend.window(backend.opaque, context->dispatch, HOST_DISPATCH_TOTAL_BYTES)) return false;
    }
    g_backing.backend = backend;
    return true;
}

void remove_mapping_backend() { [[maybe_unused]] const layer_guard held_layer; g_backing.backend = {}; }

bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out,
           u8 **read_window_out, u8 **write_window_out, u32 **physical_page_out) {
    [[maybe_unused]] const layer_guard held_layer;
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
    g_geometry.window_bytes = u64{1} << LINEAR_BITS;
    g_geometry.window_span = g_geometry.window_bytes + host_page_size;
    g_geometry.window_pool_bytes = policy_pool_bytes(g_geometry.window_span);
    if (WINDOW_LEADING_GUARD) g_geometry.window_leading_guard = host_page_size;
    g_dispatch.file_offset = g_backing.ram_bytes + g_backing.lfb_bytes;
    g_dispatch.bytes = static_cast<u64>(ram_size) << SLOT_SHIFT;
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
#if defined(__linux__)
    // Linux gives shared memory 2 MB pages only where they are asked for. In a VM a TLB miss walks the host's tables at every
    // step of the guest's: with RAM and the dispatch cells on 4 KB pages, Rise of the Tomb Raider on the Steam Deck took 3%
    // more of its main thread's cycles a picture.
    (void)::madvise(ram, g_backing.ram_bytes, MADV_HUGEPAGE);
    if (g_dispatch.enabled) (void)::madvise(dispatch_physical, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS, MADV_HUGEPAGE);
#endif
    auto *physical_page = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    auto *mapped_linear_page = static_cast<u32 *>(malloc(LINEAR_PAGES * sizeof(u32)));
    auto *mapping_flags = static_cast<u8 *>(calloc(LINEAR_PAGES, sizeof(u8)));
    auto *listed_page = static_cast<u8 *>(calloc(LINEAR_PAGES, sizeof(u8)));
    auto *initial_context = new window_context();
    // Its alias lists too, as every later context's (allocate_context): it is reused for other keys once the contexts run
    // out, and a revoke by physical page finds its mappings only by them.
    initial_context->alias_head = static_cast<u32 *>(calloc(ram_size >> 12, sizeof(u32)));
    initial_context->alias_next = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    initial_context->alias_prev = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    initial_context->alias_listed = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    const bool policy_arrays = policy_setup_arrays(*initial_context);
    if (!physical_page || !mapped_linear_page || !mapping_flags || !listed_page || !policy_arrays || !initial_context->alias_head ||
        !initial_context->alias_next || !initial_context->alias_prev || !initial_context->alias_listed) {
        policy_setup_failed(*initial_context);
        free(initial_context->alias_head);
        free(initial_context->alias_next);
        free(initial_context->alias_prev);
        free(initial_context->alias_listed);
        delete initial_context;
        free(listed_page);
        free(mapping_flags);
        free(mapped_linear_page);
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
    // No old RAM: the new backing is already zeroed, and a copy would only commit every page.
    if (old_ram) memcpy(ram, old_ram, ram_size);

    g_backing.bound_client = machine;
    g_backing.machine = &g_backing.bound_client;
    g_backing.ram = static_cast<u8 *>(ram);
#if !defined(_WIN32)
    if (!g_backing.window_reserver) {
        void *host = map_memory(nullptr, g_backing.ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        g_backing.host_ram = host == MAP_FAILED ? nullptr : static_cast<u8 *>(host);
#if defined(__linux__)
        if (g_backing.host_ram) (void)::madvise(host, g_backing.ram_bytes, MADV_HUGEPAGE);
#endif
    }
#endif
    g_backing.lfb = static_cast<u8 *>(lfb);
    policy_lfb_attached(g_backing.lfb);
    vcpu().window_pool = static_cast<u8 *>(window_pool);
    vcpu().read_window = vcpu().write_window = vcpu().window_pool + policy_first_view(g_geometry.window_span);
    vcpu().physical_page = physical_page;
    vcpu().mapped_linear_page = mapped_linear_page;
    vcpu().mapping_flags = mapping_flags;
    vcpu().listed_page = listed_page;
    vcpu().alias_head = initial_context->alias_head;
    vcpu().alias_next = initial_context->alias_next;
    vcpu().alias_prev = initial_context->alias_prev;
    vcpu().alias_listed = initial_context->alias_listed;
    g_context_set.write_alias_possible.assign(ram_size >> 12, 0);
    g_write_log.protected_page.assign(ram_size >> 12, 0);
    g_backing.protection.reasons.assign(ram_size >> 12, 0);
    g_write_log.written.assign(((ram_size >> 12) + 63) / 64, 0);
    for (auto *bits : {&g_write_log.wanted, &g_write_log.arming, &g_write_log.in_effect}) bits->assign(g_write_log.written.size(), 0);
    g_write_log.wanted_any = false;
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
    std::fill(std::begin(g_counters.dispatch_code_invalidates), std::end(g_counters.dispatch_code_invalidates), 0);
    g_counters.dispatch_global_invalidates = g_counters.dispatch_hard_resets = 0;
    g_counters.dispatch_bank_invalidates = g_counters.dispatch_bank_pages = g_counters.dispatch_bank_slots = 0;
    vcpu().mapped_linear_pages = 0;
    g_context_set.all.clear();
    g_context_set.token_clock = 0;
    initial_context->token = next_context_token();
    initial_context->pool = vcpu().window_pool;
    initial_context->read = vcpu().read_window;
    initial_context->write = vcpu().write_window;
    initial_context->dispatch =
        g_dispatch.enabled ? static_cast<u8 *>(dispatch_aperture) : nullptr;
    initial_context->physical_page = vcpu().physical_page;
    initial_context->mapped_linear_page = vcpu().mapped_linear_page;
    initial_context->mapping_flags = vcpu().mapping_flags;
    initial_context->listed_page = vcpu().listed_page;
    initial_context->last_use = 1;
    g_context_set.all.push_back(initial_context);
    vcpu().current = initial_context;
    g_context_set.clock = 1;
    g_backing.ram_fd = fd;
    g_counters.read_maps = g_counters.write_maps = g_counters.flush_ranges = 0;
    g_counters.faults = g_counters.map_calls = g_counters.batched_pages = 0;
    g_counters.invlpgs = 0;
    g_counters.write_log_protections = g_counters.write_log_stores = 0;
    g_counters.largest_batch = 0;
    g_counters.mprotect_fallbacks = g_counters.code_revokes = 0;
    policy_setup_done(*initial_context);
    publish_context_token(vcpu().current);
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
            vcpu().read_window, vcpu().write_window,
            static_cast<unsigned long long>(g_geometry.window_bytes >> 30),
            static_cast<f64>(g_backing.ram_bytes) / 1048576.0,
            static_cast<f64>(g_backing.lfb_bytes) / 1048576.0
            , g_dispatch.enabled ? "on" : "off"
            );
    *ram_out = g_backing.ram;
    *read_window_out = vcpu().read_window;
    *write_window_out = vcpu().write_window;
    *physical_page_out = vcpu().physical_page;
    return true;
}

void teardown() {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.machine) return;
    policy_teardown_begin();
    publish_context_token(nullptr);
    if (g_backing.machine)
        policy_context_published(0, 0, nullptr, nullptr);
#if !defined(_WIN32)
    sigaction(SIGSEGV, &g_fault_hooks.old_segv, nullptr);
    sigaction(SIGBUS, &g_fault_hooks.old_bus, nullptr);
#endif
    policy_lfb_attached(nullptr);
    for (window_context *context : g_context_set.all) {
        release_window_pool(context->pool);
        if (context->dispatch) release_memory(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
        free(context->physical_page);
        free(context->mapped_linear_page);
        free(context->mapping_flags);
        free(context->listed_page);
        free(context->alias_head);
        free(context->alias_next);
        free(context->alias_prev);
        free(context->alias_listed);
        policy_free_arrays(*context);
        delete context;
    }
    g_context_set.all.clear();
    if (g_backing.lfb) release_memory(g_backing.lfb, g_backing.lfb_bytes);
    release_memory(g_backing.ram, g_backing.ram_bytes);
    if (g_backing.host_ram) release_memory(g_backing.host_ram, g_backing.ram_bytes);
    if (g_dispatch.physical)
        release_memory(g_dispatch.physical, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS);
    if (g_dispatch.fallback_page)
        release_memory(g_dispatch.fallback_page,
               g_dispatch.fallback_bytes);
    if (g_dispatch.slow_aperture)
        release_memory(g_dispatch.slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
    policy_teardown_end();
    g_context_set.write_alias_possible.clear();
    g_write_log.protected_page.clear();
    for (auto *bits : {&g_write_log.wanted, &g_write_log.arming, &g_write_log.in_effect}) bits->clear();
    g_write_log.wanted_any = false;
    g_backing.protection.reasons.clear();
    g_write_log.written.clear();
#if !defined(_WIN32)
    g_write_log.foreign.reset();
    g_write_log.foreign_any.store(false);
    g_write_log.thread = 0;
#endif
    close_backing(g_backing.ram_fd);
    g_backing.machine = nullptr;
    g_backing.ram = g_backing.host_ram = g_backing.lfb = nullptr;
    // Every vCPU's record, not only the calling thread's (vcpu()): each points into the contexts
    // freed above. Left set, a vCPU's next select_context for the same key (the next machine's
    // first, at boot) found its freed `current` and handed out its dispatch aperture (the Xbox
    // 360's second game in one GUI session: an unowned fault, 2026-12-10).
    for (vcpu_state &state : g_vcpus) state = vcpu_state{};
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
