#pragma once
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "helpers/int.h"

inline void report_unmodelled(const char *area, const char *what, u64 value = ~u64{0}) {
    static std::mutex lock;
    static std::set<std::pair<std::string, u64>> said;
    std::lock_guard guard(lock);
    if (!said.emplace(std::string(area) + '\0' + what, value).second) return;
    if (value == ~u64{0}) std::fprintf(stderr, "\n[unmodelled] %s: %s\n", area, what);
    else std::fprintf(stderr, "\n[unmodelled] %s: %s (%llxh)\n", area, what, static_cast<unsigned long long>(value));
}
