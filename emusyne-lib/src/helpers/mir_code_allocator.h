#pragma once
#include <mutex>

struct MIR_code_alloc;

namespace jsm::mir_code {
inline std::mutex selection_mutex;
inline MIR_code_alloc *selected_allocator{};
inline bool selection_frozen{};
inline bool select_allocator(MIR_code_alloc *allocator) {
    std::lock_guard lock(selection_mutex);
    if (selection_frozen || selected_allocator) return false;
    selected_allocator = allocator;
    return true;
}

inline MIR_code_alloc *allocator() {
    std::lock_guard lock(selection_mutex);
    selection_frozen = true;
    return selected_allocator;
}

inline thread_local bool host_thread{};
inline MIR_code_alloc *allocator_for_this_thread() { return host_thread ? nullptr : allocator(); }
inline bool (*prepare_compiler_thread)(){};

inline MIR_code_alloc *sh4_selected_allocator{};
inline void select_sh4_allocator(MIR_code_alloc *allocator) {
    std::lock_guard lock(selection_mutex);
    if (selection_frozen || sh4_selected_allocator) return;
    sh4_selected_allocator = allocator;
}

inline MIR_code_alloc *sh4_allocator() {
    std::lock_guard lock(selection_mutex);
    return sh4_selected_allocator;
}
} // namespace jsm::mir_code
