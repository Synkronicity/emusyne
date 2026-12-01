static bool invalidate_host_dispatch_bank_page(u8 bank, u32 physical_page) {
    if (!g_dispatch.enabled || bank >= HOST_DISPATCH_BACKING_BANKS ||
        physical_page >= dispatch_ram_pages())
        return false;
    const u8 bank_bit = static_cast<u8>(1u << bank);
    if (physical_page >= g_dispatch.live_banks.size() ||
        !(g_dispatch.live_banks[physical_page] & bank_bit))
        return false;
    void *fallback = load_dispatch_fallback(bank);
    if (!fallback) return false;
    const u32 index = dispatch_page_index(bank, physical_page);
    if (g_dispatch.page_generation[index] != g_dispatch.generation)
        return false;
    auto found = g_dispatch.published_slots.find(index);
    if (found == g_dispatch.published_slots.end() || found->second.empty()) {
        g_dispatch.live_banks[physical_page] &= static_cast<u8>(~bank_bit);
        return false;
    }
    auto **page = reinterpret_cast<void **>(
        g_dispatch.physical + static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES);
    for (const dispatch_publication &slot : found->second)
        __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
    found->second.clear();
    g_dispatch.live_banks[physical_page] &= static_cast<u8>(~bank_bit);
    return true;
}

static bool invalidate_host_dispatch_aliases(u8 bank, u32 physical_page) {
    if (!g_dispatch.alias_live_pages[physical_page]) return false;
    void *const fallback = load_dispatch_fallback(bank);
    if (!fallback) return false;
    bool any = false;
    for (window_context *context : g_context_set.all) {
        if (!context || !context->dispatch) continue;
        for (auto &[key, alias] : context->dispatch_alias_pages) {
            if (dispatch_key_bank(key) != bank || alias.physical_page != physical_page ||
                alias.published.empty())
                continue;
            auto **page = reinterpret_cast<void **>(
                context->dispatch + static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                static_cast<u64>(dispatch_key_linear(key)) *
                    HOST_DISPATCH_GUEST_PAGE_BYTES);
            for (const dispatch_publication &slot : alias.published)
                __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
            clear_dispatch_alias_publications(alias);
            any = true;
        }
    }
    return any;
}

static void drop_parked_page(u32 physical_page) {
    if (g_dispatch.parked.empty()) return;
    for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++)
        g_dispatch.parked.erase(dispatch_page_index(bank, physical_page));
}

static void add_parked_pending(dispatch_parked_page &parked, u32 structure_page) {
    if (std::find(parked.pending.begin(), parked.pending.end(), structure_page) ==
        parked.pending.end())
        parked.pending.push_back(structure_page);
}

static void park_host_dispatch_bank_page(u8 bank, u32 physical_page, u32 structure_page) {
    const u32 index = dispatch_page_index(bank, physical_page);
    auto parked_it = g_dispatch.parked.find(index);
    if (parked_it != g_dispatch.parked.end() &&
        parked_it->second.generation != g_dispatch.generation) {
        g_dispatch.parked.erase(parked_it);
        parked_it = g_dispatch.parked.end();
    }
    const u8 bank_bit = static_cast<u8>(1u << bank);
    const bool live = physical_page < g_dispatch.live_banks.size() &&
        (g_dispatch.live_banks[physical_page] & bank_bit) &&
        g_dispatch.page_generation[index] == g_dispatch.generation;
    auto found = live ? g_dispatch.published_slots.find(index) : g_dispatch.published_slots.end();
    if (found == g_dispatch.published_slots.end() || found->second.empty()) {
        if (live) g_dispatch.live_banks[physical_page] &= static_cast<u8>(~bank_bit);
        if (parked_it != g_dispatch.parked.end()) add_parked_pending(parked_it->second, structure_page);
        return;
    }
    void *fallback = load_dispatch_fallback(bank);
    if (!fallback) {
        (void)invalidate_host_dispatch_bank_page(bank, physical_page);
        return;
    }
    if (parked_it == g_dispatch.parked.end()) {
        parked_it = g_dispatch.parked.emplace(index, dispatch_parked_page{}).first;
        parked_it->second.generation = g_dispatch.generation;
        parked_it->second.binding = g_dispatch.linear_binding[index];
    }
    auto &parked = parked_it->second;
    auto **page = reinterpret_cast<void **>(
        g_dispatch.physical + static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES);
    for (dispatch_publication &slot : found->second) {
        __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
        parked.records.push_back(std::move(slot));
    }
    found->second.clear();
    g_dispatch.live_banks[physical_page] &= static_cast<u8>(~bank_bit);
    add_parked_pending(parked, structure_page);
}

static void host_dispatch_park_fetch_a(u32 physical_page, u32 structure_page) {
    if (!g_dispatch.enabled || physical_page >= dispatch_ram_pages())
        return;
    const auto slot_on_page = [physical_page](void **slot) {
        for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
            const auto *page = g_dispatch.physical +
                static_cast<u64>(dispatch_page_index(bank, physical_page)) * HOST_DISPATCH_GUEST_PAGE_BYTES;
            const auto *at = reinterpret_cast<const u8 *>(slot);
            if (at >= page && at < page + HOST_DISPATCH_GUEST_PAGE_BYTES) return true;
        }
        return false;
    };
    if (auto found = g_dispatch.suffix_physical.find(physical_page); found != g_dispatch.suffix_physical.end())
        for (auto *dependency : found->second)
            if (!slot_on_page(dependency->slot)) dependency->invalidate();
    for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
        (void)invalidate_host_dispatch_aliases(bank, physical_page);
        park_host_dispatch_bank_page(bank, physical_page, structure_page);
    }
    if (physical_page < g_dispatch.code_write_quarantine.size())
        g_dispatch.code_write_quarantine[physical_page] = 0;
    g_counters.dispatch_invalidates++;
    g_counters.dispatch_explicit_invalidates++;
    g_counters.dispatch_fetch_a_parks++;
}

static void host_dispatch_unpark_fetch_a(u32 physical_page, u32 structure_page) {
    if (g_dispatch.parked.empty() || !g_dispatch.enabled || physical_page >= dispatch_ram_pages())
        return;
    for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
        const u32 index = dispatch_page_index(bank, physical_page);
        auto it = g_dispatch.parked.find(index);
        if (it == g_dispatch.parked.end()) continue;
        dispatch_parked_page &parked = it->second;
        parked.pending.erase(std::remove(parked.pending.begin(), parked.pending.end(),
                                         structure_page),
                             parked.pending.end());
        if (!parked.pending.empty()) continue;
        if (parked.generation != g_dispatch.generation ||
            g_dispatch.page_generation[index] != g_dispatch.generation ||
            g_dispatch.linear_binding[index] != parked.binding ||
            (physical_page < g_dispatch.code_write_quarantine.size() &&
             g_dispatch.code_write_quarantine[physical_page])) {
            g_dispatch.parked.erase(it);
            continue;
        }
        auto **page = reinterpret_cast<void **>(
            g_dispatch.physical + static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES);
        auto &published = g_dispatch.published_slots[index];
        std::bitset<4096> taken;
        for (const dispatch_publication &current : published) taken.set(current.offset & 0xFFFu);
        for (auto record = parked.records.rbegin(); record != parked.records.rend(); ++record) {
            const u32 offset = record->offset & 0xFFFu;
            if (taken.test(offset)) continue;
            taken.set(offset);
            void *const target = record->proof && record->requires_validation()
                ? record->validation : record->entry;
            __atomic_store_n(&page[record->offset], target, __ATOMIC_RELEASE);
            published.push_back(std::move(*record));
            g_counters.dispatch_fetch_a_unparks++;
        }
        if (!published.empty())
            g_dispatch.live_banks[physical_page] |= static_cast<u8>(1u << bank);
        g_dispatch.parked.erase(it);
    }
}

void host_dispatch_invalidate(u32 physical_page) {
    if (!g_dispatch.enabled || physical_page >= dispatch_ram_pages())
        return;
    drop_parked_page(physical_page);
    bool any = false;
    if (auto found = g_dispatch.suffix_physical.find(physical_page); found != g_dispatch.suffix_physical.end()) {
        for (auto *dependency : found->second) dependency->invalidate();
        any = !found->second.empty();
    }
    for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
        any |= invalidate_host_dispatch_bank_page(bank, physical_page);
        any |= invalidate_host_dispatch_aliases(bank, physical_page);
    }
    if (physical_page < g_dispatch.code_write_quarantine.size())
        g_dispatch.code_write_quarantine[physical_page] = 0;
    if (any) {
        g_counters.dispatch_invalidates++;
        g_counters.dispatch_explicit_invalidates++;
    }
}

void host_dispatch_code_write(u32 physical, u32 size, u32 version, u8 phase) {
    const u32 physical_page = physical >> 12;
    if (!g_dispatch.enabled || physical_page >= dispatch_ram_pages() ||
        phase > X86::HOST_DISPATCH_CODE_WRITE_REARM)
        return;
    drop_parked_page(physical_page);

    const bool begin = phase == X86::HOST_DISPATCH_CODE_WRITE_BEGIN;
    const bool cancel = phase == X86::HOST_DISPATCH_CODE_WRITE_CANCEL;
    const bool rearm = phase == X86::HOST_DISPATCH_CODE_WRITE_REARM;
    const bool was_quarantined =
        physical_page < g_dispatch.code_write_quarantine.size() &&
        g_dispatch.code_write_quarantine[physical_page] != 0;
    if (begin && physical_page < g_dispatch.code_write_quarantine.size())
        g_dispatch.code_write_quarantine[physical_page] = 1;

    if (physical_page < g_dispatch.live_banks.size() &&
        physical_page < g_dispatch.alias_live_pages.size() &&
        physical_page < g_dispatch.code_write_quarantine.size() &&
        !g_dispatch.live_banks[physical_page] &&
        !g_dispatch.alias_live_pages[physical_page] &&
        g_dispatch.suffix_physical.find(physical_page) == g_dispatch.suffix_physical.end()) {
        if (!begin) g_dispatch.code_write_quarantine[physical_page] = 0;
        return;
    }

    const u32 write_begin = physical & 0xFFFu;
    const u32 write_end = size
        ? std::min<u32>(0x1000u, write_begin + size)
        : 0x1000u;
    bool any = false;
    if (!cancel && !rearm) {
        if (auto found = g_dispatch.suffix_physical.find(physical_page); found != g_dispatch.suffix_physical.end())
            for (auto *dependency : found->second)
                if (begin || was_quarantined || !size ||
                    (write_begin < dependency->end && dependency->begin < write_end)) {
                    dependency->invalidate();
                    any = true;
                }
    }
    const auto transition = [&](std::vector<dispatch_publication> &slots, void **page,
                                void *fallback) {
        bool changed = false;
        size_t kept = 0;
        for (size_t n = 0; n < slots.size(); n++) {
            dispatch_publication &slot = slots[n];
            if (begin) {
                __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
                ++kept;
                changed = true;
                continue;
            }
            if (cancel || rearm) {
                if (slot.proof->rearm) slot.proof->primary_invalid = 1;
                if (!slot.requires_validation() && slot.owner_version)
                    __atomic_store_n(slot.owner_version, version, __ATOMIC_RELEASE);
                if (slot.owner_rearm)
                    __atomic_store_n(slot.owner_rearm,
                                     slot.requires_validation() ? 1 : 0, __ATOMIC_RELEASE);
                slot.proof->rearm = 0;
                __atomic_store_n(&page[slot.offset],
                                 slot.requires_validation() && slot.validation
                                     ? slot.validation :
#if defined(EMUSYNE_X64_PARA)
                                       slot.proof->entry,
#else
                                       slot.entry,
#endif
                                 __ATOMIC_RELEASE);
                ++kept;
                changed = true;
                continue;
            }

            const bool overlap = !size ||
                (static_cast<u32>(slot.offset) < write_end &&
                 static_cast<u32>(slot.end) > write_begin);
            if (overlap) {
                slot.proof->primary_invalid = 1;
                if (was_quarantined || slot.proof->rearm) {
                    slot.proof->rearm = 1;
                    if (slot.owner_rearm)
                        __atomic_store_n(slot.owner_rearm, 1, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&page[slot.offset],
                                 slot.validation ? slot.validation : fallback,
                                 __ATOMIC_RELEASE);
                if (!slot.validation) {
                    changed = true;
                    continue;
                }
            } else {
                if (!slot.requires_validation() && slot.owner_version)
                    __atomic_store_n(slot.owner_version, version, __ATOMIC_RELEASE);
                if (was_quarantined || slot.proof->rearm) {
                    slot.proof->rearm = 1;
                    if (slot.owner_rearm)
                        __atomic_store_n(slot.owner_rearm, 1, __ATOMIC_RELEASE);
                    __atomic_store_n(&page[slot.offset],
                                     slot.validation ? slot.validation : fallback,
                                     __ATOMIC_RELEASE);
                }
            }
            if (kept != n) slots[kept] = std::move(slot);
            ++kept;
            changed = true;
        }
        slots.resize(kept);
        return changed;
    };
    for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
        const u8 bank_bit = static_cast<u8>(1u << bank);
        if (physical_page >= g_dispatch.live_banks.size() ||
            !(g_dispatch.live_banks[physical_page] & bank_bit))
            continue;
        void *fallback = load_dispatch_fallback(bank);
        if (!fallback) continue;
        const u32 index = dispatch_page_index(bank, physical_page);
        if (g_dispatch.page_generation[index] != g_dispatch.generation) continue;
        auto found = g_dispatch.published_slots.find(index);
        if (found == g_dispatch.published_slots.end() || found->second.empty()) continue;
        auto **page = reinterpret_cast<void **>(
            g_dispatch.physical + static_cast<u64>(index) *
                                      HOST_DISPATCH_GUEST_PAGE_BYTES);
        auto &slots = found->second;
        any |= transition(slots, page, fallback);
        if (slots.empty())
            g_dispatch.live_banks[physical_page] &= static_cast<u8>(~bank_bit);
    }
    if (g_dispatch.alias_live_pages[physical_page]) {
        for (window_context *context : g_context_set.all) {
            if (!context || !context->dispatch) continue;
            for (auto &[key, alias] : context->dispatch_alias_pages) {
                const u8 bank = dispatch_key_bank(key);
                if (bank >= HOST_DISPATCH_BACKING_BANKS ||
                    alias.physical_page != physical_page || alias.published.empty())
                    continue;
                void *fallback = load_dispatch_fallback(bank);
                if (!fallback) continue;
                auto **page = reinterpret_cast<void **>(
                    context->dispatch + static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                    static_cast<u64>(dispatch_key_linear(key)) *
                        HOST_DISPATCH_GUEST_PAGE_BYTES);
                any |= transition(alias.published, page, fallback);
                if (alias.published.empty()) {
                    assert(g_dispatch.alias_live_pages[physical_page]);
                    --g_dispatch.alias_live_pages[physical_page];
                }
            }
        }
    }
    if (!begin && physical_page < g_dispatch.code_write_quarantine.size())
        g_dispatch.code_write_quarantine[physical_page] = 0;
    if (any) {
        g_counters.dispatch_invalidates++;
        g_counters.dispatch_code_invalidates[phase & 3u]++;
    }
}

bool host_dispatch_invalidate_bank(u8 bank) {
    if (!g_dispatch.enabled || bank >= HOST_DISPATCH_BACKING_BANKS ||
        !load_dispatch_fallback(bank))
        return false;
    for (auto it = g_dispatch.parked.begin(); it != g_dispatch.parked.end();)
        it = it->first / dispatch_ram_pages() == bank ? g_dispatch.parked.erase(it) : std::next(it);
    u64 pages = 0;
    u64 slots = 0;
    const u8 bank_bit = static_cast<u8>(1u << bank);
    bool complete = true;
    for (u32 physical_page = 0; physical_page < g_dispatch.live_banks.size();
         physical_page++) {
        if (!(g_dispatch.live_banks[physical_page] & bank_bit)) continue;
        const u32 index = dispatch_page_index(bank, physical_page);
        if (auto found = g_dispatch.published_slots.find(index);
            found != g_dispatch.published_slots.end())
            slots += found->second.size();
        if (invalidate_host_dispatch_bank_page(bank, physical_page)) pages++;
        if (g_dispatch.live_banks[physical_page] & bank_bit) complete = false;
    }
    for (window_context *context : g_context_set.all) {
        if (!context || !context->dispatch) continue;
        for (auto &[key, alias] : context->dispatch_alias_pages) {
            if (dispatch_key_bank(key) != bank || alias.published.empty()) continue;
            void *fallback = load_dispatch_fallback(bank);
            if (!fallback) {
                complete = false;
                continue;
            }
            auto **page = reinterpret_cast<void **>(
                context->dispatch + static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                static_cast<u64>(dispatch_key_linear(key)) *
                    HOST_DISPATCH_GUEST_PAGE_BYTES);
            slots += alias.published.size();
            for (const dispatch_publication &slot : alias.published)
                __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
            clear_dispatch_alias_publications(alias);
            pages++;
        }
    }
    g_counters.dispatch_bank_invalidates++;
    g_counters.dispatch_bank_pages += pages;
    g_counters.dispatch_bank_slots += slots;
    return complete;
}

void host_dispatch_reset() {
    if (!g_dispatch.enabled) return;
    reset_host_dispatch_mappings();
}

void host_dispatch_invalidate_all() {
    invalidate_all_host_dispatch_targets();
}

void *host_dispatch_publish(u8 bank, u32 linear, u32 physical,
                            void *entry, void *fallback, void *validation,
                            u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                            u32 second_physical_page,
                            X86::host_dispatch_validation_chain *validations) {
    const u32 first_room = 0x1000u - (physical & 0xfffu);
    const bool straddles = second_physical_page != UINT32_MAX;
    if (straddles && (byte_span <= first_room || byte_span - first_room > 0x1000u))
        return nullptr;
    const dispatch_source_span second{second_physical_page,
        ((linear >> 12) + 1) & 0xfffffu, 0, straddles ? byte_span - first_room : 0};
    return host_dispatch_publish_sources(bank, linear, physical, entry, fallback, validation,
        byte_span, owner_version, owner_rearm, &second, straddles ? 1 : 0, validations);
}

static void record_dispatch_fetch_table(u32 linear_page) {
    u32 table{};
    auto &tables = g_context_set.current->dispatch_fetch_table;
    if (g_backing.machine->fetch_table && g_backing.machine->fetch_table(g_backing.machine->cpu, linear_page << 12, table) &&
        track_page_table(table)) {
        tables[linear_page] = table >> 12;
        note_region_structure(g_context_set.current->fetch_regions[linear_page >> 10], table >> 12);
    }
    else {
        tables.erase(linear_page);
        g_context_set.current->unknown_fetch_tables = true;
    }
}

void *host_dispatch_publish_sources(u8 bank, u32 linear, u32 physical,
                                   void *entry, void *fallback, void *validation,
                                   u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                                   const dispatch_source_span *sources, u32 source_count,
                                   X86::host_dispatch_validation_chain *validations) {
    if (bank >= HOST_DISPATCH_BACKING_BANKS) return nullptr;
    if (!g_dispatch.enabled || !g_context_set.current || !g_context_set.current->dispatch || !entry ||
        bank >= HOST_DISPATCH_BACKING_BANKS ||
        (physical >> 12) >= dispatch_ram_pages() ||
        (linear & 0xFFFu) != (physical & 0xFFFu) ||
        !refresh_dispatch_fallback(bank, fallback))
        return nullptr;
    const u32 physical_page = physical >> 12;
    const u32 linear_page = linear >> 12;
    const bool straddles = source_count != 0;
    if (straddles && (!validation || !sources)) return nullptr;
    for (u32 n = 0; n < source_count; ++n)
        if (sources[n].physical_page >= dispatch_ram_pages() ||
            sources[n].linear_page >= (1u << 20) ||
            sources[n].begin >= sources[n].end || sources[n].end > 0x1000u)
            return nullptr;
    record_dispatch_fetch_table(linear_page);
    for (u32 n = 0; n < source_count; ++n)
        if (sources[n].linear_page != linear_page)
            record_dispatch_fetch_table(sources[n].linear_page);
    const u32 index = dispatch_page_index(bank, physical_page);
    u32 &binding = g_dispatch.linear_binding[index];
    if (binding == DISPATCH_UNBOUND) binding = linear_page;
    bool cross_page = false;
    for (u32 n = 0; n < source_count; ++n)
        cross_page |= sources[n].physical_page != physical_page ||
            sources[n].linear_page != linear_page;
    const bool alias = binding != linear_page || cross_page ||
        g_context_set.current->dispatch_alias_pages.contains(dispatch_linear_key(bank, linear_page));
    auto **physical_slots = reinterpret_cast<void **>(
        g_dispatch.physical + static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES);
    void *published_fallback = load_dispatch_fallback(bank);
    if (!published_fallback) return nullptr;
    if (!alias && g_dispatch.page_generation[index] != g_dispatch.generation) {
        if (!commit_dispatch_page(index)) return nullptr;
        for (u32 n = 0; n < 4096; n++) physical_slots[n] = published_fallback;
        g_dispatch.page_generation[index] = g_dispatch.generation;
        if (auto found = g_dispatch.published_slots.find(index);
            found != g_dispatch.published_slots.end())
            found->second.clear();
        if (physical_page < g_dispatch.live_banks.size())
            g_dispatch.live_banks[physical_page] &=
                static_cast<u8>(~(1u << bank));
    }
    const u32 map_key = dispatch_linear_key(bank, linear_page);
    void *const destination = g_context_set.current->dispatch +
        static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
        static_cast<u64>(linear_page) * HOST_DISPATCH_GUEST_PAGE_BYTES;
    auto mapped_page = g_context_set.current->dispatch_pages.find(map_key);
    auto alias_page = g_context_set.current->dispatch_alias_pages.find(map_key);
    if (alias) {
        if (mapped_page == g_context_set.current->dispatch_pages.end() ||
            mapped_page->second != physical_page ||
            alias_page == g_context_set.current->dispatch_alias_pages.end() ||
            alias_page->second.physical_page != physical_page) {
            void *const mapped = map_memory(destination, HOST_DISPATCH_GUEST_PAGE_BYTES,
                                      PROT_READ | PROT_WRITE,
                                      MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            if (mapped == MAP_FAILED) {
                revoke(destination, HOST_DISPATCH_GUEST_PAGE_BYTES);
                g_context_set.current->dispatch_pages.erase(map_key);
                erase_dispatch_alias_page(g_context_set.current, map_key);
                return nullptr;
            }
            auto **const slots = static_cast<void **>(mapped);
            for (u32 n = 0; n < 4096; n++) slots[n] = published_fallback;
            g_context_set.current->dispatch_pages[map_key] = physical_page;
            auto &page = g_context_set.current->dispatch_alias_pages[map_key];
            clear_dispatch_alias_publications(page);
            page.physical_page = physical_page;
            alias_page = g_context_set.current->dispatch_alias_pages.find(map_key);
            g_counters.dispatch_page_maps++;
            g_counters.dispatch_alias_page_maps++;
        }
    } else if (mapped_page == g_context_set.current->dispatch_pages.end() ||
               mapped_page->second != physical_page ||
               alias_page != g_context_set.current->dispatch_alias_pages.end()) {
        const u64 file_offset = g_dispatch.file_offset +
            static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES;
        void *mapped = map_memory(destination, HOST_DISPATCH_GUEST_PAGE_BYTES, PROT_READ,
                            MAP_FIXED | MAP_SHARED, g_backing.ram_fd, file_offset);
        if (mapped == MAP_FAILED) {
            revoke(destination, HOST_DISPATCH_GUEST_PAGE_BYTES);
            g_context_set.current->dispatch_pages.erase(map_key);
            erase_dispatch_alias_page(g_context_set.current, map_key);
            return nullptr;
        }
        g_context_set.current->dispatch_pages[map_key] = physical_page;
        erase_dispatch_alias_page(g_context_set.current, map_key);
        g_counters.dispatch_page_maps++;
    }

    g_counters.dispatch_publish_requests++;
    const u16 offset = static_cast<u16>(physical & 0xFFFu);
    const bool quarantined = physical_page < g_dispatch.code_write_quarantine.size() &&
                             g_dispatch.code_write_quarantine[physical_page] != 0;
    if (!quarantined) {
        auto &published = alias
            ? alias_page->second.published
            : g_dispatch.published_slots[index];
        auto slot = std::find_if(published.begin(), published.end(),
                                 [offset](const dispatch_publication &candidate) {
                                     return candidate.offset == offset;
                                 });
        if (entry != published_fallback) {
            const u32 end = std::min<u32>(0x1000u, static_cast<u32>(offset) +
                                                    std::max<u32>(byte_span, 1u));
            dispatch_publication record{
                offset, end, entry, validation, owner_version, owner_rearm,
                slot != published.end() && slot->proof->chain == validations
                    ? slot->proof : std::make_shared<X86::host_dispatch_validation_state>()};
            auto &proof = *record.proof;
            proof.primary_invalid = proof.suffix_invalid = proof.rearm = 0;
            proof.slot = &(alias ? static_cast<void **>(destination) : physical_slots)[offset];
            proof.entry = entry;
            proof.context = alias ? g_context_set.current->dispatch : nullptr;
            proof.linear = linear;
            proof.bank = bank;
            proof.attach(validations);
            if (straddles) {
                auto *old = slot == published.end() ? nullptr : slot->suffix.get();
                u32 matched = 0;
                for (; old && matched < source_count; old = old->next.get(), ++matched) {
                    const auto &source = sources[matched];
                    if (old->physical != source.physical_page || old->linear != source.linear_page ||
                        old->begin != source.begin || old->end != source.end) break;
                }
                if (!old && matched == source_count) {
                    record.suffix = slot->suffix;
                } else {
                    record.suffix = std::make_shared<dispatch_suffix_dependency>();
                    auto *dependency = record.suffix.get();
                    for (u32 n = 0; n < source_count; ++n) {
                        const auto &source = sources[n];
                        dependency->physical = source.physical_page;
                        dependency->linear = source.linear_page;
                        dependency->begin = source.begin;
                        dependency->end = source.end;
                        dependency->context = g_context_set.current;
                        dependency->slot = proof.slot;
                        dependency->register_indices();
                        if (n + 1 < source_count) {
                            dependency->next = std::make_unique<dispatch_suffix_dependency>();
                            dependency = dependency->next.get();
                        }
                    }
                }
                for (auto *dependency = record.suffix.get(); dependency; dependency = dependency->next.get()) {
                    dependency->validation = validation;
                    dependency->proof = record.proof.get();
                    proof.suffix_invalid |= g_dispatch.code_write_quarantine[dependency->physical] != 0;
                }
                if (proof.suffix_invalid) entry = validation;
            }
            const bool first_alias_publication = alias && published.empty();
            if (slot == published.end()) published.push_back(record);
            else *slot = record;
            if (first_alias_publication) ++g_dispatch.alias_live_pages[physical_page];
            if (!alias)
                g_dispatch.live_banks[physical_page] |= static_cast<u8>(1u << bank);
        } else if (slot != published.end()) {
            *slot = published.back();
            published.pop_back();
            if (alias && published.empty()) {
                assert(g_dispatch.alias_live_pages[physical_page]);
                --g_dispatch.alias_live_pages[physical_page];
            }
            if (!alias && published.empty())
                g_dispatch.live_banks[physical_page] &=
                    static_cast<u8>(~(1u << bank));
        }

        auto **const target_slots = alias
            ? static_cast<void **>(destination) : physical_slots;
        void *const old_entry = __atomic_load_n(&target_slots[offset], __ATOMIC_ACQUIRE);
        if (old_entry != entry) {
            g_counters.dispatch_slot_updates++;
            __atomic_store_n(&target_slots[offset], entry, __ATOMIC_RELEASE);
        } else {
            g_counters.dispatch_same_target++;
        }
    }
    g_counters.dispatch_publish_completions++;
    return g_context_set.current->dispatch;
}

