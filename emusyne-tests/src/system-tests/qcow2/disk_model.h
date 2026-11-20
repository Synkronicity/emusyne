#pragma once
#include <algorithm>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

namespace qcow2_test {

// A disk's expected bytes: a flat array kept in 64 KiB chunks, an absent chunk all zeros, so a
// 2 TB disk with little written costs little.
struct disk_model {
    static constexpr u64 chunk_bytes = 65536;
    u64 size{};
    std::map<u64, std::vector<u8>> chunks;

    void write(u64 offset, std::span<const u8> in) {
        while (!in.empty()) {
            const u64 index = offset / chunk_bytes;
            const u64 within = offset % chunk_bytes;
            const u64 n = std::min<u64>(in.size(), chunk_bytes - within);
            std::vector<u8> &chunk = chunks[index];
            if (chunk.empty()) chunk.assign(chunk_bytes, 0);
            std::memcpy(chunk.data() + within, in.data(), n);
            offset += n;
            in = in.subspan(n);
        }
    }

    void fill(u64 offset, u64 bytes, u8 value) {
        const std::vector<u8> block(std::min<u64>(bytes, chunk_bytes), value);
        while (bytes) {
            const u64 n = std::min<u64>(bytes, block.size());
            if (value || chunks.count(offset / chunk_bytes) || chunks.count((offset + n - 1) / chunk_bytes))
                write(offset, std::span(block.data(), n));
            offset += n;
            bytes -= n;
        }
    }

    void read(u64 offset, std::span<u8> out) const {
        while (!out.empty()) {
            const u64 index = offset / chunk_bytes;
            const u64 within = offset % chunk_bytes;
            const u64 n = std::min<u64>(out.size(), chunk_bytes - within);
            const auto found = chunks.find(index);
            if (found == chunks.end()) std::memset(out.data(), 0, n);
            else std::memcpy(out.data(), found->second.data() + within, n);
            offset += n;
            out = out.subspan(n);
        }
    }

    [[nodiscard]] std::vector<u8> bytes(u64 offset, u64 length) const {
        std::vector<u8> out(length);
        read(offset, out);
        return out;
    }
};

// An image's expected disks: the live one and each internal snapshot's, by name.
struct image_model {
    disk_model live;
    std::map<std::string, disk_model> snapshots;
    void snapshot(const std::string &name) { snapshots[name] = live; }
};

} // namespace qcow2_test
