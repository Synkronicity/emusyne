static u32 ram_page_count();

static void sync_current_context() {
    if (g_current_context)
        g_current_context->mapped_linear_pages = g_mapped_linear_pages;
}

static void activate_context(window_context *context) {
    if (!context) return;
    if (context == g_current_context) {
        publish_context_token(context);
        return;
    }
    sync_current_context();
    g_current_context = context;
    g_window_pool = context->pool;
    g_read_window = context->read;
    g_write_window = context->write;
    g_physical_page = context->physical_page;
    g_pte_address = context->pte_address;
    g_mapped_linear_page = context->mapped_linear_page;
    g_mapping_flags = context->mapping_flags;
    g_translation_permissions = context->translation_permissions;
    g_listed_page = context->listed_page;
    g_alias_head = context->alias_head;
    g_alias_next = context->alias_next;
    g_alias_prev = context->alias_prev;
    g_alias_listed = context->alias_listed;
    g_mapped_linear_pages = context->mapped_linear_pages;
    context->last_use = ++g_context_clock;
    if (!g_machine) return;
#if defined(PC_PARA_VIEWS)
    if (zero_active()) {
        zero_flush();
        g_zero_para = current_para_view();
    }
#endif
    if (g_machine->board_windows)
        g_machine->board_windows(g_machine->board, g_read_window, g_write_window, g_physical_page);
    g_machine->windows(g_machine->cpu, g_read_window, g_write_window, g_physical_page,
                       g_mapping_flags, g_pte_address, g_translation_permissions,
                       WINDOW_VIEWS > 2 ? g_window_span : 0);
    publish_context_token(context);
}

static window_context *allocate_context(u64 key) {
    if (g_contexts.size() >= 64) return nullptr;
    void *pool = reserve_window_pool();
    if (pool == MAP_FAILED) return nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    void *dispatch = nullptr;
    if (g_host_dispatch) {
        dispatch = map_memory(nullptr, HOST_DISPATCH_TOTAL_BYTES, PROT_NONE,
                        MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (dispatch == MAP_FAILED) {
            release_window_pool(pool);
            return nullptr;
        }
    }
#endif
    auto *context = new window_context();
    context->key = key;
    context->token = next_context_token();
    context->pool = static_cast<u8 *>(pool);
#if defined(PC_PARA_VIEWS)
    context->read = context->write = context->pool + X86::host_mmu_para_view_offset(g_window_span, 0);
#elif defined(PC_CI_ONE_WINDOW)
    context->read = context->pool;
    context->write = context->pool;
#else
    context->read = context->pool;
    context->write = context->pool + g_window_span;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    context->dispatch = g_host_dispatch ? static_cast<u8 *>(dispatch) : nullptr;
#endif
    context->physical_page = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
    context->pte_address = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
#endif
    context->mapped_linear_page = static_cast<u32 *>(malloc((1u << 20) * sizeof(u32)));
    context->mapping_flags = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
    context->translation_permissions = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
#endif
    context->listed_page = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    context->table_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    context->alias_head = static_cast<u32 *>(calloc(ram_page_count(), sizeof(u32)));
    context->alias_next = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    context->alias_prev = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    context->alias_listed = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    context->table_list = static_cast<u32 *>(malloc(ram_page_count() * sizeof(u32)));
    if (!context->physical_page || !context->mapped_linear_page || !context->mapping_flags ||
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        !context->pte_address || !context->translation_permissions ||
#endif
        !context->listed_page || !context->table_page || !context->table_list ||
        !context->alias_head || !context->alias_next || !context->alias_prev || !context->alias_listed) {
        free(context->table_list);
        free(context->table_page);
        free(context->listed_page);
        free(context->alias_head);
        free(context->alias_next);
        free(context->alias_prev);
        free(context->alias_listed);
        free(context->translation_permissions);
        free(context->mapping_flags);
        free(context->mapped_linear_page);
        free(context->pte_address);
        free(context->physical_page);
        release_window_pool(context->pool);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (context->dispatch) unmap_memory(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
#endif
        delete context;
        return nullptr;
    }
    g_contexts.push_back(context);
    return context;
}

static u32 ram_page_count() {
    return static_cast<u32>(g_ram_bytes >> 12);
}

static void untrack_context_tables(window_context *context) {
    if (!context || !g_cached_table_refs) return;
    for (u32 n = 0; n < context->table_pages; n++) {
        const u32 page = context->table_list[n];
        context->table_page[page] = 0;
        if (g_cached_table_refs[page] && --g_cached_table_refs[page] == 0 &&
            (!g_fetch_a_page || !g_fetch_a_page[page]) && !write_log_protected_page(page))
            (void)protect_memory(g_ram + (static_cast<u64>(page) << 12),
                           static_cast<size_t>(1) << 12,
                           PROT_READ | PROT_WRITE);
    }
    context->table_pages = 0;
}

static void untrack_context_table(window_context *context, u32 page) {
    if (!context || !g_cached_table_refs || page >= ram_page_count() ||
        !context->table_page[page])
        return;
    context->table_page[page] = 0;
    for (u32 n = 0; n < context->table_pages; n++) {
        if (context->table_list[n] != page) continue;
        context->table_list[n] = context->table_list[--context->table_pages];
        break;
    }
    if (g_cached_table_refs[page]) --g_cached_table_refs[page];
    if (!g_cached_table_refs[page] && (!g_fetch_a_page || !g_fetch_a_page[page]) &&
        !write_log_protected_page(page))
        (void)protect_memory(g_ram + (static_cast<u64>(page) << 12),
                       static_cast<size_t>(1) << 12,
                       PROT_READ | PROT_WRITE);
}

static void invalidate_context(window_context *context) {
    if (!context) return;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 watched_page = X86::mmu_watch::config().page;
    if (watched_page < (1u << 20) && context->mapping_flags[watched_page])
        X86::mmu_watch::note("context-revoke", watched_page << 12,
            (context->physical_page[watched_page] - 1) << 12, 0,
            context->pte_address ? context->pte_address[watched_page] : 0,
            context->translation_permissions ? context->translation_permissions[watched_page] : 0,
            context->mapping_flags[watched_page], g_machine->ticks(g_machine->cpu),
            g_machine->eip(g_machine->cpu), false);
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if (context->dispatch) {
        for (const auto &[key, physical_page] : context->dispatch_pages) {
            revoke(context->dispatch +
                       static_cast<u64>(dispatch_key_bank(key)) *
                           HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(dispatch_key_linear(key)) *
                           HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
        }
        context->dispatch_pages.clear();
        clear_dispatch_alias_pages(context);
        context->dispatch_fetch_table.clear();
        context->unknown_fetch_tables = false;
        context->fetch_regions.fill({});
    }
#endif
    detail::protection_runs(context->mapped_linear_page, context->mapped_linear_pages,
                            context->mapping_flags,
        [&](u64 first, u64 count, u8 flags) {
            const u64 offset = first << 12;
            const size_t length = static_cast<size_t>(count << 12);
            revoke_views(context->pool, offset, length, flags);
        }, ALL_VIEWS | write_probe_alias);
    for (u32 n = 0; n < context->mapped_linear_pages; n++) {
        const u32 page = context->mapped_linear_page[n];
        __atomic_store_n(&context->physical_page[page], 0, __ATOMIC_RELEASE);
        context->mapping_flags[page] = 0;
        if (context->translation_permissions) context->translation_permissions[page] = 0;
        context->listed_page[page] = 0;
    }
    context->mapped_linear_pages = 0;
    context->regions.fill({});
    context->token = next_context_token();
    if (context == g_current_context) {
        g_mapped_linear_pages = 0;
        publish_context_token(context);
    }
    untrack_context_tables(context);
    context->mutated_tables.clear();
}

// CR3 after page-table writes: a real TLB drops every entry, but only translations walked through a
// written table can differ on the next walk. Win9x writes PTEs between nearly every CR3 load.
static void retire_mutated_tables(window_context *context) {
    static std::vector<u8> written;
    const u32 pages = ram_page_count();
    if (written.size() < pages) written.assign(pages, 0);
    if (context->mutated_tables.empty()) {
        invalidate_context(context);
        return;
    }
    for (const u32 table : context->mutated_tables)
        if (table < pages) written[table] = 1;
    u32 kept = 0;
    for (u32 n = 0; n < context->mapped_linear_pages; n++) {
        const u32 linear_page = context->mapped_linear_page[n];
        const u32 table = context->pte_address[linear_page] >> 12;
        if (!(context->translation_permissions[linear_page] & 0x80u) || table >= pages ||
            !written[table]) {
            context->mapped_linear_page[kept++] = linear_page;
            continue;
        }
        const u8 flags = context->mapping_flags[linear_page];
        if (flags)
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                         static_cast<size_t>(1) << 12, flags);
        __atomic_store_n(&context->physical_page[linear_page], 0, __ATOMIC_RELEASE);
        context->mapping_flags[linear_page] = 0;
        context->translation_permissions[linear_page] = 0;
        context->listed_page[linear_page] = 0;
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if (context->dispatch) {
        const auto stale = [&](u32 linear_page) {
            if (context->translation_permissions[linear_page] & 0x80u) {
                const u32 table = context->pte_address[linear_page] >> 12;
                return table >= pages || written[table];
            }
            const auto found = context->dispatch_fetch_table.find(linear_page);
            if (found == context->dispatch_fetch_table.end()) return true;
            if (found->second < pages && !written[found->second]) return false;
            context->dispatch_fetch_table.erase(found);
            return true;
        };
        for (auto it = context->dispatch_pages.begin(); it != context->dispatch_pages.end();) {
            const u32 linear_page = dispatch_key_linear(it->first);
            if (!stale(linear_page)) { ++it; continue; }
            revoke(context->dispatch + static_cast<u64>(dispatch_key_bank(it->first)) *
                       HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(linear_page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
            erase_dispatch_alias_page(context, it->first);
            it = context->dispatch_pages.erase(it);
        }
        for (auto it = context->dispatch_alias_pages.begin(); it != context->dispatch_alias_pages.end();) {
            if (!stale(dispatch_key_linear(it->first))) { ++it; continue; }
            clear_dispatch_alias_publications(it->second);
            it = context->dispatch_alias_pages.erase(it);
        }
        for (auto &[linear, dependencies] : g_suffix_linear) {
            i32 linear_stale = -1;
            for (auto *dependency : dependencies) {
                if (dependency->context != context || !dependency->proof ||
                    dependency->proof->context != context->dispatch)
                    continue;
                if (linear_stale < 0) linear_stale = stale(linear);
                if (!linear_stale) break;
                dependency->invalidate();
                g_context_suffix_invalidations++;
            }
        }
    }
#endif
    for (const u32 table : context->mutated_tables)
        if (table < pages) written[table] = 0;
    context->mutated_tables.clear();
    context->mapped_linear_pages = kept;
    if (context == g_current_context) g_mapped_linear_pages = kept;
    context->token = next_context_token();
    if (context == g_current_context) publish_context_token(context);
}

static bool invalidate_table_dependents(u32 page) {
    if (!g_cached_table_refs || page >= ram_page_count() ||
        !g_cached_table_refs[page]) return false;
    for (window_context *context : g_contexts) {
        if (!context->table_page[page]) continue;
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        if (context == g_current_context) {
            // A guest PTE/PDE store does not evict real Pentium TLB entries.
            for (u32 region = 0; region < 1024; ++region) {
              if (!region_names(context->regions[region], page)) continue;
              for (u32 linear_page = region << 10; linear_page < (region + 1) << 10; ++linear_page) {
                const u8 flags = context->mapping_flags[linear_page];
                if (!flags || !(context->translation_permissions[linear_page] & 0x80u) ||
                    (context->pte_address[linear_page] >> 12) != page)
                    continue;
                const bool live = g_machine->translation_live(g_machine->cpu, linear_page << 12, page << 12);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                X86::mmu_watch::note(live ? "pte-keep" : "pte-prune",
                    linear_page << 12, (context->physical_page[linear_page] - 1) << 12,
                    0, context->pte_address[linear_page],
                    context->translation_permissions[linear_page], flags,
                    g_machine->ticks(g_machine->cpu), g_machine->eip(g_machine->cpu), false);
#endif
                if (live) continue;
                const u64 offset = static_cast<u64>(linear_page) << 12;
                revoke_views(context->pool, offset, static_cast<size_t>(1) << 12, flags);
                context->mapping_flags[linear_page] = 0;
                context->translation_permissions[linear_page] = 0;
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
              }
            }
        } else {
            g_context_table_invalidations++;
        }
        untrack_context_table(context, page);
        context->page_tables_mutated = true;
        if (std::find(context->mutated_tables.begin(), context->mutated_tables.end(), page) ==
            context->mutated_tables.end())
            context->mutated_tables.push_back(page);
#else
        invalidate_context(context);
        g_context_table_invalidations++;
#endif
    }
    return true;
}
