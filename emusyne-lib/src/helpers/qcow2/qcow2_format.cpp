#include <bit>

#include "qcow2_format.h"

namespace qcow2 {

namespace {

constexpr u32 bitmap_max_name = 1023;
constexpr u32 bitmap_min_granularity = 9;
constexpr u32 bitmap_max_granularity = 31;
constexpr u32 bitmap_reserved_flags = 0xffff'fffc;
constexpr u32 bitmap_flag_in_use = 1;
constexpr u64 bitmap_max_phys_bytes = 0x2000'0000;

u64 round8(u64 value) {
    return (value + 7) & ~7ull;
}

} // namespace

u64 geometry::l1_entries_for(u64 disk_bytes) const {
    const u32 shift = cluster_bits + static_cast<u32>(std::countr_zero(l2_entries));
    return (disk_bytes >> shift) + ((disk_bytes & ((1ull << shift) - 1)) != 0);
}

geometry make_geometry(const header &h) {
    geometry g;
    g.cluster_bits = h.cluster_bits;
    g.cluster_size = 1ull << h.cluster_bits;
    g.extended_l2 = (h.incompatible_features & INCOMPAT_extended_l2) != 0;
    g.l2_entry_bytes = g.extended_l2 ? 16 : 8;
    g.l2_entries = g.cluster_size / g.l2_entry_bytes;
    g.subcluster_size = g.extended_l2 ? g.cluster_size / subclusters_per_cluster : g.cluster_size;
    g.subcluster_bits = static_cast<u32>(std::countr_zero(g.subcluster_size));
    g.refcount_bits = 1u << h.refcount_order;
    g.refcount_max = g.refcount_bits == 64 ? ~0ull : (1ull << g.refcount_bits) - 1;
    g.refcount_block_entries = g.cluster_size * 8 / g.refcount_bits;
    g.csize_shift = 62 - (h.cluster_bits - 8);
    g.csize_mask = (1ull << (h.cluster_bits - 8)) - 1;
    g.coffset_mask = (1ull << g.csize_shift) - 1;
    return g;
}

bool parse_header(std::span<const u8> bytes, header &out, std::string &error) {
    if (bytes.size() < v2_header_bytes || get_be(bytes.data(), 4) != header_magic) {
        error = "not a qcow2 image";
        return false;
    }
    const u8 *at = bytes.data();
    header h;
    h.version = static_cast<u32>(get_be(at + 4, 4));
    h.backing_file_offset = get_be(at + 8, 8);
    h.backing_file_size = static_cast<u32>(get_be(at + 16, 4));
    h.cluster_bits = static_cast<u32>(get_be(at + 20, 4));
    h.size = get_be(at + 24, 8);
    h.crypt_method = static_cast<u32>(get_be(at + 32, 4));
    h.l1_size = static_cast<u32>(get_be(at + 36, 4));
    h.l1_table_offset = get_be(at + 40, 8);
    h.refcount_table_offset = get_be(at + 48, 8);
    h.refcount_table_clusters = static_cast<u32>(get_be(at + 56, 4));
    h.nb_snapshots = static_cast<u32>(get_be(at + 60, 4));
    h.snapshots_offset = get_be(at + 64, 8);
    if (h.version != 2 && h.version != 3) {
        error = "unsupported qcow2 version " + std::to_string(h.version);
        return false;
    }
    if (h.cluster_bits < min_cluster_bits || h.cluster_bits > max_cluster_bits) {
        error = "unsupported cluster size 2^" + std::to_string(h.cluster_bits);
        return false;
    }
    const u64 cluster = 1ull << h.cluster_bits;
    if (h.version == 3) {
        if (bytes.size() < v3_header_bytes) {
            error = "truncated qcow2 header";
            return false;
        }
        h.incompatible_features = get_be(at + 72, 8);
        h.compatible_features = get_be(at + 80, 8);
        h.autoclear_features = get_be(at + 88, 8);
        h.refcount_order = static_cast<u32>(get_be(at + 96, 4));
        h.header_length = static_cast<u32>(get_be(at + 100, 4));
        if (h.header_length < v3_header_bytes) {
            error = "qcow2 header too short";
            return false;
        }
        if (h.header_length > v3_header_bytes) {
            if (bytes.size() <= v3_header_bytes) {
                error = "truncated qcow2 header";
                return false;
            }
            h.compression_type = at[v3_header_bytes];
        }
    }
    if (h.header_length > cluster) {
        error = "qcow2 header exceeds the cluster size";
        return false;
    }
    if (h.backing_file_offset > cluster) {
        error = "invalid backing file offset";
        return false;
    }
    if (h.refcount_order > 6) {
        error = "refcount width over 64 bits";
        return false;
    }
    out = h;
    return true;
}

bool parse_bitmap_directory(std::span<const u8> bytes, u32 count, u32 cluster_bits, u64 disk_size,
                            std::vector<bitmap_entry> &out, std::string &error) {
    std::vector<bitmap_entry> entries;
    u64 at = 0;
    while (at < bytes.size()) {
        if (bytes.size() - at < bitmap_entry_header_bytes) {
            error = "broken bitmap directory";
            return false;
        }
        if (entries.size() == count) {
            error = "more bitmaps than the header extension names";
            return false;
        }
        const u8 *e = bytes.data() + at;
        bitmap_entry entry;
        entry.table_offset = get_be(e, 8);
        entry.table_size = static_cast<u32>(get_be(e + 8, 4));
        entry.flags = static_cast<u32>(get_be(e + 12, 4));
        entry.type = e[16];
        entry.granularity_bits = e[17];
        const u32 name_size = static_cast<u32>(get_be(e + 18, 2));
        const u32 extra_size = static_cast<u32>(get_be(e + 20, 4));
        const u64 entry_bytes = round8(u64{bitmap_entry_header_bytes} + name_size + extra_size);
        if (entry_bytes > bytes.size() - at) {
            error = "broken bitmap directory";
            return false;
        }
        if (extra_size) {
            error = "bitmap extra data is not supported";
            return false;
        }
        const u64 cluster = 1ull << cluster_bits;
        const u64 phys_bytes = u64{entry.table_size} * cluster;
        const bool bad = !entry.table_size || !entry.table_offset || (entry.table_offset & (cluster - 1)) ||
                         entry.table_size > max_bitmap_table_entries ||
                         entry.granularity_bits > bitmap_max_granularity ||
                         entry.granularity_bits < bitmap_min_granularity || (entry.flags & bitmap_reserved_flags) ||
                         name_size > bitmap_max_name || entry.type != 1 || phys_bytes > bitmap_max_phys_bytes ||
                         (!(entry.flags & bitmap_flag_in_use) &&
                          disk_size > ((phys_bytes * 8) << entry.granularity_bits));
        if (bad) {
            error = "a bitmap's directory entry is invalid";
            return false;
        }
        entry.name.assign(reinterpret_cast<const char *>(e + bitmap_entry_header_bytes + extra_size), name_size);
        entries.push_back(std::move(entry));
        at += entry_bytes;
    }
    if (entries.size() != count) {
        error = "fewer bitmaps than the header extension names";
        return false;
    }
    out = std::move(entries);
    return true;
}

} // namespace qcow2
