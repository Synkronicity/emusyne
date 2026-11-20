#pragma once
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

namespace qcow2 {

constexpr u32 header_magic = 0x5146'49fb;
constexpr u32 v2_header_bytes = 72;
constexpr u32 v3_header_bytes = 104;
constexpr u32 min_cluster_bits = 9;
constexpr u32 max_cluster_bits = 21;
constexpr u32 subclusters_per_cluster = 32;

constexpr u64 l1e_offset_mask = 0x00ff'ffff'ffff'fe00;
constexpr u64 l1e_reserved_mask = 0x7f00'0000'0000'01ff;
constexpr u64 l2e_offset_mask = 0x00ff'ffff'ffff'fe00;
constexpr u64 l2e_std_reserved_mask = 0x3f00'0000'0000'01fe;
constexpr u64 reft_offset_mask = 0xffff'ffff'ffff'fe00;
constexpr u64 reft_reserved_mask = 0x1ff;
constexpr u64 oflag_copied = 1ull << 63;
constexpr u64 oflag_compressed = 1ull << 62;
constexpr u64 oflag_zero = 1;
constexpr u64 subcluster_alloc_mask = 0xffff'ffff;
constexpr u64 max_host_offset = (1ull << 56) - 1;

constexpr u64 max_l1_bytes = 32ull << 20;
constexpr u64 max_refcount_table_bytes = 8ull << 20;
constexpr u32 max_snapshots = 65536;
constexpr u32 max_snapshot_extra = 1024;
constexpr u64 max_snapshot_table_bytes = 1024ull * max_snapshots;
constexpr u32 snapshot_entry_bytes = 40;
constexpr u32 max_backing_name = 1023;
constexpr u32 max_bitmaps = 65535;
constexpr u64 max_bitmap_directory_bytes = 1024ull * max_bitmaps;
constexpr u64 max_bitmap_table_entries = 0x800'0000;
constexpr u64 bitmap_entry_offset_mask = 0x00ff'ffff'ffff'fe00;
constexpr u64 bitmap_entry_reserved_mask = 0xff00'0000'0000'01fe;
constexpr u32 bitmap_entry_header_bytes = 24;

enum incompatible_bits : u64 {
    INCOMPAT_dirty = 1,
    INCOMPAT_corrupt = 2,
    INCOMPAT_data_file = 4,
    INCOMPAT_compression = 8,
    INCOMPAT_extended_l2 = 16,
    INCOMPAT_known = 31,
};

enum compatible_bits : u64 {
    COMPAT_lazy_refcounts = 1,
};

enum autoclear_bits : u64 {
    AUTOCLEAR_bitmaps = 1,
    AUTOCLEAR_data_file_raw = 2,
};

enum extension_types : u32 {
    EXT_end = 0,
    EXT_backing_format = 0xe279'2aca,
    EXT_feature_table = 0x6803'f857,
    EXT_bitmaps = 0x2385'2875,
    EXT_crypto = 0x0537'be77,
    EXT_data_file = 0x4441'5441,
};

[[nodiscard]] inline u64 get_be(const u8 *at, u32 bytes) {
    u64 value = 0;
    for (u32 n = 0; n < bytes; ++n) value = (value << 8) | at[n];
    return value;
}

inline void put_be(u8 *at, u64 value, u32 bytes) {
    while (bytes) {
        at[--bytes] = static_cast<u8>(value);
        value >>= 8;
    }
}

// The header as stored: version 2 images hold only its first 72 bytes, and the rest take their
// defaults.
struct header {
    u32 version{};
    u64 backing_file_offset{};
    u32 backing_file_size{};
    u32 cluster_bits{};
    u64 size{};
    u32 crypt_method{};
    u32 l1_size{};
    u64 l1_table_offset{};
    u64 refcount_table_offset{};
    u32 refcount_table_clusters{};
    u32 nb_snapshots{};
    u64 snapshots_offset{};
    u64 incompatible_features{};
    u64 compatible_features{};
    u64 autoclear_features{};
    u32 refcount_order{4};
    u32 header_length{v2_header_bytes};
    u8 compression_type{};
};

struct geometry {
    u32 cluster_bits{};
    u64 cluster_size{};
    bool extended_l2{};
    u32 l2_entry_bytes{8};
    u64 l2_entries{};
    u64 subcluster_size{};
    u32 subcluster_bits{};
    u32 refcount_bits{};
    u64 refcount_max{};
    u64 refcount_block_entries{};
    u32 csize_shift{};
    u64 csize_mask{};
    u64 coffset_mask{};
    [[nodiscard]] u64 cluster_offset(u64 offset) const { return offset & (cluster_size - 1); }
    [[nodiscard]] u64 l1_entries_for(u64 disk_bytes) const;
};

[[nodiscard]] geometry make_geometry(const header &h);

struct feature_name {
    u8 type{};
    u8 bit{};
    std::string name;
};

struct raw_extension {
    u32 type{};
    std::vector<u8> data;
};

struct bitmaps_extension {
    u32 nb_bitmaps{};
    u64 directory_size{};
    u64 directory_offset{};
};

struct bitmap_entry {
    u64 table_offset{};
    u32 table_size{};
    u32 flags{};
    u8 type{};
    u8 granularity_bits{};
    std::string name;
};

[[nodiscard]] bool parse_header(std::span<const u8> bytes, header &out, std::string &error);

[[nodiscard]] bool parse_bitmap_directory(std::span<const u8> bytes, u32 count, u32 cluster_bits, u64 disk_size,
                                          std::vector<bitmap_entry> &out, std::string &error);

} // namespace qcow2
