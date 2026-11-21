#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace el1 {

class dc_flat_mmu {
public:
    static constexpr uint64_t slot_bytes = 1ull << 32;
    static constexpr size_t slot_count = 16;
    static constexpr uint32_t ram_bytes = 1u << 24;
    using map_fn = bool (*)(void *, uint64_t, const void *, size_t, bool);
    using unmap_fn = bool (*)(void *, uint64_t, size_t);
    using validate_fn = bool (*)(void *, uint32_t, uint32_t, bool, uint32_t &);
    struct statistics {
        uint64_t maps{}, full_flushes{}, selective_flushes{}, checked{}, kept{},
                 revoked{}, dormant_evictions{}, asid_evictions{};
    } stats;

    void initialize(uint64_t pool, const uint8_t *ram, void *opaque,
                    map_fn map, unmap_fn unmap, validate_fn validate = nullptr) {
        pool_ = pool; ram_ = ram; opaque_ = opaque; map_ = map; unmap_ = unmap;
        validate_ = validate; stats = {};
        owners_.fill(-1); current_ = 0; victim_ = 0;
        stale_.fill(false);
        for (auto &pages : pages_) pages.clear();
    }

    bool select(uint32_t asid) {
        if (asid > 255) return false;
        for (size_t s = 0; s < slot_count; ++s)
            if (owners_[s] == static_cast<int>(asid)) {
                if (stale_[s]) {
                    if (!evict(s)) return false;
                    ++stats.dormant_evictions;
                }
                current_ = s; return true;
            }
        size_t s = 0;
        while (s < slot_count && owners_[s] != -1) ++s;
        if (s == slot_count) {
            s = victim_;
            if (!evict(s)) return false;
            ++stats.asid_evictions;
            victim_ = (victim_ + 1) % slot_count;
        }
        owners_[s] = static_cast<int>(asid); current_ = s;
        return true;
    }

    uint64_t base() const { return pool_ + current_ * slot_bytes; }
    bool map(uint32_t va, uint32_t pa, uint8_t pr, uint32_t bytes) {
        if (!bytes || ((static_cast<uint64_t>(va) | pa | bytes) & 4095) ||
            static_cast<uint64_t>(va) + bytes > slot_bytes || owners_[current_] < 0) return false;
        // The 16MB RAM mirrors may wrap within a larger guest mapping.
        uint64_t address = base() + va;
        uint32_t physical = pa & (ram_bytes - 1);
        while (bytes) {
            const size_t n = std::min(bytes, ram_bytes - physical);
            if (!map_(opaque_, address, ram_ + physical, n, (pr & 2) != 0)) return false;
            for (size_t i = 0; i < n; i += 4096) {
                const auto v = static_cast<uint32_t>(address + i - base());
                const auto p = static_cast<uint32_t>(physical + i);
                page entry{p, 0, (pr & 2) != 0, false};
                entry.validated = validate_ && validate_(opaque_, v, p, entry.writable, entry.cookie);
                pages_[current_][v] = entry;
                ++stats.maps;
            }
            address += n; bytes -= static_cast<uint32_t>(n); physical = 0;
        }
        return true;
    }

    bool unmap(uint32_t va, uint32_t bytes) {
        if (!bytes) return true;
        const uint64_t begin = static_cast<uint64_t>(va) & ~4095ull;
        const uint64_t end = (static_cast<uint64_t>(va) + bytes + 4095) & ~4095ull;
        for (size_t s = 0; s < slot_count; ++s) {
            if (owners_[s] < 0) continue;
            if (!unmap_(opaque_, pool_ + s * slot_bytes + begin,
                        std::min(end, slot_bytes) - begin)) return false;
            if (end > slot_bytes && !unmap_(opaque_, pool_ + s * slot_bytes,
                                           end - slot_bytes)) return false;
            for (uint64_t v = begin; v < end; v += 4096)
                pages_[s].erase(static_cast<uint32_t>(v));
        }
        return true;
    }

    bool flush() {
        if (!unmap_(opaque_, pool_, slot_count * slot_bytes)) return false;
        for (auto &pages : pages_) pages.clear();
        stale_.fill(false);
        ++stats.full_flushes;
        return true;
    }

    bool invalidate(bool retain) {
        if (!retain || !validate_ || owners_[current_] < 0) return flush();
        ++stats.selective_flushes;
        for (size_t s = 0; s < slot_count; ++s)
            if (s != current_ && owners_[s] >= 0) stale_[s] = true;
        auto &pages = pages_[current_];
        for (auto it = pages.begin(); it != pages.end();) {
            const auto &p = it->second;
            uint32_t cookie = 0;
            ++stats.checked;
            if (p.validated && validate_(opaque_, it->first, p.physical, p.writable, cookie)
                && cookie == p.cookie) {
                ++stats.kept; ++it;
            } else {
                if (!unmap_(opaque_, base() + it->first, 4096)) return false;
                ++stats.revoked;
                it = pages.erase(it);
            }
        }
        return true;
    }
private:
    struct page { uint32_t physical, cookie; bool writable, validated; };
    bool evict(size_t slot) {
        if (!unmap_(opaque_, pool_ + slot * slot_bytes, slot_bytes)) return false;
        pages_[slot].clear(); stale_[slot] = false;
        return true;
    }
    uint64_t pool_{};
    const uint8_t *ram_{};
    void *opaque_{};
    map_fn map_{};
    unmap_fn unmap_{};
    validate_fn validate_{};
    std::array<int, slot_count> owners_{};
    std::array<bool, slot_count> stale_{};
    std::array<std::unordered_map<uint32_t, page>, slot_count> pages_;
    size_t current_{}, victim_{};
};
} // namespace el1
