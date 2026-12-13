#pragma once
#include "helpers/int.h"
#include "helpers/ram_write_log.h"
#include <cstdio>
#include <cstdlib>
#include "helpers/test_env.h"

namespace coherence {
u64 hash_memory(const u8 *memory, u64 memory_size, u64 offset, u64 bytes, u64 hash);

namespace source_check {
#if EMUSYNE_TEST_ENV
inline const bool verify = [] {
    const char *v = test_env("NVXX_VERIFY_WRITE_LOG");
    return v && std::atoi(v) != 0;
}();
#else
inline constexpr bool verify = false;
#endif
struct counts { u64 unhashed{}, hashed{}, missed{}; };
inline counts count;
inline bool logged_unchanged(const u8 *memory, u64 memory_size, u64 base, u64 length, u64 stamp, u64 hash,
                             const char *what) {
    auto &log = jsm::g_ram_write_log;
    if (!stamp || !length || base >= memory_size || length > memory_size - base ||
        !log.unwritten(memory + base, length, stamp)) {
        ++count.hashed;
        return false;
    }
    if (verify && hash_memory(memory, memory_size, base, length, 0) != hash) {
        ++count.missed;
        std::fprintf(stderr, "[nvxx] write log missed a write: %s %08llx + %llu\n", what, static_cast<unsigned long long>(base),
                     static_cast<unsigned long long>(length));
        return false;
    }
    ++count.unhashed;
    return true;
}

inline u64 log_watch(const u8 *memory, u64 memory_size, u64 base, u64 length) {
    auto &log = jsm::g_ram_write_log;
    if (!log.in_session() || !length || base >= memory_size || length > memory_size - base) return 0;
    log.watch(memory + base, length);
    return log.stamp();
}

// differs (optional): where memory is found to differ, the log's stamp from before the look (0 when the log keeps none).
inline bool unchanged(const u8 *memory, u64 memory_size, u64 base, u64 length, u64 &stamp, u64 hash,
                      const char *what, u64 *differs = nullptr) {
    if (logged_unchanged(memory, memory_size, base, length, stamp, hash, what)) return true;
    const u64 watched = log_watch(memory, memory_size, base, length);
    if (hash_memory(memory, memory_size, base, length, 0) != hash) {
        if (differs) *differs = watched;
        return false;
    }
    stamp = watched;
    return true;
}

// Memory found to differ from a hash at a stamp, and unwritten since: it still differs, without hashing it again.
inline bool logged_still_differs(const u8 *memory, u64 memory_size, u64 base, u64 length, u64 differs, u64 hash,
                                 const char *what) {
    auto &log = jsm::g_ram_write_log;
    if (!differs || !length || base >= memory_size || length > memory_size - base ||
        !log.unwritten(memory + base, length, differs))
        return false;
    if (verify && hash_memory(memory, memory_size, base, length, 0) == hash) {
        ++count.missed;
        std::fprintf(stderr, "[nvxx] write log missed a write: %s %08llx + %llu\n", what, static_cast<unsigned long long>(base),
                     static_cast<unsigned long long>(length));
        return false;
    }
    return true;
}
}
}
