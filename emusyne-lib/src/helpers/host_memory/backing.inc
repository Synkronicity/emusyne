bool prepare_resident_layout(void *(*reserve)(size_t)) {
    [[maybe_unused]] const layer_guard held_layer;
    if (g_backing.machine || !reserve) return false;
    g_backing.window_reserver = reserve;
    return true;
}

static void *map_memory(void *address, size_t bytes, i32 prot, i32 flags, i32 fd, u64 offset) {
    if (g_backing.backend.map)
        return g_backing.backend.map(g_backing.backend.opaque, address, bytes, prot, flags,
                                      fd, static_cast<u64>(offset));
    if (g_backing.window_reserver && !address && prot == PROT_NONE && fd == -1 &&
        (flags & MAP_ANON) && !(flags & MAP_FIXED)) return g_backing.window_reserver(bytes);
#if defined(_WIN32)
    return win32::map(address, bytes, prot, flags, fd, offset);
#else
    return ::mmap(address, bytes, prot, flags, fd, static_cast<off_t>(offset));
#endif
}

static i32 protect_memory(void *address, size_t bytes, i32 prot) {
    if (g_backing.backend.protect)
        return g_backing.backend.protect(g_backing.backend.opaque, address, bytes, prot);
#if defined(_WIN32)
    return win32::protect(address, bytes, prot);
#else
    return ::mprotect(address, bytes, prot);
#endif
}

// The host's own unmap: the mapping and its address space go back to the host.
static i32 unmap_host(void *address, size_t bytes) {
#if defined(_WIN32)
    return win32::unmap(address, bytes);
#else
    return ::munmap(address, bytes);
#endif
}

static i32 unmap_memory(void *address, size_t bytes) {
    if (g_backing.backend.unmap)
        return g_backing.backend.unmap(g_backing.backend.opaque, address, bytes);
    return unmap_host(address, bytes);
}

// What setup and allocate_context mapped or reserved, given back for good: a backend still installed
// unmaps the VM's view of it (a resident backend keeps the host's reservation), then the host's own
// unmap returns the memory and the address space. Frontends remove the backend before a machine's
// teardown; this makes the teardown give everything back either way.
static i32 release_memory(void *address, size_t bytes) {
    if (!g_backing.backend.unmap) return unmap_host(address, bytes);
    const i32 vm = g_backing.backend.unmap(g_backing.backend.opaque, address, bytes);
    return unmap_host(address, bytes) | vm;
}

static void close_backing(i32 fd) {
#if defined(_WIN32)
    win32::close_backing(fd);
#else
    ::close(fd);
#endif
}

static void revoke(void *address, size_t length) {
    if (g_backing.backend.unmap) {
        if (g_backing.backend.unmap(g_backing.backend.opaque, address, length)) std::abort();
        return;
    }
    if (protect_memory(address, length, PROT_NONE) == 0) return;
    g_counters.mprotect_fallbacks++;
    map_memory(address, length, PROT_NONE,
         MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
}

static bool write_log_protected_page(u32 page) {
    return page < g_write_log.protected_page.size() && g_write_log.protected_page[page];
}
#if !defined(_WIN32)
static u64 this_thread_id() {
    const pthread_t self = pthread_self();
    u64 id{};
    std::memcpy(&id, &self, std::min(sizeof id, sizeof self));
    return id;
}

static bool foreign_protected_store(u32 page) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.host_ram || !g_write_log.thread || !g_write_log.foreign || page >= g_write_log.protected_page.size() ||
        this_thread_id() == g_write_log.thread ||
        g_backing.protection.held(page, host_memory::ram_protection::table | host_memory::ram_protection::fetch_a))
        return false;
    if (protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12,
                       PROT_READ | PROT_WRITE) != 0)
        return false;
    g_write_log.foreign[page >> 6].fetch_or(u64{1} << (page & 63), std::memory_order_release);
    g_write_log.foreign_any.store(true, std::memory_order_release);
    static std::atomic<bool> said{};
    if (!said.exchange(true))
        std::fprintf(stderr, "[pc-hostmmu] a store from another thread reached RAM page %05x, which the RAM write "
                             "log armed: that writer must store through the host view (every watched range "
                             "hashes again)\n", page);
    return true;
}
#endif
static void write_log_store(u32 page, bool open_primary) {
    g_write_log.protected_page[page] = 0;
    jsm::g_ram_write_log.stored(page); // armed marks: untrusted from now, not from the next session
    const bool last = g_backing.protection.release(page, host_memory::ram_protection::write_log);
    g_write_log.written[page >> 6] |= u64{1} << (page & 63);
    g_counters.write_log_stores++;
    if (open_primary && last)
        (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12,
                             PROT_READ | PROT_WRITE);
}

bool page_table_write_fault(u32 physical) {
    [[maybe_unused]] const layer_guard held_layer;
    const u32 page = physical >> 12;
    const bool logged = write_log_protected_page(page);
    if (logged) write_log_store(page, true);
    const bool handled = policy_ram_write_fault(page);
    if (handled || logged) return true;
    // Two threads' stores to one protected page fault together; the first, under the lock, made it
    // writable (its write-log entry taken), and the second finds nothing left to take. Nothing holds
    // the page now, so its store retries. Bounded: the same page again and again on one thread is
    // not that race, and stops as an unowned fault.
    static thread_local u32 spurious_page = UINT32_MAX, spurious_runs = 0;
    if (page < g_backing.protection.reasons.size() && !g_backing.protection.reasons[page]) {
        spurious_runs = spurious_page == page ? spurious_runs + 1 : 1;
        spurious_page = page;
        if (spurious_runs < 64) {
            g_counters.spurious_ram_faults++;
            return true;
        }
    }
    return false;
}

static void revoke_write_aliases(u32 page);

// Edits that reach the guest's other CPUs together, 32 at a time (the backend's hold, where it has one): next() before each.
struct held_edits {
    u32 edits{};
    static void hold(bool on) { if (g_backing.backend.hold) g_backing.backend.hold(g_backing.backend.opaque, on); }
    void next() {
        if (edits % 32 == 0) {
            if (edits) hold(false);
            hold(true);
        }
        ++edits;
    }
    ~held_edits() { if (edits) hold(false); }
};

static bool reprotect_for_write_log(const u64 *bits, size_t pages) {
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
#if !defined(_WIN32)
    g_write_log.thread = this_thread_id();
#endif
    // Neighbouring pages are protected with one call: each call over a lone page splits RAM's
    // mapping in the kernel.
    held_edits edits; // (each page had asked the other CPUs twice: RAM's own mapping, then the guest's window onto it)
    u32 run = 0, run_pages = 0;
    const auto protect_run = [&] {
        if (!run_pages) return true;
        edits.next();
        if (protect_memory(g_backing.ram + (static_cast<u64>(run) << 12), static_cast<size_t>(run_pages) << 12,
                           PROT_READ) != 0)
            return false;
        for (u32 page = run; page < run + run_pages; ++page) {
            g_write_log.protected_page[page] = 1;
            g_backing.protection.hold(page, host_memory::ram_protection::write_log);
            edits.next();
            revoke_write_aliases(page);
            g_counters.write_log_protections++;
        }
        run_pages = 0;
        return true;
    };
    for (size_t w = 0; w < (pages + 63) / 64; ++w)
        for (u64 left = bits[w]; left; left &= left - 1) {
            const u32 page = static_cast<u32>(w * 64 + static_cast<size_t>(__builtin_ctzll(left)));
            if (page >= pages) break;
            if (!g_write_log.protected_page[page]) {
                if (run_pages && run + run_pages != page && !protect_run()) return false;
                if (!run_pages) run = page;
                run_pages++;
            }
            g_write_log.written[page >> 6] &= ~(u64{1} << (page & 63));
        }
    const u64 before = g_counters.write_log_protections;
    if (!protect_run()) return false;
    // Armed in every CPU before it returns: where the guest's CPUs take table edits lazily, a store through a
    // translation one still caches would reach an armed page unlogged.
    if (g_counters.write_log_protections != before || before == 0)
        if (g_backing.backend.settle) g_backing.backend.settle(g_backing.backend.opaque);
    return true;
}

bool write_log_reprotect(const u64 *bits, size_t pages) {
    [[maybe_unused]] const layer_guard held_layer;
    return reprotect_for_write_log(bits, pages);
}

// The arming left to a CPU's own thread. Where the machine runs inside a VM whose CPUs take a table edit made from outside
// guest code by dropping every translation they hold (HVF), an arming at a hand-over's end, made on the host's side of a
// service or by the GPU's pull job, cost the whole working set its walks again. A CPU's own edit costs one page's: the
// pages wait for the next map_pages (arm_wanted), and the log takes the ones armed since at its next session
// (write_log_armed_since), trusting none before.
bool write_log_rearm_later(const u64 *bits, size_t pages) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
    for (size_t w = 0; w < (pages + 63) / 64; ++w)
        if (bits[w]) {
            g_write_log.wanted[w] |= bits[w];
            g_write_log.wanted_any = true;
        }
    return true;
}

// On a CPU's thread, in guest code, with the layer held (map_pages).
static void arm_wanted() {
    if (!g_write_log.wanted_any) return;
    g_write_log.wanted_any = false;
    g_write_log.arming.swap(g_write_log.wanted);
    std::fill(g_write_log.wanted.begin(), g_write_log.wanted.end(), 0);
    const size_t pages = g_write_log.protected_page.size();
    const bool armed = reprotect_for_write_log(g_write_log.arming.data(), pages);
    // One that could not be armed counts as written: the log unwatches it, and a later read asks again.
    auto &to = armed ? g_write_log.in_effect : g_write_log.written;
    for (size_t w = 0; w < g_write_log.arming.size(); ++w) to[w] |= g_write_log.arming[w];
}

bool write_log_armed_since(u64 *bits, size_t pages) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
    const size_t words = (pages + 63) / 64;
    std::copy_n(g_write_log.in_effect.begin(), words, bits);
    std::fill_n(g_write_log.in_effect.begin(), words, 0);
    return true;
}

bool write_log_fetch(u64 *bits, size_t pages) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
    std::copy_n(g_write_log.written.begin(), (pages + 63) / 64, bits);
    return true;
}

bool write_log_protected(u32 physical) { return write_log_protected_page(physical >> 12); }

u8 *host_view() { return g_backing.host_ram; }

bool write_log_take_foreign() {
    [[maybe_unused]] const layer_guard held_layer;
#if !defined(_WIN32)
    if (!g_write_log.foreign || !g_write_log.foreign_any.exchange(false, std::memory_order_acq_rel)) return false;
    for (size_t w = 0; w < g_write_log.written.size(); ++w)
        for (u64 left = g_write_log.foreign[w].exchange(0, std::memory_order_acq_rel); left; left &= left - 1) {
            const u32 page = static_cast<u32>(w * 64 + static_cast<size_t>(__builtin_ctzll(left)));
            g_write_log.protected_page[page] = 0;
            g_backing.protection.drop(page, host_memory::ram_protection::write_log);
            jsm::g_ram_write_log.stored(page);
            g_write_log.written[w] |= u64{1} << (page & 63);
        }
    return true;
#else
    return false;
#endif
}
