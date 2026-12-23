#pragma once

struct window_context;

struct context_set : policy_context_set {
    std::vector<window_context *> all;
    u32 token_clock{};
    u64 clock{};
    std::vector<u8> write_alias_possible;
};
static context_set g_context_set;

// A vCPU's current context, and the mirrors of its arrays the hot paths read.
struct alignas(VCPUS > 1 ? 128 : alignof(void *)) vcpu_state { // (each on lines of its own: every mode switch writes it)
    window_context *current{};
    u8 *window_pool{};
    u8 *read_window{};
    u8 *write_window{};
    u32 *physical_page{};
    u32 *mapped_linear_page{};
    u8 *mapping_flags{};
    u8 *listed_page{};
    u32 mapped_linear_pages{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
};
static_assert(VCPUS >= 1, "a guest runs on at least one vCPU");
static vcpu_state g_vcpus[VCPUS];
// One vCPU: the one record. Several: each host thread's own, chosen by bind_vcpu.
template<u32 N> struct vcpu_binding {
    static inline thread_local vcpu_state *bound = &g_vcpus[0];
    static vcpu_state &get() { return *bound; }
    static void bind(u32 index) { bound = &g_vcpus[index]; }
};
template<> struct vcpu_binding<1> {
    static vcpu_state &get() { return g_vcpus[0]; }
    static void bind(u32) {}
};
static inline vcpu_state &vcpu() { return vcpu_binding<VCPUS>::get(); }
static inline void bind_vcpu(u32 index) { vcpu_binding<VCPUS>::bind(index); }

// The slow paths, serialised across vCPUs: every public entry that changes the layer's state holds
// it; a nested entry on the same thread passes. A guest's own entries that call the layer's
// internals hold it too. Never held across policy_fault, nor across any call that may not return.
template<u32 N> struct layer_lock {
    static inline std::mutex mutex;
    static inline thread_local u32 depth = 0;
    struct guard {
        guard() { if (depth++ == 0) mutex.lock(); }
        ~guard() { if (--depth == 0) mutex.unlock(); }
        guard(const guard &) = delete;
        guard &operator=(const guard &) = delete;
    };
    static void count(u64 &counter) { __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED); }
};
template<> struct layer_lock<1> {
    struct guard {};
    static void count(u64 &counter) { counter++; }
};
using layer_guard = layer_lock<VCPUS>::guard;
// A count bumped outside the lock.
static inline void count_unlocked(u64 &counter) { layer_lock<VCPUS>::count(counter); }
// Whether a vCPU has this context as its current one; a guest recycles only contexts that none has.
static inline bool context_in_use(const window_context *context) {
    for (const vcpu_state &state : g_vcpus)
        if (state.current == context) return true;
    return false;
}

struct window_geometry : policy_geometry {
    u64 window_bytes{};
    u64 window_span{};
    u64 window_pool_bytes{};
    size_t window_leading_guard{};
};
static window_geometry g_geometry;

// A context's dispatch pages: the physical page each shows, by bank and linear page. `flat`, where the machine wants one, says the
// same of the first bank by linear page alone (the physical page and 1; 0 none), for native code to compare against: noted at each
// publication, dropped with the page, or when the code there is (drop_code).
struct dispatch_page_map : std::unordered_map<u32, u32> {
    using map = std::unordered_map<u32, u32>;
    u32 *flat{};
    void note(u32 key, u32 value) {
        if (flat && key < LINEAR_PAGES && __atomic_load_n(&flat[key], __ATOMIC_RELAXED) != value) __atomic_store_n(&flat[key], value, __ATOMIC_RELEASE);
    }
    size_t erase(u32 key) { return note(key, 0), map::erase(key); }
    iterator erase(iterator at) { return note(at->first, 0), map::erase(at); }
    void drop_code() {
        if (flat)
            for (const auto &[key, page] : *this) note(key, 0);
    }
    void clear() { drop_code(), map::clear(); }
};

struct window_context : policy_context {
    u64 key{~0ull};
    u32 token{};
    u8 *pool{}, *read{}, *write{};
    u32 *physical_page{}, *mapped_linear_page{};
    u8 *mapping_flags{}, *listed_page{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
    u32 mapped_linear_pages{};
    u64 last_use{};
    u8 *dispatch{};
    dispatch_page_map dispatch_pages;
    struct dispatch_alias_page {
        u32 physical_page{};
        std::vector<dispatch_publication> published;
    };
    std::unordered_map<u32, dispatch_alias_page> dispatch_alias_pages;
};

// The current context's count of mapped linear pages: one vCPU keeps a copy and writes it back on a
// switch; several may share a context, so they count in the context itself.
template<u32 N> struct mapped_count_binding {
    static u32 &get() { return vcpu().current->mapped_linear_pages; }
};
template<> struct mapped_count_binding<1> {
    static u32 &get() { return vcpu().mapped_linear_pages; }
};
static inline u32 &mapped_linear_count() { return mapped_count_binding<VCPUS>::get(); }
