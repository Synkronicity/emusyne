#pragma once
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>

#include "helpers/int.h"

namespace qcow2 {

struct file_io {
    virtual ~file_io() = default;
    virtual bool read_at(u64 offset, std::span<u8> out) = 0;
    virtual bool write_at(u64 offset, std::span<const u8> in) = 0;
    virtual bool flush() = 0;
    virtual bool barrier() { return flush(); }
    [[nodiscard]] virtual u64 size() const = 0;
    virtual bool set_size(u64 bytes) = 0;
    virtual bool punch_hole(u64 offset, u64 bytes) = 0;
};

// A file held in memory: the tables of create_raw_view.
struct memory_file final : file_io {
    std::vector<u8> bytes;
    bool read_at(u64 offset, std::span<u8> out) override {
        if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    }
    bool write_at(u64 offset, std::span<const u8> in) override {
        if (offset + in.size() > bytes.size()) bytes.resize(offset + in.size());
        std::copy(in.begin(), in.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        return true;
    }
    bool flush() override { return true; }
    [[nodiscard]] u64 size() const override { return bytes.size(); }
    bool set_size(u64 size) override {
        bytes.resize(size);
        return true;
    }
    bool punch_hole(u64 offset, u64 count) override {
        if (offset < bytes.size()) std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                               std::min<u64>(count, bytes.size() - offset), u8{0});
        return true;
    }
};

enum file_roles {
    FR_backing,
    FR_data,
};

struct file_request {
    file_roles role{};
    std::string_view image_path;
    std::string_view stored_name; // as the image stores it: relative to image_path's directory unless absolute
    bool writable{};
};

using open_file_fn = std::function<std::unique_ptr<file_io>(const file_request &request, std::string &opened_path,
                                                            std::string &error)>;
// Inflates raw deflate data, no zlib header.
using inflate_fn = std::function<bool(std::span<const u8> in, std::span<u8> out)>;

struct open_options {
    open_file_fn open_file;
    inflate_fn inflate;
    u64 cache_bytes{1 << 20};
    u32 max_chain{16};
    bool writable{};
};

} // namespace qcow2
