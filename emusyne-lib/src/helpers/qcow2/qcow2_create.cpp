#include <cstring>

#include "qcow2_image.h"

// The header: version 3, the compression-type byte padded to 112 bytes. Every L1 entry is zero, so
// no cluster of the disk is allocated.
namespace qcow2 {

namespace {

constexpr u32 new_cluster_bits = 16;
constexpr u32 new_refcount_order = 4;
constexpr u32 new_header_length = 112;
constexpr u32 feature_entry_bytes = 48;

struct named_feature {
    u8 type;
    u8 bit;
    const char *name;
};

// Feature types: 0 incompatible, 1 compatible, 2 autoclear.
constexpr named_feature feature_table[]{
    {0, 0, "dirty bit"},          {0, 1, "corrupt bit"},          {0, 2, "external data file"},
    {0, 3, "compression type"},   {0, 4, "extended L2 entries"},  {1, 0, "lazy refcounts"},
    {2, 0, "bitmaps"},            {2, 1, "raw external data"},
};

} // namespace

bool create(file_io &file, u64 size, std::string &error) {
    if (!size || size % 512) {
        error = "a disk's size is a whole number of 512-byte sectors";
        return false;
    }
    if (file.size()) {
        error = "the file is not empty";
        return false;
    }
    header h;
    h.cluster_bits = new_cluster_bits;
    h.refcount_order = new_refcount_order;
    const geometry geo = make_geometry(h);
    const u64 cluster = geo.cluster_size;
    const u64 l1_entries = geo.l1_entries_for(size);
    const u64 l1_bytes = l1_entries * 8;
    if (l1_bytes > max_l1_bytes) {
        error = "a disk of " + std::to_string(size) + " bytes needs a larger L1 table than an image may have";
        return false;
    }
    const u64 l1_clusters = (l1_bytes + cluster - 1) / cluster;
    const u64 used_clusters = 3 + l1_clusters;

    const u64 table_bytes = sizeof feature_table / sizeof feature_table[0] * feature_entry_bytes;
    std::vector<u8> head(new_header_length + 8 + table_bytes + 8);
    u8 *at = head.data();
    put_be(at, header_magic, 4);
    put_be(at + 4, 3, 4);
    put_be(at + 20, new_cluster_bits, 4);
    put_be(at + 24, size, 8);
    put_be(at + 36, l1_entries, 4);
    put_be(at + 40, 3 * cluster, 8);
    put_be(at + 48, cluster, 8);
    put_be(at + 56, 1, 4);
    put_be(at + 96, new_refcount_order, 4);
    put_be(at + 100, new_header_length, 4);
    u8 *extension = at + new_header_length;
    put_be(extension, EXT_feature_table, 4);
    put_be(extension + 4, table_bytes, 4);
    for (u32 n = 0; n < sizeof feature_table / sizeof feature_table[0]; ++n) {
        u8 *entry = extension + 8 + n * feature_entry_bytes;
        entry[0] = feature_table[n].type;
        entry[1] = feature_table[n].bit;
        std::memcpy(entry + 2, feature_table[n].name, std::strlen(feature_table[n].name));
    }
    // The end-of-extensions marker: type 0, length 0.

    u8 table_entry[8];
    put_be(table_entry, 2 * cluster, 8);
    std::vector<u8> block(used_clusters * 2);
    for (u64 n = 0; n < used_clusters; ++n) put_be(&block[n * 2], 1, 2);

    if (!file.write_at(0, head) || !file.write_at(cluster, table_entry) || !file.write_at(2 * cluster, block) ||
        !file.set_size(3 * cluster + l1_bytes) || !file.flush()) {
        error = "the new image could not be written";
        return false;
    }
    return true;
}

} // namespace qcow2
