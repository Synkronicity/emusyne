#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace page_aligned_ram {
inline constexpr std::size_t alignment = 4096;
inline bool aligned(const void *p) {
    return (reinterpret_cast<std::uintptr_t>(p) & (alignment - 1)) == 0;
}

inline void *allocate(std::size_t bytes) {
    void *p = ::operator new(bytes, std::align_val_t{alignment}, std::nothrow);
    if (p) std::memset(p, 0, bytes);
    assert(aligned(p));
    return p;
}

inline void release(void *p) {
    ::operator delete(p, std::align_val_t{alignment});
}
}
