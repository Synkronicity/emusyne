#pragma once
#include <map>
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

namespace qcow2_test {

enum synth_kinds {
    SK_data,
    SK_zero,
    SK_compressed,
};

// One guest cluster of a synthetic image.
struct synth_cluster {
    u64 index{};
    synth_kinds kind{SK_data};
    u8 seed{1};
    u32 alloc{~0u}; // extended L2: the subclusters holding data
    u32 zero{}; // extended L2: the subclusters reading as zeros
};

// A qcow2 image this test writes itself, consistent (qemu-img check finds nothing) unless its spec
// asks otherwise.
struct synth_spec {
    u32 version{3};
    u32 cluster_bits{16};
    u64 size{1 << 20};
    u32 refcount_order{4};
    bool extended_l2{};
    bool snapshot{}; // a snapshot sharing every table and cluster, with unknown extra data
    bool trim_tail{}; // the file ends where its last compressed cluster's data does
    std::string backing;
    std::string backing_format;
    std::string data_file; // data clusters at their guest offsets in this external file
    std::vector<synth_cluster> clusters;
    u64 incompatible{}; // ORed into the header's
    u64 compatible{};
    u64 autoclear{};
};

struct synth_image {
    std::vector<u8> image;
    std::vector<u8> data_file;
    std::vector<u8> expected; // the live disk, unallocated clusters as zeros; empty past 64 MB
    u64 refcount_table{};
    u64 refcount_block{};
    u64 l1{};
    u64 l1_entries{};
    u64 snapshot_table{};
    u64 snapshot_l1{};
    std::vector<u64> l2_tables;
    std::map<u64, u64> hosts; // guest cluster -> its data's host offset (compressed: the data's start)
};

// The byte at a guest offset of a cluster written with this seed.
[[nodiscard]] u8 pattern(u8 seed, u64 offset);
// Raw deflate data (stored blocks) holding bytes.
[[nodiscard]] std::vector<u8> deflate_stored(std::span<const u8> bytes);
[[nodiscard]] synth_image build_image(const synth_spec &spec);

} // namespace qcow2_test
