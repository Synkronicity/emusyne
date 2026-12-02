#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include "helpers/host_memory/services.h"
#if defined(_WIN32)
#include "component/cpu/x86/host_mmu/win32.h"
#else
#include <sys/mman.h>
#endif

namespace el1::x86_resident {
namespace {
constexpr size_t alias_bytes = 32768;
constexpr size_t alias_capacity = 2048;
struct file_span { int fd; uint64_t offset; uint8_t *host; size_t bytes; };
struct alias_span { uint64_t address; uint16_t slot; uint8_t live; };
// The reserve service's request: a host reserves address space for the VM's windows.
struct reserve_request { size_t bytes; void *result; void *at{}; };

template<class Adapter>
inline void release_aliases(Adapter &s, uint64_t address, size_t bytes) {
    const uint64_t end = address + bytes;
    auto first = std::lower_bound(s.aliases.begin(), s.aliases.begin() + s.aliases_used,
        address, [](const alias_span &a, uint64_t va) { return a.address + alias_bytes <= va; });
    size_t read = static_cast<size_t>(first - s.aliases.begin()), write = read;
    while (read < s.aliases_used && s.aliases[read].address < end) {
        auto entry = s.aliases[read++];
        for (unsigned p = 0; p < 8; p++) {
            const uint64_t page = entry.address + p * 4096;
            if (page >= address && page < end) entry.live &= ~(1u << p);
        }
        if (entry.live) s.aliases[write++] = entry;
        else s.free_slots[s.free_count++] = entry.slot;
    }
    const size_t removed = read - write;
    if (removed) {
        std::memmove(s.aliases.data() + write, s.aliases.data() + read,
                     (s.aliases_used - read) * sizeof(alias_span));
        s.aliases_used -= removed;
    }
}

template<class Adapter>
inline void free_every_alias_slot(Adapter &s) {
    for (size_t n = 0; n < alias_capacity; n++) s.free_slots[n] = static_cast<uint16_t>(n);
    s.free_count = alias_capacity;
}

// The x86 host MMU's mapping backend on a resident host. Host names the host's verbs:
//   tag; register_backing, register_window (make host memory or a window known to the VM);
//   register_reserved (a context window this backend reserved); reserve (MAP_FAILED when it
//   cannot); map, protect, unmap (the VM's page tables).
// Adapter holds the backings (add_file, file_list), the alias pool and its slots.
template<class Host, class Adapter>
struct mappings {
    static bool backing(void *opaque, int fd, uint64_t offset, void *address, size_t bytes) {
        auto &s = *static_cast<Adapter *>(opaque);
        if (!Host::register_backing(address, bytes)) {
            std::fprintf(stderr, "%s cannot register backing %p + %zu (fd=%d offset=%llu)\n",
                         Host::tag, address, bytes, fd, static_cast<unsigned long long>(offset));
            return false;
        }
        return s.add_file({fd, offset, static_cast<uint8_t *>(address), bytes});
    }

    static bool window(void *, void *address, size_t bytes) {
        if (Host::register_window(address, bytes)) return true;
        std::fprintf(stderr, "%s cannot register window %p + %zu\n", Host::tag, address, bytes);
        return false;
    }

    static int unmap(void *opaque, void *pointer, size_t bytes) {
        auto &s = *static_cast<Adapter *>(opaque);
        const auto address = reinterpret_cast<uint64_t>(pointer);
        if (!Host::unmap(address, bytes)) return -1;
        release_aliases(s, address, bytes);
        return 0;
    }

    static int protect(void *, void *address, size_t bytes, int prot) {
        return Host::protect(reinterpret_cast<uint64_t>(address), bytes,
                             prot & PROT_READ, prot & PROT_WRITE) ? 0 : -1;
    }

    static void *map(void *opaque, void *pointer, size_t bytes, int prot, int flags,
                     int fd, uint64_t offset) {
        auto &s = *static_cast<Adapter *>(opaque);
        const auto address = reinterpret_cast<uint64_t>(pointer);
        if (!(flags & MAP_FIXED)) {
            if (pointer || fd >= 0 || prot != PROT_NONE) return MAP_FAILED;
            void *reserved = Host::reserve(bytes);
            if (reserved == MAP_FAILED) return reserved;
            if (!Host::register_reserved(reserved, bytes)) {
                std::fprintf(stderr, "%s unsupported context VA reservation %p + %zu\n",
                             Host::tag, reserved, bytes);
                std::abort();
            }
            return reserved;
        }
        if (prot == PROT_NONE) return unmap(opaque, pointer, bytes) ? MAP_FAILED : pointer;
        if (fd >= 0) {
            for (const file_span &f : s.file_list()) {
                if (f.fd != fd || offset < f.offset || offset - f.offset >= f.bytes ||
                    bytes > f.bytes - (offset - f.offset)) continue;
                if (!Host::map(address, f.host + (offset - f.offset), bytes, prot & PROT_WRITE))
                    return MAP_FAILED;
                release_aliases(s, address, bytes);
                return pointer;
            }
            return MAP_FAILED;
        }
        if (!(flags & MAP_ANON) || bytes != alias_bytes || prot != (PROT_READ | PROT_WRITE))
            return MAP_FAILED;
        if (unmap(opaque, pointer, bytes) || !s.free_count) return MAP_FAILED;
        const auto slot = s.free_slots[--s.free_count];
        if (!Host::map(address, s.alias_pool + slot * alias_bytes, bytes, true)) {
            s.free_slots[s.free_count++] = slot;
            return MAP_FAILED;
        }
        auto where = std::lower_bound(s.aliases.begin(), s.aliases.begin() + s.aliases_used,
            address, [](const alias_span &a, uint64_t va) { return a.address < va; });
        const size_t index = static_cast<size_t>(where - s.aliases.begin());
        std::memmove(s.aliases.data() + index + 1, s.aliases.data() + index,
                     (s.aliases_used - index) * sizeof(alias_span));
        s.aliases[index] = {address, slot, 0xff};
        s.aliases_used++;
        return pointer;
    }
};

// The DSP's window on the same verbs; Host also names resident and reserve_at.
template<class Host>
host_memory::window_backend dsp_window() {
    return {
        &Host::resident,
        [](size_t bytes, void *at) -> void * {
            void *reserved = Host::reserve_at(bytes, at);
            if (reserved == MAP_FAILED || !Host::register_reserved(reserved, bytes)) return nullptr;
            return reserved;
        },
        [](uint64_t va, const void *backing, size_t bytes) { return Host::map(va, backing, bytes, true); },
        &Host::unmap};
}
} // namespace
} // namespace el1::x86_resident
