#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <unordered_map>

#include "qcow2_image.h"

namespace qcow2 {

namespace {

struct FULL_SYNCS {
    bool &flag;
    explicit FULL_SYNCS(bool &full) : flag(full) { flag = true; }
    ~FULL_SYNCS() { flag = false; }
    FULL_SYNCS(const FULL_SYNCS &) = delete;
    FULL_SYNCS &operator=(const FULL_SYNCS &) = delete;
};

constexpr u32 known_extra_bytes = 24;

u64 round8(u64 value) {
    return (value + 7) & ~7ull;
}

std::vector<u8> serialize(const std::vector<snapshot> &table) {
    std::vector<u8> out;
    for (const snapshot &s : table) {
        out.resize(round8(out.size()), 0);
        const u64 extra = std::max<u64>(known_extra_bytes, known_extra_bytes + s.unknown_extra.size());
        const u64 at = out.size();
        out.resize(at + snapshot_entry_bytes + extra + s.id.size() + s.name.size(), 0);
        u8 *e = &out[at];
        put_be(e, s.l1_table_offset, 8);
        put_be(e + 8, s.l1_size, 4);
        put_be(e + 12, s.id.size(), 2);
        put_be(e + 14, s.name.size(), 2);
        put_be(e + 16, s.date_sec, 4);
        put_be(e + 20, s.date_nsec, 4);
        put_be(e + 24, s.vm_clock_nsec, 8);
        put_be(e + 32, s.vm_state_size <= 0xffff'ffff ? s.vm_state_size : 0, 4);
        put_be(e + 36, extra, 4);
        put_be(e + 40, s.vm_state_size, 8);
        put_be(e + 48, s.disk_size, 8);
        put_be(e + 56, s.icount, 8);
        u8 *tail = e + snapshot_entry_bytes + known_extra_bytes;
        if (!s.unknown_extra.empty()) std::memcpy(tail, s.unknown_extra.data(), s.unknown_extra.size());
        tail += s.unknown_extra.size();
        std::memcpy(tail, s.id.data(), s.id.size());
        std::memcpy(tail + s.id.size(), s.name.data(), s.name.size());
    }
    return out;
}

bool count_clusters(std::unordered_map<u64, u64> &counts, u64 offset, u64 bytes, u64 cluster, u64 end) {
    for (u64 c = offset / cluster; c <= (offset + bytes - 1) / cluster; ++c) {
        if (c >= end) return false;
        ++counts[c];
    }
    return true;
}

} // namespace

bool image::prepare_snapshot_change() {
    if (!write_enabled) return fail("the image is open read-only");
    if (write_broken) return fail("an earlier change failed: " + last_error);
    if (data_file) return fail("snapshots are not supported with an external data file");
    return begin_change() && flush();
}

bool image::tree_counts(const std::vector<u64> &l1, bool apply) {
    const u64 cluster = geo.cluster_size;
    const u64 end = used_clusters();
    std::unordered_map<u64, u64> added;
    for (u64 l1_entry : l1) {
        const u64 table = l1_entry & l1e_offset_mask;
        if (!table) continue;
        bool inside = count_clusters(added, table, cluster, cluster, end);
        for (u64 n = 0; n < geo.l2_entries && inside; ++n) {
            L2E e;
            if (!read_l2(table, n, e)) return write_failure(last_error);
            if (e.entry & oflag_compressed) {
                const u64 coffset = e.entry & geo.coffset_mask;
                const u64 sectors = ((e.entry >> geo.csize_shift) & geo.csize_mask) + 1;
                inside = count_clusters(added, coffset, sectors * 512 - (coffset & 511), cluster, end);
            } else if ((e.entry & l2e_offset_mask) && !data_file) {
                inside = count_clusters(added, e.entry & l2e_offset_mask, cluster, cluster, end);
            }
        }
        if (!inside) return fail("the image references clusters past its end");
    }
    for (const auto &[c, n] : added) {
        u64 value;
        if (!refcount(c, value)) return write_failure(last_error);
        if (value + n > geo.refcount_max) {
            return fail("a snapshot would overflow the image's " + std::to_string(geo.refcount_bits) +
                        "-bit refcounts");
        }
        if (apply && !set_refcount(c, value + n)) return false;
    }
    return true;
}

bool image::check_tree_references(const std::vector<u64> &l1) {
    return tree_counts(l1, false);
}

bool image::add_tree_references(const std::vector<u64> &l1) {
    return tree_counts(l1, false) && tree_counts(l1, true);
}

bool image::drop_tree_references(const std::vector<u64> &l1) {
    for (u64 l1_entry : l1) {
        const u64 table = l1_entry & l1e_offset_mask;
        if (!table) continue;
        queue_free(table, geo.cluster_size, true);
        for (u64 n = 0; n < geo.l2_entries; ++n) {
            L2E e;
            if (!read_l2(table, n, e)) return write_failure(last_error);
            queue_entry_free(e.entry, true);
        }
    }
    return true;
}

// OFLAG_COPIED off in every L2 entry a tree reaches: after a snapshot shares them, none has a
// refcount of 1.
bool image::clear_copied(const std::vector<u64> &l1) {
    std::set<u64> seen;
    for (u64 l1_entry : l1) {
        const u64 table = l1_entry & l1e_offset_mask;
        if (!table || !seen.insert(table).second) continue;
        for (u64 n = 0; n < geo.l2_entries; ++n) {
            L2E e;
            if (!read_l2(table, n, e)) return write_failure(last_error);
            if (!(e.entry & oflag_copied) || (e.entry & oflag_compressed)) continue;
            e.entry &= ~oflag_copied;
            if (!write_l2(table, n, e)) return write_failure(last_error);
        }
    }
    return true;
}

bool image::write_snapshot_table(const std::vector<snapshot> &next) {
    const std::vector<u8> bytes = serialize(next);
    if (bytes.size() > max_snapshot_table_bytes) return fail("snapshot table too large");
    const u64 cluster = geo.cluster_size;
    u64 offset = 0;
    if (!bytes.empty()) {
        if (!allocate((bytes.size() + cluster - 1) / cluster, offset) || !write_direct(offset, bytes)) return false;
    }
    if (!writeback()) return false;
    u8 field[12];
    put_be(field, next.size(), 4);
    put_be(field + 4, offset, 8);
    if (!write_header(60, field)) return false;
    queue_free(hdr.snapshots_offset, snapshot_table_bytes, true);
    hdr.nb_snapshots = static_cast<u32>(next.size());
    hdr.snapshots_offset = offset;
    snapshot_table_bytes = bytes.size();
    snaps = next;
    snapshot_view.snapshot = -1;
    return true;
}

bool image::create_snapshot(const snapshot_request &request) {
    const FULL_SYNCS durable(full_syncs);
    if (!prepare_snapshot_change()) return false;
    if (snaps.size() >= max_snapshots) return fail("the image has the most snapshots it can hold");
    if (request.name.size() > 0xffff) return fail("snapshot name too long");
    u64 id = 0;
    for (const snapshot &s : snaps) id = std::max<u64>(id, std::strtoull(s.id.c_str(), nullptr, 10));
    if (!check_tree_references(live.l1)) return false;
    const bool mark = hdr.version >= 3;
    if (mark && !set_dirty_bit(true)) return false;
    if (!clear_copied(live.l1)) return false;
    for (u64 i = 0; i < live.l1.size(); ++i) {
        if (!(live.l1[i] & oflag_copied)) continue;
        live.l1[i] &= ~oflag_copied;
        dirty_l1.insert(i);
    }
    if (!writeback() || !add_tree_references(live.l1)) return false;
    snapshot s;
    s.id = std::to_string(id + 1);
    s.name = request.name;
    s.l1_size = static_cast<u32>(live.l1.size());
    s.date_sec = request.date_sec;
    s.date_nsec = request.date_nsec;
    s.vm_clock_nsec = request.vm_clock_nsec;
    s.disk_size = disk_bytes;
    s.extra_data_size = known_extra_bytes;
    if (s.l1_size) {
        std::vector<u8> copy(live.l1.size() * 8);
        for (u64 i = 0; i < live.l1.size(); ++i) put_be(&copy[i * 8], live.l1[i], 8);
        const u64 cluster = geo.cluster_size;
        const u64 clusters = (copy.size() + cluster - 1) / cluster;
        if (!allocate(clusters, s.l1_table_offset) || !write_direct(s.l1_table_offset, copy)) return false;
    }
    std::vector<snapshot> next = snaps;
    next.push_back(s);
    return write_snapshot_table(next) && commit() && (!mark || set_dirty_bit(false)) && flush();
}

bool image::drop_snapshots(const std::vector<snapshot> &gone) {
    const bool mark = hdr.version >= 3;
    if (mark && !set_dirty_bit(true)) return false;
    for (const snapshot &s : gone) {
        std::vector<u64> l1;
        if (!load_snapshot_l1(s, l1)) return write_failure(last_error);
        if (!drop_tree_references(l1)) return false;
        queue_free(s.l1_table_offset, u64{s.l1_size} * 8, true);
    }
    if (!commit() || !refresh_copied() || !commit()) return false;
    return !mark || set_dirty_bit(false);
}

bool image::delete_snapshot(u32 index) {
    const FULL_SYNCS durable(full_syncs);
    if (index >= snaps.size()) return fail("no snapshot " + std::to_string(index));
    if (!prepare_snapshot_change()) return false;
    const std::vector<snapshot> gone{snaps[index]};
    std::vector<snapshot> next = snaps;
    next.erase(next.begin() + index);
    return write_snapshot_table(next) && drop_snapshots(gone) && flush();
}

bool image::delete_all_snapshots() {
    const FULL_SYNCS durable(full_syncs);
    if (!prepare_snapshot_change()) return false;
    if (snaps.empty()) return true;
    const std::vector<snapshot> gone = snaps;
    return write_snapshot_table({}) && drop_snapshots(gone) && flush();
}

bool image::goto_snapshot(u32 index) {
    const FULL_SYNCS durable(full_syncs);
    if (index >= snaps.size()) return fail("no snapshot " + std::to_string(index));
    if (!prepare_snapshot_change()) return false;
    const snapshot &s = snaps[index];
    if (s.disk_size != disk_bytes) return fail("the snapshot's disk is a different size");
    const u64 cluster = geo.cluster_size;
    std::vector<u64> l1;
    if (!load_snapshot_l1(s, l1)) return false;
    if (!add_tree_references(l1) || !clear_copied(l1)) return false;
    for (u64 &entry : l1) entry &= ~oflag_copied;
    l1.resize(std::max(l1.size(), live.l1.size()), 0);
    std::vector<u8> bytes(l1.size() * 8);
    for (u64 i = 0; i < l1.size(); ++i) put_be(&bytes[i * 8], l1[i], 8);
    u64 offset = 0;
    if (!bytes.empty()) {
        if (!allocate((bytes.size() + cluster - 1) / cluster, offset) || !write_direct(offset, bytes)) return false;
    }
    if (!writeback()) return false;
    u8 field[12];
    put_be(field, l1.size(), 4);
    put_be(field + 4, offset, 8);
    if (!write_header(36, field)) return false;
    const std::vector<u64> old = live.l1;
    const u64 old_offset = hdr.l1_table_offset;
    hdr.l1_size = static_cast<u32>(l1.size());
    hdr.l1_table_offset = offset;
    live.l1 = std::move(l1);
    dirty_l1.clear();
    compressed_valid = false;
    snapshot_view.snapshot = -1;
    if (!drop_tree_references(old)) return false;
    queue_free(old_offset, old.size() * 8, true);
    return commit() && refresh_copied() && commit() && flush();
}

} // namespace qcow2
