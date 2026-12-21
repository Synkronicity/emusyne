// Hardware watchpoints on guest RAM through every view the layer has of it (EMUSYNE_HW_WATCH builds:
// helpers/host_debug.h). The layer knows each view: the backing's own (RAM itself, which the
// interpreters read through) and each window page it maps onto a physical page. watch() arms RAM's
// own view at once and revokes the page from every window; map_pages then arms each window page it
// maps onto the watched bytes (hw_watch_mapped), and revoke_views frees a view's watchpoint as its
// window page goes (hw_watch_revoked), so the host's few watchpoints follow the views in use.
// Included by a binding (ppc_host_mmu.cpp) before window_set.inc, inside its namespace.
#if EMUSYNE_HW_WATCH
struct hw_watch_layer {
    struct view {
        u64 address{};
        bool live{};
    };
    u32 physical{}, bytes{};
    bool read{}, write{}, on{};
    u64 unplaced{};
    std::vector<view> slots; // by watchpoint: slot 0 RAM's own view, for as long as the watch lasts
};
static hw_watch_layer g_hw_watch;
static std::mutex g_hw_watch_lock;

static void hw_watch_arm(u64 address) {
    // A view armed already (a page mapped again in place) keeps its watchpoint.
    for (const auto &v : g_hw_watch.slots)
        if (v.live && v.address == address) return;
    size_t slot = 0;
    while (slot < g_hw_watch.slots.size() && g_hw_watch.slots[slot].live) ++slot;
    if (slot >= g_host_debug.watchpoints()) {
        if (!g_hw_watch.unplaced++)
            std::fprintf(stderr, "[host memory] watch: a view at %#llx left unwatched: all %u watchpoints in use\n",
                         static_cast<unsigned long long>(address), g_host_debug.watchpoints());
        return;
    }
    if (!g_host_debug.set_watchpoint(static_cast<unsigned>(slot), address, g_hw_watch.bytes, g_hw_watch.read, g_hw_watch.write)) {
        std::fprintf(stderr, "[host memory] watch: the host refused %#x bytes at %#llx\n", g_hw_watch.bytes,
                     static_cast<unsigned long long>(address));
        return;
    }
    if (slot == g_hw_watch.slots.size()) g_hw_watch.slots.push_back({});
    g_hw_watch.slots[slot] = {address, true};
}

// `count` window pages from `linear` in `pool` now show `physical`'s.
static void hw_watch_mapped(u8 *pool, u32 linear, u32 physical, u32 count) {
    if (!g_hw_watch.on) return;
    const u32 page = g_hw_watch.physical & ~0xfffu;
    if (page < physical || page - physical >= static_cast<u64>(count) << 12) return;
    const std::lock_guard held(g_hw_watch_lock);
    if (!g_hw_watch.on) return;
    hw_watch_arm(reinterpret_cast<u64>(pool) + linear + (page - physical) + (g_hw_watch.physical & 0xfffu));
}

// [base, base + length) of a window pool no longer shows what it did: its views' watchpoints free.
static void hw_watch_revoked(const u8 *base, size_t length) {
    if (!g_hw_watch.on) return;
    const std::lock_guard held(g_hw_watch_lock);
    const u64 begin = reinterpret_cast<u64>(base), end = begin + length;
    for (size_t slot = 1; slot < g_hw_watch.slots.size(); ++slot) {
        auto &v = g_hw_watch.slots[slot];
        if (v.live && v.address >= begin && v.address < end) {
            g_host_debug.clear_watchpoint(static_cast<unsigned>(slot));
            v.live = false;
        }
    }
}
#else
static void hw_watch_mapped(u8 *, u32, u32, u32) {}
static void hw_watch_revoked(const u8 *, size_t) {}
#endif
