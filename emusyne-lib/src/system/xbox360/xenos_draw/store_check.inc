namespace {
struct device_write {
    u32 begin, end;
    u64 tick;
};
std::mutex store_check_lock;
std::deque<device_write> device_writes;
std::atomic<u64> store_tick{0};
bool store_check_on() {
    static const bool on = test_env("XBOX360_STORE_CHECK") != nullptr;
    return on;
}
} // namespace

u64 store_check_tick() { return store_check_on() ? store_tick.fetch_add(1, std::memory_order_relaxed) + 1 : 0; }

void note_device_write(u32 begin, u32 end) {
    if (!store_check_on() || end <= begin) return;
    const std::lock_guard held(store_check_lock);
    device_writes.push_back({begin, end, store_tick.fetch_add(1, std::memory_order_relaxed) + 1});
    if (device_writes.size() > 200000) device_writes.pop_front();
}

void check_renderer_store(u32 begin, u32 end, u64 recorded, const char *what) {
    if (!store_check_on() || !recorded || end <= begin) return;
    static std::atomic<u32> reported{0}, checked{0};
    checked.fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard held(store_check_lock);
    u64 bytes = 0;
    u32 first = 0, last = 0, writes = 0;
    for (auto it = device_writes.rbegin(); it != device_writes.rend() && it->tick > recorded; ++it)
        if (it->begin < end && it->end > begin) {
            const u32 b = std::max(it->begin, begin), e = std::min(it->end, end);
            bytes += e - b;
            first = writes ? std::min(first, b) : b;
            last = std::max(last, e);
            ++writes;
        }
    if (writes && reported.fetch_add(1, std::memory_order_relaxed) < 200)
        std::fprintf(stderr, "[xenos store check] %s into %08x-%08x lands on %u disk transfers made after its resolve was recorded "
                             "(%llu bytes, %08x-%08x)\n", what, begin, end, writes, static_cast<unsigned long long>(bytes), first, last);
}
