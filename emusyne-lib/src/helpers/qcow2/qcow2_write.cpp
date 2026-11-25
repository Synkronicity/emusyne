#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "qcow2_image.h"

namespace qcow2 {

namespace {

std::string hex(u64 value) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%" PRIx64, value);
    return text;
}

} // namespace

bool image::write_failure(std::string why) {
    write_broken = true;
    return fail(std::move(why));
}

u8 *image::mutable_entry(u64 table, u64 byte, slice_kinds kind) {
    u8 *at = table_entry(table, byte);
    if (!at) return nullptr;
    const u32 slice = cache.slice_bytes();
    cache.mark_dirty(table + byte - byte % slice, kind);
    return at;
}

bool image::read_l2(u64 table, u64 index, L2E &out) {
    const u8 *at = table_entry(table, index * geo.l2_entry_bytes);
    if (!at) return false;
    out.entry = get_be(at, 8);
    out.bitmap = geo.extended_l2 ? get_be(at + 8, 8) : 0;
    return true;
}

bool image::write_l2(u64 table, u64 index, const L2E &value) {
    if (table >= file_bytes) return write_failure("L2 table at " + hex(table) + " is past the end of the file");
    u8 *at = mutable_entry(table, index * geo.l2_entry_bytes, SLICE_table);
    if (!at) return false;
    put_be(at, value.entry, 8);
    if (geo.extended_l2) put_be(at + 8, value.bitmap, 8);
    return true;
}

bool image::claimed_cluster(u64 cluster) const {
    return std::find(claimed.begin(), claimed.end(), cluster) != claimed.end();
}

u64 image::used_clusters() const {
    return std::max(alloc_high, (file_bytes + geo.cluster_size - 1) / geo.cluster_size);
}

bool image::set_refcount(u64 cluster, u64 value) {
    if (value > geo.refcount_max) return write_failure("refcount overflow at cluster " + std::to_string(cluster));
    if (cluster >= used_clusters() && !claimed_cluster(cluster)) {
        return write_failure("a refcount for cluster " + std::to_string(cluster) + ", past the end of the file");
    }
    const u64 index = cluster / geo.refcount_block_entries;
    if (!ensure_block(index)) return false;
    const u64 block = refcount_table[index] & reft_offset_mask;
    if (block >= file_bytes) return write_failure("refcount block at " + hex(block) + " is past the end of the file");
    const u64 bit = (cluster % geo.refcount_block_entries) * geo.refcount_bits;
    u8 *at = mutable_entry(block, bit / 8, SLICE_refcount);
    if (!at) return write_failure(last_error);
    if (geo.refcount_bits >= 8) {
        put_be(at, value, geo.refcount_bits / 8);
    } else {
        const u8 mask = static_cast<u8>(geo.refcount_max << (bit % 8));
        *at = static_cast<u8>((*at & ~mask) | ((value << (bit % 8)) & mask));
    }
    return true;
}

bool image::find_free(u64 count, u64 &first) {
    const u64 coverage = refcount_table.size() * geo.refcount_block_entries;
    const u64 used_end = used_clusters();
    u64 run = 0;
    u64 start = 0;
    u64 lowest = ~0ull;
    for (u64 c = alloc_cursor;; ++c) {
        bool free = !claimed_cluster(c);
        if (free && c < coverage && c < used_end) {
            u64 value;
            if (!refcount(c, value)) return write_failure(last_error);
            free = value == 0;
        }
        if (!free) {
            run = 0;
            continue;
        }
        if (lowest == ~0ull) lowest = c;
        if (!run) start = c;
        if (++run == count) break;
    }
    first = start;
    alloc_cursor = count == 1 ? start + 1 : lowest;
    return true;
}

bool image::allocate(u64 count, u64 &offset) {
    u64 first;
    if (!find_free(count, first)) return false;
    for (u64 n = 0; n < count; ++n) claimed.push_back(first + n);
    bool ok = true;
    for (u64 n = 0; n < count && ok; ++n) ok = set_refcount(first + n, 1);
    claimed.resize(claimed.size() - count);
    if (!ok) return false;
    const u64 cluster = geo.cluster_size;
    cache.drop_range(first * cluster, count * cluster);
    alloc_high = std::max(alloc_high, first + count);
    offset = first * cluster;
    return true;
}

// A missing refcount block counts nothing, so every cluster in its range is free.
bool image::ensure_block(u64 table_index) {
    if (table_index >= refcount_table.size() && !grow_refcount_table(table_index)) return false;
    if (refcount_table[table_index] & reft_offset_mask) return true;
    const u64 entries = geo.refcount_block_entries;
    const u64 cluster = geo.cluster_size;
    u64 block = ~0ull;
    for (u64 c = table_index * entries; c < (table_index + 1) * entries; ++c) {
        if (!claimed_cluster(c)) {
            block = c;
            break;
        }
    }
    std::vector<u8> content(cluster, 0);
    if (block == ~0ull) {
        u64 offset;
        if (!allocate(1, offset)) return false;
        block = offset / cluster;
    } else {
        const u64 bit = (block % entries) * geo.refcount_bits;
        if (geo.refcount_bits >= 8) put_be(&content[bit / 8], 1, geo.refcount_bits / 8);
        else content[bit / 8] = static_cast<u8>(1u << (bit % 8));
        cache.drop_range(block * cluster, cluster);
        alloc_high = std::max(alloc_high, block + 1);
    }
    if (!write_direct(block * cluster, content)) return false;
    refcount_table[table_index] = block * cluster;
    dirty_refcount_table.insert(table_index);
    return true;
}

bool image::grow_refcount_table(u64 need_index) {
    if (!settle_epoch()) return false;
    const u64 cluster = geo.cluster_size;
    const u64 entries_per_block = geo.refcount_block_entries;
    const u64 old_entries = refcount_table.size();
    u64 start = std::max({(file_bytes + cluster - 1) / cluster, alloc_high, old_entries * entries_per_block});
    for (u64 c : claimed) start = std::max(start, c + 1);
    u64 table_clusters = 1;
    u64 blocks = 1;
    u64 entries = 0;
    for (;;) {
        const u64 end = start + table_clusters + blocks;
        entries = std::max({need_index + 1, old_entries * 2, (end + entries_per_block - 1) / entries_per_block});
        const u64 next_table = (entries * 8 + cluster - 1) / cluster;
        const u64 next_blocks = (start + next_table + blocks - 1) / entries_per_block - start / entries_per_block + 1;
        if (next_table <= table_clusters && next_blocks <= blocks) break;
        table_clusters = std::max(table_clusters, next_table);
        blocks = std::max(blocks, next_blocks);
    }
    if (table_clusters * cluster > max_refcount_table_bytes) return write_failure("refcount table too large");
    const u64 area_end = start + table_clusters + blocks;
    std::vector<u64> table(table_clusters * cluster / 8, 0);
    std::copy(refcount_table.begin(), refcount_table.end(), table.begin());
    const u64 first_index = start / entries_per_block;
    std::vector<u8> content(cluster);
    for (u64 b = 0; b < blocks; ++b) {
        const u64 index = first_index + b;
        const u64 block = start + table_clusters + b;
        table[index] = block * cluster;
        std::fill(content.begin(), content.end(), 0);
        const u64 last = std::min(area_end, (index + 1) * entries_per_block);
        for (u64 c = std::max(start, index * entries_per_block); c < last; ++c) {
            const u64 bit = (c % entries_per_block) * geo.refcount_bits;
            if (geo.refcount_bits >= 8) put_be(&content[bit / 8], 1, geo.refcount_bits / 8);
            else content[bit / 8] |= static_cast<u8>(1u << (bit % 8));
        }
        if (!write_direct(block * cluster, content)) return false;
    }
    std::vector<u8> bytes(table.size() * 8);
    for (u64 n = 0; n < table.size(); ++n) put_be(&bytes[n * 8], table[n], 8);
    cache.drop_range(start * cluster, (area_end - start) * cluster);
    if (!write_direct(start * cluster, bytes) || !sync()) return false;
    u8 field[12];
    put_be(field, start * cluster, 8);
    put_be(field + 8, table_clusters, 4);
    if (!write_header(48, field)) return false;
    queue_free(hdr.refcount_table_offset, u64{hdr.refcount_table_clusters} * cluster, true);
    hdr.refcount_table_offset = start * cluster;
    hdr.refcount_table_clusters = static_cast<u32>(table_clusters);
    refcount_table = std::move(table);
    dirty_refcount_table.clear();
    alloc_high = std::max(alloc_high, area_end);
    return true;
}

bool image::write_direct(u64 offset, std::span<const u8> bytes) {
    if (!file->write_at(offset, bytes)) return write_failure("cannot write the image at " + hex(offset));
    file_bytes = std::max(file_bytes, offset + bytes.size());
    unflushed = undurable = true;
    return true;
}

bool image::write_data(u64 host, std::span<const u8> bytes) {
    if (!data_file) return write_direct(host, bytes);
    if (!data_file->write_at(host, bytes)) return write_failure("cannot write the data file at " + hex(host));
    data_bytes = std::max(data_bytes, host + bytes.size());
    unflushed = undurable = true;
    return true;
}

bool image::write_header(u64 offset, std::span<const u8> bytes) {
    return write_direct(offset, bytes) && sync();
}

bool image::sync() {
    const std::lock_guard<std::mutex> alone(pushing);
    if (push_failed) return write_failure("cannot flush the image");
    if (!(full_syncs ? file->flush() : file->barrier())) return write_failure("cannot flush the image");
    if (data_file && !(full_syncs ? data_file->flush() : data_file->barrier()))
        return write_failure("cannot flush the data file");
    unflushed = false;
    undurable = !full_syncs;
    return true;
}

bool image::settle_epoch() {
    if (epoch_running && epoch_wait) epoch_wait();
    return !epoch_running || fail("a write-back of the image is under way");
}

bool image::barrier_files(bool full) {
    const std::lock_guard<std::mutex> alone(pushing);
    if (push_failed) return false;
    if ((full ? file->flush() : file->barrier()) && (!data_file || (full ? data_file->flush() : data_file->barrier())))
        return true;
    push_failed = true;
    return false;
}

image::epoch_starts image::begin_epoch(EPOCH &epoch) {
    if (!write_enabled || epoch_running) return ES_nothing;
    epoch = {};
    if (write_broken) return ES_failed;
    {
        const std::lock_guard<std::mutex> alone(pushing);
        if (push_failed) {
            static_cast<void>(write_failure("cannot flush the image"));
            return ES_failed;
        }
    }
    const auto copies = [&](slice_kinds kind, std::vector<EPOCH::SLICE> &out) {
        const u32 slice = cache.slice_bytes();
        for (const auto &[at, bytes] : cache.dirty(kind)) out.push_back({at, std::vector<u8>(bytes, bytes + slice)});
    };
    epoch.stamp = cache.newest_stamp();
    copies(SLICE_refcount, epoch.counts);
    copies(SLICE_table, epoch.tables);
    for (u64 index : dirty_refcount_table) epoch.count_entries.emplace_back(index, refcount_table[index]);
    for (u64 index : dirty_l1) epoch.l1_entries.emplace_back(index, live.l1[index]);
    epoch.changes = !epoch.counts.empty() || !epoch.tables.empty() || !epoch.count_entries.empty() ||
                    !epoch.l1_entries.empty();
    epoch.data = unflushed;
    if (!epoch.changes && !epoch.data) return ES_nothing;
    epoch.full = full_syncs;
    epoch.count_table_offset = hdr.refcount_table_offset;
    epoch.l1_offset = hdr.l1_table_offset;
    dirty_refcount_table.clear();
    dirty_l1.clear();
    unflushed = false;
    epoch_running = true;
    epoch_changes = epoch.changes;
    return ES_begun;
}

bool image::write_epoch(const EPOCH &epoch, u32 step) {
    const auto write_slices = [&](const std::vector<EPOCH::SLICE> &slices) {
        for (const EPOCH::SLICE &s : slices) {
            if (!file->write_at(s.at, s.bytes)) return false;
        }
        return true;
    };
    const auto write_entries = [&](const std::vector<std::pair<u64, u64>> &entries, u64 table) {
        for (const auto &[index, value] : entries) {
            u8 entry[8];
            put_be(entry, value, 8);
            if (!file->write_at(table + index * 8, entry)) return false;
        }
        return true;
    };
    switch (step) {
        case 0:
            return !epoch.data || barrier_files(epoch.full);
        case 1:
            if (epoch.counts.empty() && epoch.count_entries.empty()) return true;
            return write_slices(epoch.counts) && write_entries(epoch.count_entries, epoch.count_table_offset) &&
                   barrier_files(epoch.full);
        default:
            if (epoch.tables.empty() && epoch.l1_entries.empty()) return true;
            return write_slices(epoch.tables) && write_entries(epoch.l1_entries, epoch.l1_offset) &&
                   barrier_files(epoch.full);
    }
}

bool image::finish_epoch(EPOCH &epoch, bool written) {
    epoch_running = false;
    epoch_changes = false;
    if (!written) {
        for (const auto &[index, value] : epoch.count_entries) dirty_refcount_table.insert(index);
        for (const auto &[index, value] : epoch.l1_entries) dirty_l1.insert(index);
        unflushed = true;
        return write_failure("cannot write the image's tables");
    }
    cache.mark_clean(SLICE_refcount, epoch.stamp);
    cache.mark_clean(SLICE_table, epoch.stamp);
    if (epoch.changes) ++durable_epoch;
    if (!epoch.full) undurable = true; // a barrier orders, a flush keeps
    return true;
}

bool image::writeback() {
    if (!settle_epoch()) return false;
    const std::vector<std::pair<u64, const u8 *>> counts = cache.dirty(SLICE_refcount);
    const std::vector<std::pair<u64, const u8 *>> tables = cache.dirty(SLICE_table);
    if (counts.empty() && tables.empty() && dirty_l1.empty() && dirty_refcount_table.empty()) {
        return !unflushed || sync();
    }
    const u32 slice = cache.slice_bytes();
    if (unflushed && !sync()) return false;
    if (!counts.empty() || !dirty_refcount_table.empty()) {
        for (const auto &[at, bytes] : counts) {
            if (!file->write_at(at, std::span(bytes, slice))) return write_failure("cannot write a refcount block");
        }
        for (u64 index : dirty_refcount_table) {
            u8 entry[8];
            put_be(entry, refcount_table[index], 8);
            if (!file->write_at(hdr.refcount_table_offset + index * 8, entry)) {
                return write_failure("cannot write the refcount table");
            }
        }
        if (!sync()) return false;
        cache.mark_clean(SLICE_refcount);
        dirty_refcount_table.clear();
    }
    if (!tables.empty() || !dirty_l1.empty()) {
        for (const auto &[at, bytes] : tables) {
            if (!file->write_at(at, std::span(bytes, slice))) return write_failure("cannot write an L2 table");
        }
        for (u64 index : dirty_l1) {
            u8 entry[8];
            put_be(entry, live.l1[index], 8);
            if (!file->write_at(hdr.l1_table_offset + index * 8, entry)) {
                return write_failure("cannot write the L1 table");
            }
        }
        if (!sync()) return false;
        cache.mark_clean(SLICE_table);
        dirty_l1.clear();
    }
    ++durable_epoch;
    return true;
}

void image::queue_free(u64 offset, u64 bytes, bool unlinked) {
    if (!bytes) return;
    const u64 now = durable_epoch + (epoch_running && epoch_changes);
    frees.push_back(FREE{offset, bytes, unlinked ? durable_epoch - 1 : now});
}

void image::queue_entry_free(u64 entry, bool unlinked) {
    if (entry & oflag_compressed) {
        const u64 coffset = entry & geo.coffset_mask;
        const u64 sectors = ((entry >> geo.csize_shift) & geo.csize_mask) + 1;
        queue_free(coffset, sectors * 512 - (coffset & 511), unlinked);
        return;
    }
    const u64 host = entry & l2e_offset_mask;
    if (host && !data_file) queue_free(host, geo.cluster_size, unlinked);
}

bool image::apply_frees() {
    if (epoch_running) return true;
    std::vector<FREE> pending;
    pending.swap(frees);
    const u64 cluster = geo.cluster_size;
    for (const FREE &f : pending) {
        if (f.epoch >= durable_epoch) {
            frees.push_back(f);
            continue;
        }
        for (u64 c = f.offset / cluster; c <= (f.offset + f.bytes - 1) / cluster; ++c) {
            u64 value;
            if (!refcount(c, value)) return write_failure(last_error);
            if (!value) return write_failure("refcount underflow at cluster " + std::to_string(c));
            if (!set_refcount(c, value - 1)) return false;
            if (value > 1) continue;
            cache.drop_range(c * cluster, cluster);
            alloc_cursor = std::min(alloc_cursor, c);
            if (c * cluster < file_bytes) file->punch_hole(c * cluster, std::min(cluster, file_bytes - c * cluster));
        }
    }
    return true;
}

bool image::commit() {
    for (u32 round = 0; round < 4; ++round) {
        if (!writeback() || !apply_frees()) return false;
        if (!cache.dirty_count() && dirty_l1.empty() && dirty_refcount_table.empty()) break;
    }
    return !unflushed || sync();
}

bool image::begin_change() {
    if (changes_begun) return true;
    const u64 kept = hdr.autoclear_features & AUTOCLEAR_data_file_raw;
    if (hdr.version >= 3 && kept != hdr.autoclear_features) {
        u8 field[8];
        put_be(field, kept, 8);
        if (!write_header(88, field)) return false;
        hdr.autoclear_features = kept;
        has_bitmaps = false;
    }
    if (dirty() && (!rebuild_refcounts() || !set_dirty_bit(false))) return false;
    changes_begun = true;
    return true;
}

bool image::set_dirty_bit(bool on) {
    const u64 incompatible =
        on ? hdr.incompatible_features | INCOMPAT_dirty : hdr.incompatible_features & ~u64{INCOMPAT_dirty};
    if (incompatible == hdr.incompatible_features) return true;
    u8 field[8];
    put_be(field, incompatible, 8);
    if (!write_header(72, field)) return false;
    hdr.incompatible_features = incompatible;
    return true;
}

// OFLAG_COPIED set in the active tables exactly where the refcount is 1.
bool image::refresh_copied() {
    const u64 cluster = geo.cluster_size;
    for (u64 i = 0; i < live.l1.size(); ++i) {
        const u64 table = live.l1[i] & l1e_offset_mask;
        if (!table) continue;
        u64 value;
        if (!refcount(table / cluster, value)) return write_failure(last_error);
        const u64 l1_entry = value == 1 ? (live.l1[i] | oflag_copied) : (live.l1[i] & ~oflag_copied);
        if (l1_entry != live.l1[i]) {
            live.l1[i] = l1_entry;
            dirty_l1.insert(i);
        }
        for (u64 n = 0; n < geo.l2_entries; ++n) {
            L2E e;
            if (!read_l2(table, n, e)) return write_failure(last_error);
            const u64 host = e.entry & l2e_offset_mask;
            if ((e.entry & oflag_compressed) || (!host && !(data_file && (e.entry & oflag_copied)))) continue;
            u64 data_refcount = 1;
            if (!data_file && !refcount(host / cluster, data_refcount)) return write_failure(last_error);
            const u64 next = data_refcount == 1 ? (e.entry | oflag_copied) : (e.entry & ~oflag_copied);
            if (next == e.entry) continue;
            e.entry = next;
            if (!write_l2(table, n, e)) return write_failure(last_error);
        }
    }
    return true;
}

bool image::exclusive(u64 entry, u64 host, bool &result) {
    result = false;
    if (data_file) {
        result = true;
        return true;
    }
    if (!(entry & oflag_copied)) return true;
    u64 value;
    if (!refcount(host / geo.cluster_size, value)) return write_failure(last_error);
    result = value == 1;
    return true;
}

bool image::ensure_l2(u64 l1_index, u64 &table) {
    const u64 cluster = geo.cluster_size;
    const u64 l1_entry = live.l1[l1_index];
    if (l1_entry & l1e_reserved_mask) {
        return write_failure("L1 entry " + std::to_string(l1_index) + " has reserved bits set");
    }
    const u64 old = l1_entry & l1e_offset_mask;
    if (old && (old & (cluster - 1))) return write_failure("L2 table at " + hex(old) + " is not cluster aligned");
    if (old && (l1_entry & oflag_copied)) {
        u64 value;
        if (!refcount(old / cluster, value)) return write_failure(last_error);
        if (value == 1) {
            table = old;
            return true;
        }
    }
    std::vector<u8> content(cluster, 0);
    if (old) {
        const u32 slice = cache.slice_bytes();
        for (u64 at = 0; at < cluster; at += slice) {
            const u8 *from = table_entry(old, at);
            if (!from) return write_failure(last_error);
            std::memcpy(&content[at], from, slice);
        }
    }
    u64 fresh;
    if (!allocate(1, fresh) || !write_direct(fresh, content)) return false;
    live.l1[l1_index] = fresh | oflag_copied;
    dirty_l1.insert(l1_index);
    if (old) queue_free(old, cluster);
    table = fresh;
    return true;
}

// As the cluster reads: the backing file's bytes for an unallocated cluster, zeros for a zero one.
bool image::merge_base(u64 cluster, u64 from, u64 bytes, std::span<u8> out) {
    const u64 guest = cluster * geo.cluster_size + from;
    std::memset(out.data(), 0, out.size());
    if (guest >= disk_bytes) return true;
    const u64 n = std::min(bytes, disk_bytes - guest);
    return read_view(live, guest, out.first(n)) || write_failure(last_error);
}

bool image::write_subclusters(u64 cluster, u64 within, std::span<const u8> in, L2E &e, u64 host, bool mine,
                              u64 &new_host) {
    const u64 cluster_bytes = geo.cluster_size;
    const u64 sub = geo.subcluster_size;
    u64 alloc = e.bitmap & subcluster_alloc_mask;
    u64 zero = e.bitmap >> 32;
    u64 target = host;
    if (mine && host >= data_size()) {
        return write_failure("data cluster at " + hex(host) + " is past the end of the file");
    }
    if (!mine) {
        if (data_file) {
            target = cluster * cluster_bytes;
        } else if (!allocate(1, target)) {
            return false;
        }
        for (u32 n = 0; n < subclusters_per_cluster && host && target != host; ++n) {
            if (!(alloc & (1ull << n))) continue;
            u32 last = n;
            while (last + 1 < subclusters_per_cluster && (alloc & (1ull << (last + 1)))) ++last;
            std::vector<u8> copy((u64{last} - n + 1) * sub);
            if (!read_clipped(data_file ? *data_file : *file, data_size(), host + n * sub, copy)) {
                return write_failure("cannot read data at " + hex(host + n * sub));
            }
            if (!write_data(target + n * sub, copy)) return false;
            n = last;
        }
    }
    std::vector<u8> piece(sub);
    const u64 end = within + in.size();
    for (u64 first = within / sub; first * sub < end; ++first) {
        const u64 sub_start = first * sub;
        const u64 from = std::max(within, sub_start);
        const u64 to = std::min(end, sub_start + sub);
        const u64 bit = 1ull << first;
        if ((alloc & bit) || (from == sub_start && to == sub_start + sub)) {
            if (!write_data(target + from, in.subspan(from - within, to - from))) return false;
        } else {
            if (zero & bit) std::memset(piece.data(), 0, sub);
            else if (!merge_base(cluster, sub_start, sub, piece)) return false;
            std::memcpy(piece.data() + (from - sub_start), in.data() + (from - within), to - from);
            if (!write_data(target + sub_start, piece)) return false;
        }
        alloc |= bit;
        zero &= ~bit;
    }
    e.entry = target | oflag_copied;
    e.bitmap = alloc | (zero << 32);
    new_host = target;
    return true;
}

bool image::write_cluster(u64 cluster, u64 within, std::span<const u8> in) {
    const u64 cluster_bytes = geo.cluster_size;
    const u64 l1_index = cluster / geo.l2_entries;
    const u64 l2_index = cluster % geo.l2_entries;
    const u64 guest = cluster * cluster_bytes;
    if (l1_index >= live.l1.size()) return write_failure("the disk passes its L1 table");
    RUN probe;
    if (!map(live, guest + within, 1, probe)) return write_failure(last_error);
    u64 table;
    if (!ensure_l2(l1_index, table)) return false;
    L2E e;
    if (!read_l2(table, l2_index, e)) return write_failure(last_error);
    const L2E old = e;
    const bool compressed = (e.entry & oflag_compressed) != 0;
    const bool external = data_file != nullptr;
    const u64 host = compressed ? 0 : e.entry & l2e_offset_mask;
    const bool allocated = !compressed && (host || (external && (e.entry & oflag_copied)));
    bool mine = false;
    if (allocated && !exclusive(e.entry, host, mine)) return false;
    u64 target = host;
    if (geo.extended_l2 && !compressed) {
        if (!write_subclusters(cluster, within, in, e, host, mine, target)) return false;
    } else {
        const bool zero = !geo.extended_l2 && !compressed && (e.entry & oflag_zero);
        if (allocated && mine && !zero) {
            if (host >= data_size()) {
                return write_failure("data cluster at " + hex(host) + " is past the end of the file");
            }
            return write_data(host + within, in);
        }
        std::vector<u8> &content = cluster_buffer;
        if (in.size() < cluster_bytes && !merge_base(cluster, 0, cluster_bytes, content)) return false;
        std::memcpy(content.data() + within, in.data(), in.size());
        if (external) target = guest;
        else if (!(zero && host && mine) && !allocate(1, target)) return false;
        if (!write_data(target, content)) return false;
        e.entry = target | oflag_copied;
        e.bitmap = compressed && geo.extended_l2 ? subcluster_alloc_mask : 0;
    }
    if (!write_l2(table, l2_index, e)) return write_failure(last_error);
    if (!external && (compressed || (host && target != host))) queue_entry_free(old.entry);
    return true;
}

bool image::write(u64 offset, std::span<const u8> in) {
    if (!write_enabled) return fail("the image is open read-only");
    if (write_broken) return fail("an earlier change failed: " + last_error);
    if (offset > disk_bytes || in.size() > disk_bytes - offset) return fail("write past the end of the disk");
    if (!begin_change()) return false;
    const u64 cluster = geo.cluster_size;
    while (!in.empty()) {
        const u64 within = offset % cluster;
        const u64 n = std::min<u64>(in.size(), cluster - within);
        if (!write_cluster(offset / cluster, within, in.first(n))) {
            write_broken = true;
            return false;
        }
        offset += n;
        in = in.subspan(n);
    }
    return apply_frees();
}

// A discarded cluster reads as zeros: unallocated, or over a backing file the zero flag (in extended L2, every
// subcluster's zero bit). Its host cluster's reference is dropped; one a snapshot still holds stays.
bool image::discard_cluster(u64 cluster, bool backed) {
    const u64 l1_index = cluster / geo.l2_entries;
    const u64 l2_index = cluster % geo.l2_entries;
    if (l1_index >= live.l1.size()) return write_failure("the disk passes its L1 table");
    L2E want;
    if (backed) {
        if (geo.extended_l2) want.bitmap = subcluster_alloc_mask << 32;
        else want.entry = oflag_zero;
    }
    const u64 old_table = live.l1[l1_index] & l1e_offset_mask;
    if (!old_table && !backed) return true;
    L2E e;
    if (old_table) {
        if (!read_l2(old_table, l2_index, e)) return write_failure(last_error);
        // Already zeros with no host cluster: nothing to let go.
        const bool hosted = (e.entry & (oflag_compressed | l2e_offset_mask)) != 0;
        const bool zeros = geo.extended_l2
            ? !(e.bitmap & subcluster_alloc_mask) && (!backed || (e.bitmap >> 32) == subcluster_alloc_mask)
            : (e.entry & oflag_zero) || !backed;
        if (!hosted && zeros) return true;
    }
    u64 table;
    if (!ensure_l2(l1_index, table) || !read_l2(table, l2_index, e)) return write_failure(last_error);
    if (!write_l2(table, l2_index, want)) return write_failure(last_error);
    if (e.entry & (oflag_compressed | l2e_offset_mask)) queue_entry_free(e.entry);
    return true;
}

bool image::discard(u64 offset, u64 bytes) {
    if (!write_enabled) return fail("the image is open read-only");
    if (write_broken) return fail("an earlier change failed: " + last_error);
    if (offset > disk_bytes || bytes > disk_bytes - offset) return fail("discard past the end of the disk");
    const u64 cluster = geo.cluster_size;
    const u64 first = (offset + cluster - 1) / cluster;
    // The disk's last cluster may be partly past its end: a range to the end of the disk takes it whole.
    const u64 end = offset + bytes == disk_bytes ? (disk_bytes + cluster - 1) / cluster : (offset + bytes) / cluster;
    const bool backed = backing_qcow2 || backing_raw;
    // Version 2 has no zero flag to cover a backing file with, and an external data file keeps the disk's
    // clusters where the disk has them: their clusters stay as they are.
    if (first >= end || data_file || (backed && hdr.version < 3 && !geo.extended_l2)) return true;
    if (!begin_change()) return false;
    for (u64 c = first; c < end; ++c) {
        if (!discard_cluster(c, backed)) {
            write_broken = true;
            return false;
        }
    }
    return apply_frees();
}

// Free clusters at the file's end are cut off once nothing refers to them.
bool image::trim_end() {
    // Refcounts left stale by a dirty image (lazy refcounts) cannot say what is free.
    if (!write_enabled || data_file || dirty()) return true;
    const u64 cluster = geo.cluster_size;
    const u64 count = (file_bytes + cluster - 1) / cluster;
    u64 last = count;
    while (last > 1) {
        u64 value;
        if (!refcount(last - 1, value)) return write_failure(last_error);
        if (value || claimed_cluster(last - 1)) break;
        --last;
    }
    if (last == count) return true;
    cache.drop_range(last * cluster, (count - last) * cluster);
    if (!file->set_size(last * cluster)) return write_failure("cannot shorten the image");
    file_bytes = last * cluster;
    alloc_high = std::min(alloc_high, last);
    alloc_cursor = std::min(alloc_cursor, last);
    undurable = true;
    return true;
}

bool image::write_tables() {
    if (!write_enabled) return true;
    if (write_broken) return fail("an earlier change failed: " + last_error);
    {
        const std::lock_guard<std::mutex> alone(pushing);
        if (push_failed) return write_failure("cannot flush the image");
    }
    return commit();
}

bool image::flush() {
    if (!write_tables() || !trim_end()) return false;
    if (!write_enabled || !undurable) return true;
    const std::lock_guard<std::mutex> alone(pushing);
    if (push_failed || !file->flush()) return write_failure("cannot flush the image");
    if (data_file && !data_file->flush()) return write_failure("cannot flush the data file");
    undurable = false;
    return true;
}

bool image::close() {
    const bool flushed = flush();
    write_enabled = false;
    return flushed;
}

} // namespace qcow2
