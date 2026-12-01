static void *reserve_window_pool() {
    void *allocation = map_memory(nullptr, g_geometry.window_pool_bytes + g_geometry.window_leading_guard,
                               PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return allocation == MAP_FAILED ? allocation : static_cast<u8 *>(allocation) + g_geometry.window_leading_guard;
}

static void release_window_pool(void *pool) {
    unmap_memory(static_cast<u8 *>(pool) - g_geometry.window_leading_guard,
                 g_geometry.window_pool_bytes + g_geometry.window_leading_guard);
}

static bool write_alias_possible(u32 page) {
    return page >= g_context_set.write_alias_possible.size() || g_context_set.write_alias_possible[page];
}

static void write_aliases_revoked(u32 page) {
    if (page < g_context_set.write_alias_possible.size()) g_context_set.write_alias_possible[page] = 0;
}

static u32 next_context_token() {
    if (++g_context_set.token_clock == 0) ++g_context_set.token_clock;
    return g_context_set.token_clock;
}

static void publish_context_token(window_context *context) {
    if (!g_backing.machine) return;
    u8 *dispatch{}, *slow{};
    dispatch = g_dispatch.enabled && context ? context->dispatch : nullptr;
    slow = g_dispatch.enabled ? g_dispatch.slow_aperture : nullptr;
    policy_context_published(context ? context->token : 0, context ? context->key : 0, dispatch, slow);
}

static void revoke_views(u8 *pool, u64 offset, size_t length, u8 flags) {
    if (policy_revoke_views(pool, offset, length, flags)) return;
    if (flags & 1) revoke(pool + offset, length);
    else if ((flags & WRITE_VIEWS) && protect_memory(pool + offset, length, PROT_READ)) std::abort();
}

static u32 ram_page_count();

static void sync_current_context() {
    if (g_context_set.current)
        g_context_set.current->mapped_linear_pages = g_context_set.mapped_linear_pages;
}

static void activate_context(window_context *context) {
    if (!context) return;
    if (context == g_context_set.current) {
        publish_context_token(context);
        return;
    }
    sync_current_context();
    g_context_set.current = context;
    g_context_set.window_pool = context->pool;
    g_context_set.read_window = context->read;
    g_context_set.write_window = context->write;
    g_context_set.physical_page = context->physical_page;
    g_context_set.mapped_linear_page = context->mapped_linear_page;
    g_context_set.mapping_flags = context->mapping_flags;
    g_context_set.listed_page = context->listed_page;
    g_context_set.alias_head = context->alias_head;
    g_context_set.alias_next = context->alias_next;
    g_context_set.alias_prev = context->alias_prev;
    g_context_set.alias_listed = context->alias_listed;
    g_context_set.mapped_linear_pages = context->mapped_linear_pages;
    policy_context_activated(context);
    context->last_use = ++g_context_set.clock;
    if (!g_backing.machine) return;
    policy_windows_published();
    publish_context_token(context);
}

static window_context *allocate_context(u64 key) {
    if (g_context_set.all.size() >= 64) return nullptr;
    void *pool = reserve_window_pool();
    if (pool == MAP_FAILED) return nullptr;
    void *dispatch = nullptr;
    if (g_dispatch.enabled) {
        dispatch = map_memory(nullptr, HOST_DISPATCH_TOTAL_BYTES, PROT_NONE,
                        MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (dispatch == MAP_FAILED) {
            release_window_pool(pool);
            return nullptr;
        }
    }
    auto *context = new window_context();
    context->key = key;
    context->token = next_context_token();
    context->pool = static_cast<u8 *>(pool);
    context->read = context->write = context->pool + policy_first_view(g_geometry.window_span);
    context->dispatch = g_dispatch.enabled ? static_cast<u8 *>(dispatch) : nullptr;
    context->physical_page = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    context->mapped_linear_page = static_cast<u32 *>(malloc(LINEAR_PAGES * sizeof(u32)));
    context->mapping_flags = static_cast<u8 *>(calloc(LINEAR_PAGES, sizeof(u8)));
    context->listed_page = static_cast<u8 *>(calloc(LINEAR_PAGES, sizeof(u8)));
    context->alias_head = static_cast<u32 *>(calloc(ram_page_count(), sizeof(u32)));
    context->alias_next = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    context->alias_prev = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    context->alias_listed = static_cast<u32 *>(calloc(LINEAR_PAGES, sizeof(u32)));
    const bool policy_arrays = policy_allocate_arrays(*context);
    if (!policy_arrays || !context->physical_page || !context->mapped_linear_page || !context->mapping_flags ||
        !context->listed_page ||
        !context->alias_head || !context->alias_next || !context->alias_prev || !context->alias_listed) {
        policy_free_arrays(*context);
        free(context->listed_page);
        free(context->alias_head);
        free(context->alias_next);
        free(context->alias_prev);
        free(context->alias_listed);
        free(context->mapping_flags);
        free(context->mapped_linear_page);
        free(context->physical_page);
        release_window_pool(context->pool);
        if (context->dispatch) unmap_memory(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
        delete context;
        return nullptr;
    }
    g_context_set.all.push_back(context);
    return context;
}

static u32 ram_page_count() {
    return static_cast<u32>(g_backing.ram_bytes >> 12);
}

static void invalidate_context(window_context *context) {
    if (!context) return;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    policy_context_dropping(context);
#endif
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
        policy_dispatch_dropped(context);
    }
    host_memory::protection_runs(context->mapped_linear_page, context->mapped_linear_pages,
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
        policy_page_cleared(context, page);
        context->listed_page[page] = 0;
    }
    context->mapped_linear_pages = 0;
    policy_mappings_dropped(context);
    context->token = next_context_token();
    if (context == g_context_set.current) {
        g_context_set.mapped_linear_pages = 0;
        publish_context_token(context);
    }
    policy_context_dropped(context);
}

static void revoke_linear_view(window_context *context, u32 page) {
    if (auto found = g_dispatch.suffix_linear.find(page); found != g_dispatch.suffix_linear.end())
        for (auto *dependency : found->second)
            if (dependency->context == context) dependency->invalidate();
    const u8 flags = context->mapping_flags[page];
    const u64 offset = static_cast<u64>(page) << 12;
    const size_t length = static_cast<size_t>(1) << 12;
    if (g_dispatch.enabled && context && context->dispatch) {
        for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
            revoke(context->dispatch +
                       static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
            const u32 key = dispatch_linear_key(bank, page);
            context->dispatch_pages.erase(key);
            erase_dispatch_alias_page(context, key);
        }
        policy_dispatch_page_dropped(context, page);
    }
    revoke_views(context->pool, offset, length, flags);
    if (flags) g_counters.flush_ranges++;
    context->mapping_flags[page] = 0;
    policy_page_cleared(context, page);
    __atomic_store_n(&context->physical_page[page], 0, __ATOMIC_RELEASE);
}

void revoke_pending_ram(u32 begin, u32 end, const std::vector<u64> &pages, const std::vector<u64> *write_only) {
    if (!g_context_set.window_pool || end <= begin) return;
    const u32 first = begin >> 12, last = std::min<u32>((end - 1) >> 12, ram_page_count() - 1);
    if (first > last) return;
    if (write_only)
        for (u32 w = first >> 6; w <= last >> 6 && w < write_only->size(); ++w) {
            u64 bits = (*write_only)[w];
            if (w == first >> 6) bits &= ~static_cast<u64>(0) << (first & 63);
            if (w == last >> 6 && (last & 63) != 63) bits &= (static_cast<u64>(1) << ((last & 63) + 1)) - 1;
            for (; bits; bits &= bits - 1) {
                const u32 page = w * 64 + static_cast<u32>(__builtin_ctzll(bits));
                if (write_alias_possible(page)) g_counters.pending_write_revokes++;
                revoke_write_aliases(page);
            }
        }
    const auto each_page = [&](auto &&revoke_page) {
        for (u32 w = first >> 6; w <= last >> 6; ++w) {
            u64 bits = pages.empty() ? ~static_cast<u64>(0) : w < pages.size() ? pages[w] : 0;
            if (w == first >> 6) bits &= ~static_cast<u64>(0) << (first & 63);
            if (w == last >> 6 && (last & 63) != 63) bits &= (static_cast<u64>(1) << ((last & 63) + 1)) - 1;
            for (; bits; bits &= bits - 1) revoke_page(w * 64 + static_cast<u32>(__builtin_ctzll(bits)));
        }
    };
    for (window_context *context : g_context_set.all) {
        if (!context->alias_head) continue;
        each_page([&](u32 page) {
            u32 l = context->alias_head[page];
            if (!l) return;
            context->alias_head[page] = 0;
            while (l) {
                const u32 linear = l - 1;
                l = context->alias_next[linear];
                if (context->alias_listed[linear] == page + 1) context->alias_listed[linear] = 0;
                if (__atomic_load_n(&context->physical_page[linear], __ATOMIC_ACQUIRE) == page + 1 &&
                    context->mapping_flags[linear]) {
                    revoke_linear_view(context, linear);
                    g_counters.pending_revokes++;
                }
            }
        });
    }
}

void note_pending_settle() { g_counters.pending_settles++; }

void invalidate(u32 linear) {
    if (!g_context_set.window_pool) return;
    g_counters.invlpgs++;
    const u32 page = linear >> 12;
    const auto invalidate_view = [&](window_context *context) { revoke_linear_view(context, page); };
    if (!g_context_set.current) return;
    const u64 space = g_context_set.current->key & CONTEXT_SPACE_MASK;
    for (window_context *context : g_context_set.all)
        if (context == g_context_set.current || ((context->key & CONTEXT_SPACE_MASK) == space))
            invalidate_view(context);
}

bool context_cache_active() {
    return g_context_set.current != nullptr;
}

void protect_code_page(u32 physical_page) {
    policy_code_page_protecting(physical_page);
    if (!g_context_set.window_pool || !g_context_set.mapped_linear_page || !write_alias_possible(physical_page)) return;
    for (window_context *context : g_context_set.all) {
        if (context == g_context_set.current) sync_current_context();
        const bool listed = context->alias_head != nullptr && physical_page < ram_page_count();
        u32 next = listed ? context->alias_head[physical_page] : 0;
        for (u32 n = 0; listed ? next != 0 : n < context->mapped_linear_pages; n++) {
            u32 linear_page;
            if (listed) {
                linear_page = next - 1;
                next = context->alias_next[linear_page];
            } else {
                linear_page = context->mapped_linear_page[n];
            }
            const u32 mapped = __atomic_load_n(&context->physical_page[linear_page],
                                               __ATOMIC_ACQUIRE);
            if (mapped != physical_page + 1 ||
                !(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                         static_cast<size_t>(1) << 12,
                         context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
            context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
            if (!context->mapping_flags[linear_page]) {
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
                policy_page_cleared(context, linear_page);
            }
            g_counters.code_revokes++;
        }
    }
    write_aliases_revoked(physical_page);
    return;
}

static void revoke_write_aliases(u32 page) {
    if (!write_alias_possible(page)) return;
    for (window_context *context : g_context_set.all) {
        if (context == g_context_set.current) sync_current_context();
        const bool listed = context->alias_head != nullptr;
        u32 next = listed ? context->alias_head[page] : 0;
        for (u32 n = 0; listed ? next != 0 : n < context->mapped_linear_pages; n++) {
            u32 linear_page;
            if (listed) {
                linear_page = next - 1;
                next = context->alias_next[linear_page];
            } else {
                linear_page = context->mapped_linear_page[n];
            }
            if (!(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
            const u32 mapped = __atomic_load_n(&context->physical_page[linear_page],
                                               __ATOMIC_ACQUIRE);
            if (mapped != page + 1) continue;
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                             static_cast<size_t>(1) << 12, context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
            context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
            if (!context->mapping_flags[linear_page]) {
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
                policy_page_cleared(context, linear_page);
            }
        }
    }
    write_aliases_revoked(page);
}

static void publish_mapped_page(u32 linear_page, u32 mapped_physical_page, u8 alias,
                                u8 replaced = 0) {
    if (g_dispatch.enabled && g_context_set.current && g_context_set.current->dispatch) {
        const u32 old_physical =
            __atomic_load_n(&g_context_set.physical_page[linear_page], __ATOMIC_ACQUIRE);
        if (old_physical && old_physical != mapped_physical_page + 1) {
            for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
                revoke(g_context_set.current->dispatch +
                           static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                           static_cast<u64>(linear_page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                       HOST_DISPATCH_GUEST_PAGE_BYTES);
                const u32 key = dispatch_linear_key(bank, linear_page);
                g_context_set.current->dispatch_pages.erase(key);
                erase_dispatch_alias_page(g_context_set.current, key);
            }
        }
    }
    if (!g_context_set.listed_page[linear_page]) {
        g_context_set.mapped_linear_page[g_context_set.mapped_linear_pages++] = linear_page;
        g_context_set.listed_page[linear_page] = 1;
    }
    policy_page_mapped(linear_page);
    if (g_context_set.alias_head && mapped_physical_page < ram_page_count() &&
        g_context_set.alias_listed[linear_page] != mapped_physical_page + 1) {
        if (const u32 old = g_context_set.alias_listed[linear_page]) {
            const u32 next = g_context_set.alias_next[linear_page], prev = g_context_set.alias_prev[linear_page];
            if (prev) g_context_set.alias_next[prev - 1] = next;
            else g_context_set.alias_head[old - 1] = next;
            if (next) g_context_set.alias_prev[next - 1] = prev;
        }
        const u32 head = g_context_set.alias_head[mapped_physical_page];
        g_context_set.alias_next[linear_page] = head;
        g_context_set.alias_prev[linear_page] = 0;
        if (head) g_context_set.alias_prev[head - 1] = linear_page + 1;
        g_context_set.alias_head[mapped_physical_page] = linear_page + 1;
        g_context_set.alias_listed[linear_page] = mapped_physical_page + 1;
    }
#if defined(PC_MEMORY_TIMING)
    g_counters.pressure_new_live_maps +=
        !(g_context_set.mapping_flags[linear_page] & (ALL_VIEWS | write_probe_alias));
#endif
    if ((alias & (WRITE_VIEWS | write_probe_alias)) &&
        mapped_physical_page < g_context_set.write_alias_possible.size())
        g_context_set.write_alias_possible[mapped_physical_page] = 1;
    if (alias == write_probe_alias)
        g_context_set.mapping_flags[linear_page] = static_cast<u8>(
            (g_context_set.mapping_flags[linear_page] & ~replaced) | write_probe_alias);
    else if (alias & WRITE_VIEWS)
        g_context_set.mapping_flags[linear_page] = static_cast<u8>(
            (g_context_set.mapping_flags[linear_page] & ~write_probe_alias) | alias);
    else g_context_set.mapping_flags[linear_page] |= alias;
    __atomic_store_n(&g_context_set.physical_page[linear_page], mapped_physical_page + 1,
                     __ATOMIC_RELEASE);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    policy_page_published(linear_page, mapped_physical_page, alias);
#endif
}


bool map_pages(u32 linear, u32 physical, u32 count, bool write) {
    if (!g_context_set.window_pool || !g_backing.ram) return false;
    if (!count || count > LINEAR_PAGES || (linear & 0xFFFu) || (physical & 0xFFFu))
        return false;
    const bool lfb = physical >= g_backing.machine->lfb_base &&
                     physical - g_backing.machine->lfb_base < g_backing.lfb_bytes;
    if (lfb) {
        if (static_cast<u64>(physical - g_backing.machine->lfb_base) +
                static_cast<u64>(count) * 4096 > g_backing.lfb_bytes)
            return false;
    } else if (static_cast<u64>(physical) + static_cast<u64>(count) * 4096 >
               g_backing.ram_bytes) {
        return false;
    }
    if (write && !lfb) {
        for (u32 n = 0; n < count; n++)
            if (policy_write_alias_requires_fault(physical + n * 4096)) return false;
    }
    const u64 offset = lfb
        ? g_backing.lfb_file_offset +
              static_cast<u64>(physical - g_backing.machine->lfb_base)
        : static_cast<u64>(physical);
    if (write && !lfb)
        for (u32 n = 0; n < count; n++)
            if (write_log_protected_page((physical >> 12) + n)) write_log_store((physical >> 12) + n, true);
    const i32 view = policy_view_for(write);
    if (view >= 0) {
        g_counters.map_calls++;
    } else {
        const i32 protection = PROT_READ | (write ? PROT_WRITE : 0);
        const auto takes_stores = [&](u32 n) {
            return !write && (g_context_set.mapping_flags[(linear >> 12) + n] & WRITE_VIEWS) != 0;
        };
        for (u32 n = 0; n < count;) {
            const bool keep = takes_stores(n);
            u32 run = 1;
            while (n + run < count && takes_stores(n + run) == keep) ++run;
            const u64 at = static_cast<u64>(n) << 12;
            if (!keep) {
                if (map_memory(g_context_set.window_pool + linear + at, static_cast<size_t>(run) << 12, protection,
                               MAP_FIXED | MAP_SHARED, g_backing.ram_fd, offset + at) == MAP_FAILED) {
                    for (u32 back = 0; back < n; back++)
                        if (!(g_context_set.mapping_flags[(linear >> 12) + back] & ALL_VIEWS))
                            revoke(g_context_set.window_pool + linear + (static_cast<u64>(back) << 12), 4096);
                    return false;
                }
                g_counters.map_calls++;
            }
            n += run;
        }
    }
    const u8 alias = view >= 0 ? policy_view_alias(static_cast<u32>(view), write) : write ? ALL_VIEWS : 1u;
    for (u32 n = 0; n < count; n++) {
        const u32 linear_page = (linear >> 12) + n;
        const u32 mapped_physical_page = (physical >> 12) + n;
        publish_mapped_page(linear_page, mapped_physical_page, alias);
    }
    if (view >= 0 && !policy_map_views(static_cast<u32>(view), linear, offset, count)) std::abort();
    sync_current_context();
    if (write) g_counters.write_maps += count;
    else g_counters.read_maps += count;
    g_counters.batched_pages += count - 1;
    g_counters.largest_batch = std::max(g_counters.largest_batch, count);
    return true;
}

bool map_page(u32 linear, u32 physical, bool write) {
    return map_pages(linear & ~0xFFFu, physical & ~0xFFFu, 1, write);
}

u8 *mapping_flags() { return g_context_set.mapping_flags; }
