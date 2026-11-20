#include "resident_disk.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace storage {
namespace {
constexpr u64 max_clusters = 1u << 20;
}

bool resident_disk::load_raw(std::vector<u8> bytes, std::string &error) {
    error.clear();
    if (bytes.empty() || bytes.size() % 512) { error = "raw image must contain whole 512-byte sectors"; return false; }
    resident_disk next; next.size_ = bytes.size();
    const u64 count = (next.size_ + next.cluster_size_ - 1) / next.cluster_size_;
    if (count > max_clusters) { error = "image exceeds resident cluster limit"; return false; }
    next.changed_.resize(count); next.source_ = std::move(bytes);
    *this = std::move(next); return true;
}

const u8 *resident_disk::cluster_data(size_t index) const {
    if (changed_[index]) return changed_[index].get();
    return source_.data() + static_cast<u64>(index) * cluster_size_;
}

bool resident_disk::read(u64 offset, std::span<u8> out) const {
    if (offset > size_ || out.size() > size_ - offset) return false;
    while (!out.empty()) {
        const u32 within = offset % cluster_size_;
        const size_t n = std::min(out.size(), static_cast<size_t>(cluster_size_ - within));
        const auto *source = cluster_data(offset / cluster_size_);
        if (source) std::memcpy(out.data(), source + within, n); else std::memset(out.data(), 0, n);
        offset += n; out = out.subspan(n);
    }
    return true;
}

bool resident_disk::write(u64 offset, std::span<const u8> in) {
    if (offset > size_ || in.size() > size_ - offset) return false;
    while (!in.empty()) {
        const size_t index = offset / cluster_size_;
        const u32 within = offset % cluster_size_;
        const size_t n = std::min(in.size(), static_cast<size_t>(cluster_size_ - within));
        if (!changed_[index]) {
            auto replacement = std::make_unique<u8[]>(cluster_size_);
            if (const auto *source = cluster_data(index))
                std::memcpy(replacement.get(), source, std::min(static_cast<u64>(cluster_size_), size_ - static_cast<u64>(index) * cluster_size_));
            changed_[index] = std::move(replacement); ++dirty_;
        }
        std::memcpy(changed_[index].get() + within, in.data(), n);
        offset += n; in = in.subspan(n);
    }
    return true;
}
}
