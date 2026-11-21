#pragma once
// The CPU equivalence tests' host memory under EL1 (macOS) and WHP. The VM sees only memory
// registered before entry, so every aperture and fault window a fixture needs is reserved up front
// and recycled: a fixture acquires one, maps it with the resident mapping operations, and releases
// it. Faults reach the fixtures through one router: aperture demand faults, then the handler a
// fault fixture installed, with the interrupted host context.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#include "whp_runtime.h"
#ifndef PROT_NONE
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#endif
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "el1_heap_memory.h"
#include "el1_host.h"
#include "pc_el1.h"
#include "helpers/work_pool.h"

namespace el1_test_memory {
inline constexpr size_t page = 4096;

[[noreturn]] inline void fail(const char *what) {
    std::fprintf(stderr, "EL1 test memory: %s failed\n", what);
    std::abort();
}

// Host backing registered with the VM: fresh anonymous memory, readable at its own address, in
// whole host pages (16 KiB on Apple silicon; resident mappings themselves use 4 KiB leaves).
inline uint8_t *backing(size_t bytes) {
#if defined(_WIN32)
    bytes = (bytes + page - 1) & ~(page - 1);
    void *host = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!host || !el1::add_resident_memory_backing(host, bytes)) fail("backing");
#else
    const size_t host_page = static_cast<size_t>(getpagesize());
    bytes = (bytes + host_page - 1) & ~(host_page - 1);
    void *host = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (host == reinterpret_cast<void *>(-1) ||
        !el1::add_resident_memory_backing(host, bytes)) fail("backing");
#endif
    return static_cast<uint8_t *>(host);
}

// ---- Fault routing ---------------------------------------------------------------------------
// A handler sees the faulting address and the interrupted context; true resumes that context as
// changed (retry, or continue elsewhere). Handlers may escape nonlocally. Aperture demand faults
// have one fixed hook, tried first (their ranges are disjoint from every fixture window); fault
// fixtures stack theirs, innermost first.
using handler = bool (*)(void *opaque, uint64_t address, el1::cpu_fault_context &context);
struct route { handler fn{}; void *opaque{}; };
inline route apertures{};
inline std::array<route, 16> routes{};
inline size_t route_count{};

inline void set_aperture_handler(handler fn) { apertures = {fn, nullptr}; }

inline void push_handler(handler fn, void *opaque) {
    if (route_count == routes.size()) fail("fault handler stack");
    routes[route_count++] = {fn, opaque};
}

inline void pop_handler(handler fn) {
    if (!route_count || routes[route_count - 1].fn != fn) fail("fault handler order");
    routes[--route_count] = {};
}

inline bool dispatch(void *, uint64_t address, el1::cpu_fault_context &context) {
#if defined(_WIN32)
    // An aperture's demand faults are page faults: an exception word of the runtime's own (#DE,
    // #GP, #NM, ...; ~0, ~1, ...) carries no address of its own and goes to the fixtures' routes.
    if (apertures.fn && context.error < 0x10000 && apertures.fn(apertures.opaque, address, context)) return true;
#else
    // EL1's fault context is the interrupted registers alone; it carries no exception word.
    if (apertures.fn && apertures.fn(apertures.opaque, address, context)) return true;
#endif
    for (size_t n = route_count; n--;)
        if (routes[n].fn(routes[n].opaque, address, context)) return true;
    return false;
}

// ---- Dispatch apertures ----------------------------------------------------------------------
// The resident counterpart of windows_test_aperture: HOT (every bank) and SLOW exact-EIP
// reservations whose pages alias the physical pointer backing read-only, and a fallback page
// after it. A pool of them is reserved before entry.
struct aperture_slot {
    uint8_t *hot{}, *slow{}, *physical{}, *fallback{};
    size_t aperture_bytes{}, hot_bytes{}, physical_bytes{};
    std::vector<uint64_t> views; // mapped pages, revoked when the slot is released
    bool busy{};
};
inline std::array<aperture_slot, 8> aperture_pool{};

// Before entry: every aperture a test may hold at once.
inline bool prepare_apertures(size_t aperture_bytes, size_t physical_bytes, size_t hot_banks) {
    for (auto &slot : aperture_pool) {
        slot.aperture_bytes = aperture_bytes;
        slot.hot_bytes = aperture_bytes * hot_banks;
        slot.physical_bytes = physical_bytes;
        // One reservation: guard, HOT, guard, SLOW, guard (each guard one aperture's size).
        auto *reservation = static_cast<uint8_t *>(
            el1::reserve_resident_window(slot.hot_bytes + 4 * aperture_bytes));
        if (!reservation) return false;
        slot.hot = reservation + aperture_bytes;
        slot.slow = slot.hot + slot.hot_bytes + aperture_bytes;
        slot.physical = backing(physical_bytes + page);
        slot.fallback = slot.physical + physical_bytes;
    }
    return true;
}

class el1_test_aperture {
    aperture_slot *slot_{};
public:
    uint8_t *hot{}, *slow{}, *physical{}, *fallback{};
    size_t initialize(size_t aperture_bytes, size_t physical_bytes, size_t hot_banks = 1) {
        for (auto &slot : aperture_pool) {
            if (slot.busy) continue;
            if (slot.aperture_bytes != aperture_bytes || slot.physical_bytes != physical_bytes ||
                slot.hot_bytes != aperture_bytes * hot_banks) fail("aperture shape");
            slot.busy = true;
            slot_ = &slot;
            // No clearing: a machine fills each pointer page before publishing into it,
            // and the fallback page whenever the fallback changes, so a reused slot's
            // old words are never read.
            hot = slot.hot;
            slow = slot.slow;
            physical = slot.physical;
            fallback = slot.fallback;
            return page;
        }
        fail("aperture pool exhausted");
    }

    bool map(void *destination, size_t bytes, uint64_t offset) {
        const auto first = reinterpret_cast<uint64_t>(destination);
        if (!el1::map_resident_memory(first, physical + offset, bytes, false)) return false;
        for (size_t n = 0; n < bytes; n += page) slot_->views.push_back(first + n);
        return true;
    }

    void revoke(void *base, size_t bytes) {
        const auto first = reinterpret_cast<uint64_t>(base);
        auto &views = slot_->views;
        size_t kept = 0;
        for (uint64_t view : views) {
            if (view - first < bytes) {
                if (!el1::unmap_resident_memory(view, page)) fail("revoke");
            } else {
                views[kept++] = view;
            }
        }
        views.resize(kept);
    }

    ~el1_test_aperture() {
        if (!slot_) return;
        for (uint64_t view : slot_->views)
            if (!el1::unmap_resident_memory(view, page)) fail("release");
        slot_->views.clear();
        slot_->busy = false;
    }
};

// ---- Fixture memory --------------------------------------------------------------------------
// Blocks: registered host memory (machine RAM and window backings), readable at their own
// address. Views: resident windows onto a block, each reserved 4 GiB longer than a block so a
// second view of RAM never falls inside another's 4 GiB range. Both pools are fixed at entry.
inline constexpr size_t block_bytes = 16u << 20;
inline constexpr size_t view_bytes = (size_t{1} << 32) + block_bytes;
struct block_slot { uint8_t *host{}; bool busy{}; };
struct view_slot {
    uint8_t *base{};
    std::vector<std::pair<uint64_t, size_t>> extents; // mapped ranges, unmapped at release
    block_slot *owned{}; // a view made with its own block releases it too
    size_t populated{};  // reserve(): bytes of the owned block handed out so far
    bool busy{};
};
inline std::array<block_slot, 24> blocks{};
inline std::array<view_slot, 24> views{};

inline bool prepare_fixtures() {
    for (auto &block : blocks) block.host = backing(block_bytes);
    for (auto &view : views)
        if (!(view.base = static_cast<uint8_t *>(el1::reserve_resident_window(view_bytes))))
            return false;
    return true;
}

// A zeroed block of at least `bytes`, page aligned; RAM a view can alias.
inline uint8_t *block(size_t bytes) {
    if (bytes > block_bytes) fail("block size");
    for (auto &slot : blocks) {
        if (slot.busy) continue;
        slot.busy = true;
        std::memset(slot.host, 0, bytes);
        return slot.host;
    }
    fail("block pool exhausted");
}

inline void release_block(const void *host) {
    for (auto &slot : blocks)
        if (slot.busy && slot.host == host) { slot.busy = false; return; }
    fail("release of an unknown block");
}

inline bool protect(void *address, size_t bytes, int prot) {
    return el1::protect_resident_memory(reinterpret_cast<uint64_t>(address), bytes,
                                        (prot & PROT_READ) != 0, (prot & PROT_WRITE) != 0);
}

// A resident view of `bytes` of a block (at the same page offset), with protection `prot`.
inline uint8_t *view(const void *host, size_t bytes, int prot) {
    const auto address = reinterpret_cast<uintptr_t>(host);
    const uintptr_t first = address & ~(page - 1);
    const size_t length = (address + bytes - first + page - 1) & ~(page - 1);
    for (auto &slot : views) {
        if (slot.busy) continue;
        if (length > block_bytes ||
            !el1::map_resident_memory(reinterpret_cast<uint64_t>(slot.base),
                                      reinterpret_cast<const void *>(first), length, true))
            fail("view");
        slot.busy = true;
        slot.extents.push_back({reinterpret_cast<uint64_t>(slot.base), length});
        if ((prot & (PROT_READ | PROT_WRITE)) != (PROT_READ | PROT_WRITE) &&
            !protect(slot.base, length, prot)) fail("view protection");
        return slot.base + (address - first);
    }
    fail("view pool exhausted");
}

// Fresh zeroed memory seen through its own view: what an anonymous mapping gives a fixture.
inline uint8_t *anonymous(size_t bytes, int prot) {
    uint8_t *host = block(bytes);
    uint8_t *window = view(host, bytes, prot);
    block_slot *owner{};
    for (auto &b : blocks) if (b.host == host) owner = &b;
    for (auto &slot : views) if (slot.busy && slot.base == window) slot.owned = owner;
    return window;
}

// A sparse view: `bytes` of address space with nothing mapped (no access), whose pages
// populate() backs from the view's own block, as needed.
inline uint8_t *reserve(size_t bytes) {
    if (bytes > view_bytes) fail("reserve size");
    uint8_t *host = block(block_bytes);
    for (auto &slot : views) {
        if (slot.busy) continue;
        slot.busy = true;
        for (auto &b : blocks) if (b.host == host) slot.owned = &b;
        slot.populated = 0;
        return slot.base;
    }
    fail("view pool exhausted");
}

inline void populate(void *address, size_t bytes) {
    const auto where = reinterpret_cast<uint64_t>(address);
    for (auto &slot : views) {
        const auto base = reinterpret_cast<uint64_t>(slot.base);
        if (!slot.busy || !slot.owned || where < base || where - base >= view_bytes) continue;
        if ((where | bytes) & (page - 1) || slot.populated + bytes > block_bytes ||
            !el1::map_resident_memory(where, slot.owned->host + slot.populated, bytes, true))
            fail("populate");
        slot.populated += bytes;
        slot.extents.push_back({where, bytes});
        return;
    }
    fail("populate outside a reserved view");
}

inline void release(const void *window) {
    const auto address = reinterpret_cast<uintptr_t>(window);
    for (auto &slot : views) {
        const auto base = reinterpret_cast<uintptr_t>(slot.base);
        if (!slot.busy || address < base || address - base >= page) continue;
        for (const auto &[first, bytes] : slot.extents)
            if (!el1::unmap_resident_memory(first, bytes)) fail("release");
        if (slot.owned) slot.owned->busy = false;
        slot.extents.clear();
        slot.owned = nullptr;
        slot.populated = 0;
        slot.busy = false;
        return;
    }
    fail("release of an unknown view");
}

// POSIX-shaped forms for the fixtures' existing conditions (0 on success).
inline int mprotect(void *address, size_t bytes, int prot) {
    return protect(address, bytes, prot) ? 0 : -1;
}

inline int munmap(void *window, size_t) {
    release(window);
    return 0;
}

#if defined(PC_CI_SUPERVISOR_WINDOWS)
// The host MMU's supervisor projections over one block, as windows_test_projected_memory gives an
// ordinary process: `views` adjacent views, and para's own, each past its guard. With one window
// (PC_CI_ONE_WINDOW) every access goes through para's views, the user one being the window (base()),
// as the host MMU's context pool has them: the adjacent views are not mapped. A window may be reserved
// from inside the VM here; these are recycled, each spanning some 170 GiB.
struct projection_slot { uint8_t *base{}; bool busy{}; };
inline std::array<projection_slot, 8> projections{};

class projected_memory {
    projection_slot *slot_{};
    uint8_t *host_{};
    size_t bytes_{};
    std::vector<uint64_t> mapped_;
    void map(uint64_t offset) {
        const uint64_t address = reinterpret_cast<uint64_t>(slot_->base) + offset;
        if (!el1::map_resident_memory(address, host_, bytes_, true)) fail("projected view");
        mapped_.push_back(address);
    }
public:
#if defined(PC_CI_ONE_WINDOW) && defined(PC_PARA_VIEWS)
    uint8_t *base() const { return slot_->base + X86::host_mmu_para_view_offset(bytes_, 0); }
#else
    uint8_t *base() const { return slot_->base; }
#endif
    size_t span() const { return bytes_; }
    void initialize(size_t bytes, unsigned views) {
        const size_t reservation =
#if defined(PC_PARA_VIEWS)
            X86::host_mmu_pool_bytes(bytes);
#else
            bytes * views;
#endif
        for (auto &slot : projections) {
            if (slot.busy) continue;
            if (!slot.base) slot.base = static_cast<uint8_t *>(el1::reserve_resident_window(reservation));
            if (!slot.base) fail("projected reservation");
            slot.busy = true;
            slot_ = &slot;
            break;
        }
        if (!slot_) fail("projection pool exhausted");
        host_ = block(bytes);
        bytes_ = bytes;
#if defined(PC_CI_ONE_WINDOW) && defined(PC_PARA_VIEWS)
        (void)views;
#else
        for (unsigned v = 0; v < views; ++v) map(uint64_t{v} * bytes);
#endif
#if defined(PC_PARA_VIEWS)
        for (unsigned v = 0; v < X86::host_mmu_para_views; ++v) map(X86::host_mmu_para_view_offset(bytes, v));
#endif
    }

    ~projected_memory() {
        if (!slot_) return;
        for (uint64_t address : mapped_)
            if (!el1::unmap_resident_memory(address, bytes_)) fail("projected release");
        release_block(host_);
        slot_->busy = false;
    }
};
#endif

// Before entry: the stable heap, code pool and allocator, the fault router, fixture pools, and
// the JIT's compile workers. Workers stay at host EL0 (as the emulator's do): start them here,
// register their heaps (WHP: el1::enter registers the allocator's, whichever thread owns them), and
// forbid a later start from inside the VM.
inline bool prepare() {
    if (!el1::prepare_cpu_memory() || !el1::install_cpu_faults(&dispatch, nullptr) ||
        !prepare_fixtures()) return false;
    g_work_pool.start_default();
#if !defined(_WIN32)
    if (!g_work_pool.prepare_workers(&el1::heap_memory::register_current_allocations)) return false;
#endif
    g_work_pool.seal_size();
    return true;
}
} // namespace el1_test_memory
