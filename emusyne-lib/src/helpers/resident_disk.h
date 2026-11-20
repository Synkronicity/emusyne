#pragma once
#include "helpers/int.h"
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace storage {
class resident_disk {
public:
    bool load_raw(std::vector<u8> bytes, std::string &error);
    bool read(u64 offset, std::span<u8> out) const;
    bool write(u64 offset, std::span<const u8> in);
    u64 size() const { return size_; }
    size_t source_bytes() const { return source_.size(); }
    size_t dirty_clusters() const { return dirty_; }
private:
    u64 size_{};
    static constexpr u32 cluster_size_{65536};
    size_t dirty_{};
    std::vector<u8> source_;
    std::vector<std::unique_ptr<u8[]>> changed_;
    const u8 *cluster_data(size_t index) const;
};
}
