#include <algorithm>
#include <cinttypes>
#include <cstdio>

#include "qcow2_image.h"

namespace qcow2 {

namespace {

enum cluster_types {
    CT_unallocated,
    CT_zero_plain,
    CT_zero_alloc,
    CT_normal,
    CT_compressed,
};

std::string hex(u64 value) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%" PRIx64, value);
    return text;
}

} // namespace

struct image::CHECKER {
    explicit CHECKER(image &owner, check_report &out) : img(owner), report(out) {}
    image &img;
    check_report &report;
    std::vector<u32> counts;
    u64 limit{};

    void note(std::string text) {
        if (report.messages.size() < check_report::max_messages) report.messages.push_back(std::move(text));
    }

    void corruption(std::string text) {
        ++report.corruptions;
        note(std::move(text));
    }

    void entry_problem(u64 table, u64 index, const char *why) {
        corruption("L2 entry " + std::to_string(index) + " of the table at " + hex(table) + ": " + why);
    }

    cluster_types type_of(u64 entry) const {
        if (entry & oflag_compressed) return CT_compressed;
        if ((entry & oflag_zero) && !img.geo.extended_l2) {
            return (entry & l2e_offset_mask) ? CT_zero_alloc : CT_zero_plain;
        }
        if (!(entry & l2e_offset_mask)) return img.data_file && (entry & oflag_copied) ? CT_normal : CT_unallocated;
        return CT_normal;
    }

    void reference(u64 offset, u64 size) {
        if (!size) return;
        const u64 cluster = img.geo.cluster_size;
        const u64 end = img.file_bytes;
        if (size > ~0ull - offset || (offset + size > end && offset + size - end >= cluster)) {
            ++report.references_outside;
            corruption("reference to " + hex(offset) + "+" + hex(size) + " past the end of the file");
            return;
        }
        const u64 first = offset >> img.geo.cluster_bits;
        const u64 last = (offset + size - 1) >> img.geo.cluster_bits;
        if (last >= counts.size()) counts.resize(last + 1);
        for (u64 n = first; n <= last; ++n) {
            if (counts[n] >= limit) {
                corruption("refcount overflow at cluster " + std::to_string(n));
                continue;
            }
            ++counts[n];
        }
    }

    bool read(u64 offset, std::span<u8> out) {
        if (img.read_clipped(*img.file, img.file_bytes, offset, out)) return true;
        ++report.check_errors;
        note("cannot read " + hex(offset));
        return false;
    }

    void check_l2(u64 table_offset) {
        const geometry &g = img.geo;
        std::vector<u8> table(g.cluster_size);
        if (!read(table_offset, table)) return;
        for (u64 n = 0; n < g.l2_entries; ++n) {
            const u8 *at = table.data() + n * g.l2_entry_bytes;
            const u64 entry = get_be(at, 8);
            const u64 bitmap = g.extended_l2 ? get_be(at + 8, 8) : 0;
            const cluster_types type = type_of(entry);
            if (type != CT_compressed && (entry & l2e_std_reserved_mask)) {
                entry_problem(table_offset, n, "reserved bits set");
            }
            switch (type) {
                case CT_compressed: {
                    if (entry & oflag_copied) entry_problem(table_offset, n, "OFLAG_COPIED on a compressed cluster");
                    if (img.data_file) {
                        entry_problem(table_offset, n, "compressed cluster with a data file");
                        break;
                    }
                    if (bitmap) {
                        entry_problem(table_offset, n, "compressed cluster with a subcluster bitmap");
                        break;
                    }
                    const u64 coffset = entry & g.coffset_mask;
                    const u64 sectors = ((entry >> g.csize_shift) & g.csize_mask) + 1;
                    reference(coffset, sectors * 512 - (coffset & 511));
                    break;
                }
                case CT_zero_alloc:
                case CT_normal: {
                    const u64 host = entry & l2e_offset_mask;
                    if ((bitmap >> 32) & bitmap) entry_problem(table_offset, n, "invalid subcluster bitmap");
                    if (host & (g.cluster_size - 1)) entry_problem(table_offset, n, "offset not cluster aligned");
                    if (!img.data_file) reference(host, g.cluster_size);
                    break;
                }
                case CT_zero_plain:
                    break;
                case CT_unallocated:
                    if (bitmap & subcluster_alloc_mask) {
                        entry_problem(table_offset, n, "allocation bits on an unallocated cluster");
                    }
                    break;
            }
        }
    }

    void check_l1(u64 offset, u32 entries) {
        if (!entries) return;
        reference(offset, u64{entries} * 8);
        std::vector<u8> table(u64{entries} * 8);
        if (!read(offset, table)) return;
        const u64 cluster = img.geo.cluster_size;
        for (u32 n = 0; n < entries; ++n) {
            const u64 entry = get_be(table.data() + u64{n} * 8, 8);
            if (!entry) continue;
            if (entry & l1e_reserved_mask) corruption("L1 entry " + std::to_string(n) + " has reserved bits set");
            const u64 l2 = entry & l1e_offset_mask;
            reference(l2, cluster);
            if (l2 & (cluster - 1)) corruption("L2 table at " + hex(l2) + " is not cluster aligned");
            check_l2(l2);
        }
    }

    void check_bitmaps() {
        if (!img.has_bitmaps) return;
        const bitmaps_extension &ext = img.bitmap_ext;
        const u64 cluster = img.geo.cluster_size;
        reference(ext.directory_offset, ext.directory_size);
        if (!ext.directory_size) {
            corruption("empty bitmap directory");
            return;
        }
        std::vector<u8> directory(ext.directory_size);
        if (!read(ext.directory_offset, directory)) {
            ++report.corruptions;
            return;
        }
        std::vector<bitmap_entry> entries;
        std::string error;
        if (!parse_bitmap_directory(directory, ext.nb_bitmaps, img.geo.cluster_bits, img.disk_bytes, entries, error)) {
            corruption(error);
            return;
        }
        for (const bitmap_entry &b : entries) {
            reference(b.table_offset, u64{b.table_size} * 8);
            std::vector<u8> table(u64{b.table_size} * 8);
            if (!read(b.table_offset, table)) {
                ++report.corruptions;
                return;
            }
            for (u32 n = 0; n < b.table_size; ++n) {
                const u64 entry = get_be(table.data() + u64{n} * 8, 8);
                const u64 offset = entry & bitmap_entry_offset_mask;
                if ((entry & bitmap_entry_reserved_mask) || (offset && ((entry & 1) || (offset & (cluster - 1))))) {
                    corruption("bitmap " + b.name + " table entry " + std::to_string(n) + " is invalid");
                    continue;
                }
                if (offset) reference(offset, cluster);
            }
        }
    }

    void check_refcount_blocks() {
        const u64 cluster = img.geo.cluster_size;
        for (u64 n = 0; n < img.refcount_table.size(); ++n) {
            const u64 entry = img.refcount_table[n];
            const u64 offset = entry & reft_offset_mask;
            const u64 index = offset >> img.geo.cluster_bits;
            if (entry & reft_reserved_mask) {
                corruption("refcount table entry " + std::to_string(n) + " has reserved bits set");
                continue;
            }
            if (offset & (cluster - 1)) {
                corruption("refcount table entry " + std::to_string(n) + " is not cluster aligned");
                continue;
            }
            if (index >= counts.size()) {
                corruption("refcount table entry " + std::to_string(n) + " is outside the image");
                continue;
            }
            if (!offset) continue;
            reference(offset, cluster);
            if (counts[index] != 1) {
                corruption("refcount block " + std::to_string(n) + " has " + std::to_string(counts[index]) +
                           " references");
            }
        }
    }

    void compare() {
        for (u64 n = 0; n < counts.size(); ++n) {
            u64 stored;
            if (!img.refcount(n, stored)) {
                ++report.check_errors;
                note("cannot read the refcount of cluster " + std::to_string(n) + ": " + img.last_error);
                continue;
            }
            const u64 references = counts[n];
            if (stored == references) continue;
            const std::string text = "cluster " + std::to_string(n) + " refcount=" + std::to_string(stored) +
                                     " references=" + std::to_string(references);
            if (stored < references) corruption("ERROR " + text);
            else {
                ++report.leaks;
                note("leaked " + text);
            }
        }
    }

    void check_copied() {
        const geometry &g = img.geo;
        std::vector<u8> table(g.cluster_size);
        for (u64 n = 0; n < img.live.l1.size(); ++n) {
            const u64 entry = img.live.l1[n];
            const u64 l2 = entry & l1e_offset_mask;
            if (!l2) continue;
            u64 stored;
            if (!img.refcount(l2 >> g.cluster_bits, stored)) continue;
            if ((stored == 1) != ((entry & oflag_copied) != 0)) {
                if (stored == 1) ++report.copied_unset;
                corruption("OFLAG_COPIED of L1 entry " + std::to_string(n) + " with refcount " +
                           std::to_string(stored));
            }
            if (!read(l2, table)) return;
            for (u64 i = 0; i < g.l2_entries; ++i) {
                const u64 l2_entry = get_be(table.data() + i * g.l2_entry_bytes, 8);
                const cluster_types type = type_of(l2_entry);
                if (type != CT_normal && type != CT_zero_alloc) continue;
                u64 data_refcount = 1;
                if (!img.data_file && !img.refcount((l2_entry & l2e_offset_mask) >> g.cluster_bits, data_refcount)) {
                    continue;
                }
                if ((data_refcount == 1) != ((l2_entry & oflag_copied) != 0)) {
                    if (data_refcount == 1) ++report.copied_unset;
                    corruption("OFLAG_COPIED of data cluster entry " + hex(l2_entry) + " with refcount " +
                               std::to_string(data_refcount));
                }
            }
        }
    }

    void count_references(bool refcount_structures) {
        const geometry &g = img.geo;
        const header &h = img.hdr;
        counts.assign((img.file_bytes + g.cluster_size - 1) >> g.cluster_bits, 0);
        reference(0, g.cluster_size);
        check_l1(h.l1_table_offset, h.l1_size);
        if (img.data_file && !img.snaps.empty()) corruption("snapshots in an image with a data file");
        for (const snapshot &s : img.snaps) {
            if (s.l1_table_offset & (g.cluster_size - 1)) {
                corruption("snapshot " + s.id + ": L1 table is not cluster aligned");
                continue;
            }
            if (u64{s.l1_size} * 8 > max_l1_bytes) {
                corruption("snapshot " + s.id + ": L1 table too large");
                continue;
            }
            check_l1(s.l1_table_offset, s.l1_size);
        }
        reference(h.snapshots_offset, img.snapshot_table_bytes);
        if (refcount_structures) reference(h.refcount_table_offset, u64{h.refcount_table_clusters} * g.cluster_size);
        check_bitmaps();
        if (refcount_structures) check_refcount_blocks();
    }

    void run() {
        limit = std::min<u64>(img.geo.refcount_max, ~0u);
        if (img.hdr.version >= 3) {
            for (const snapshot &s : img.snaps) {
                if (s.extra_data_size < 16) corruption("snapshot " + s.id + " table entry is incomplete");
            }
        }
        if (!img.load_refcount_table()) {
            ++report.check_errors;
            note(img.last_error);
            return;
        }
        count_references(true);
        compare();
        check_copied();
    }
};

check_report image::check() {
    check_report report;
    if (write_enabled && !write_broken && !commit()) {
        ++report.check_errors;
        report.messages.push_back(last_error);
        return report;
    }
    CHECKER checker(*this, report);
    checker.run();
    return report;
}

bool image::rebuild_refcounts() {
    check_report report;
    CHECKER checker(*this, report);
    checker.limit = ~0u;
    checker.count_references(false);
    if (report.corruptions || report.check_errors) {
        return write_failure("the image is damaged past its refcounts: " +
                             (report.messages.empty() ? std::string() : report.messages[0]));
    }
    const u64 cluster = geo.cluster_size;
    const u64 entries_per_block = geo.refcount_block_entries;
    std::vector<u32> &counts = checker.counts;
    const u64 start = std::max<u64>(counts.size(), (file_bytes + cluster - 1) / cluster);
    u64 table_clusters = 1;
    u64 blocks = 1;
    for (;;) {
        const u64 next_blocks = (start + table_clusters + blocks + entries_per_block - 1) / entries_per_block;
        const u64 next_table = (next_blocks * 8 + cluster - 1) / cluster;
        if (next_blocks <= blocks && next_table <= table_clusters) break;
        blocks = std::max(blocks, next_blocks);
        table_clusters = std::max(table_clusters, next_table);
    }
    if (table_clusters * cluster > max_refcount_table_bytes) return write_failure("refcount table too large");
    const u64 end = start + table_clusters + blocks;
    counts.resize(end, 0);
    for (u64 c = start; c < end; ++c) counts[c] = 1;
    for (u64 c = 0; c < end; ++c) {
        if (counts[c] > geo.refcount_max) {
            return write_failure("cluster " + std::to_string(c) + " has more references than its refcount holds");
        }
    }
    std::vector<u64> table(table_clusters * cluster / 8, 0);
    std::vector<u8> content(cluster);
    for (u64 b = 0; b < blocks; ++b) {
        const u64 block = start + table_clusters + b;
        table[b] = block * cluster;
        std::fill(content.begin(), content.end(), 0);
        for (u64 c = b * entries_per_block; c < std::min(end, (b + 1) * entries_per_block); ++c) {
            const u64 bit = (c % entries_per_block) * geo.refcount_bits;
            if (geo.refcount_bits >= 8) put_be(&content[bit / 8], counts[c], geo.refcount_bits / 8);
            else content[bit / 8] |= static_cast<u8>(counts[c] << (bit % 8));
        }
        if (!write_direct(block * cluster, content)) return false;
    }
    std::vector<u8> bytes(table.size() * 8);
    for (u64 n = 0; n < table.size(); ++n) put_be(&bytes[n * 8], table[n], 8);
    if (!write_direct(start * cluster, bytes) || !sync()) return false;
    u8 field[12];
    put_be(field, start * cluster, 8);
    put_be(field + 8, table_clusters, 4);
    if (!write_header(48, field)) return false;
    hdr.refcount_table_offset = start * cluster;
    hdr.refcount_table_clusters = static_cast<u32>(table_clusters);
    refcount_table = std::move(table);
    refcount_table_loaded = true;
    dirty_refcount_table.clear();
    cache.clear();
    frees.clear();
    alloc_cursor = 0;
    alloc_high = end;
    return refresh_copied() && writeback();
}

} // namespace qcow2
