#include <algorithm>
#include <cstring>
#include <set>
#include <stdexcept>

#include "helpers/qcow2/qcow2_format.h"

#include "synth_image.h"

namespace qcow2_test {

namespace {

using qcow2::put_be;

u64 round_up(u64 value, u64 unit) {
    return (value + unit - 1) / unit * unit;
}

void put_refcount(u8 *block, u64 index, u64 value, u32 bits) {
    if (bits >= 8) {
        put_be(block + index * (bits / 8), value, bits / 8);
        return;
    }
    const u64 bit = index * bits;
    const u8 mask = static_cast<u8>(((1u << bits) - 1) << (bit % 8));
    block[bit / 8] = static_cast<u8>((block[bit / 8] & ~mask) | ((value << (bit % 8)) & mask));
}

} // namespace

u8 pattern(u8 seed, u64 offset) {
    return static_cast<u8>(seed * 0x9d + (offset >> 9) * 0x3b + offset * 0x11 + (offset >> 17));
}

std::vector<u8> deflate_stored(std::span<const u8> bytes) {
    std::vector<u8> out;
    u64 at = 0;
    do {
        const u64 n = std::min<u64>(bytes.size() - at, 65535);
        const bool last = at + n == bytes.size();
        out.push_back(last ? 1 : 0);
        out.push_back(static_cast<u8>(n));
        out.push_back(static_cast<u8>(n >> 8));
        out.push_back(static_cast<u8>(~n));
        out.push_back(static_cast<u8>(~n >> 8));
        out.insert(out.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at),
                   bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    } while (at < bytes.size());
    return out;
}

synth_image build_image(const synth_spec &spec) {
    const u64 cluster = 1ull << spec.cluster_bits;
    const u32 entry_bytes = spec.extended_l2 ? 16 : 8;
    const u64 l2_entries = cluster / entry_bytes;
    const u64 l1_entries = std::max<u64>(1, (spec.size + cluster * l2_entries - 1) / (cluster * l2_entries));
    const bool external = !spec.data_file.empty();
    const u32 sharers = spec.snapshot ? 2 : 1;
    synth_image out;
    std::vector<u64> refcounts;
    const auto allocate = [&](u64 count) {
        const u64 first = refcounts.size();
        refcounts.resize(first + count, 0);
        return first * cluster;
    };
    const auto reference = [&](u64 offset, u64 bytes, u64 times) {
        for (u64 c = offset / cluster; c <= (offset + bytes - 1) / cluster; ++c) refcounts[c] += times;
    };
    allocate(1);
    out.refcount_table = allocate(1);
    out.refcount_block = allocate(1);
    out.l1 = allocate((l1_entries * 8 + cluster - 1) / cluster);
    out.l1_entries = l1_entries;
    reference(0, cluster, 1);
    reference(out.refcount_table, cluster, 1);
    reference(out.refcount_block, cluster, 1);
    reference(out.l1, l1_entries * 8, 1);

    std::vector<synth_cluster> clusters = spec.clusters;
    std::sort(clusters.begin(), clusters.end(),
              [](const synth_cluster &a, const synth_cluster &b) { return a.index < b.index; });
    std::map<u64, u64> tables;
    for (const synth_cluster &c : clusters) {
        if (c.index * cluster >= spec.size) throw std::runtime_error("synthetic cluster past the disk");
        const u64 l1_index = c.index / l2_entries;
        if (!tables.count(l1_index)) {
            tables[l1_index] = allocate(1);
            reference(tables[l1_index], cluster, sharers);
            out.l2_tables.push_back(tables[l1_index]);
        }
    }
    struct BLOB {
        u64 offset{};
        std::vector<u8> bytes;
    };
    std::map<u64, BLOB> blobs;
    for (const synth_cluster &c : clusters) {
        if (c.kind == SK_data && !external) {
            out.hosts[c.index] = allocate(1);
            reference(out.hosts[c.index], cluster, sharers);
        }
        if (c.kind == SK_data && external) out.hosts[c.index] = c.index * cluster;
        if (c.kind == SK_compressed) {
            std::vector<u8> plain(cluster);
            for (u64 n = 0; n < cluster; ++n) plain[n] = pattern(c.seed, c.index * cluster + n);
            BLOB blob;
            blob.bytes = deflate_stored(plain);
            const u64 lead = (c.seed % 64) * 8;
            blob.offset = allocate((lead + blob.bytes.size() + cluster - 1) / cluster) + lead;
            reference(blob.offset, blob.bytes.size(), sharers);
            out.hosts[c.index] = blob.offset;
            blobs[c.index] = std::move(blob);
        }
    }
    if (spec.snapshot) {
        out.snapshot_l1 = allocate((l1_entries * 8 + cluster - 1) / cluster);
        reference(out.snapshot_l1, l1_entries * 8, 1);
        out.snapshot_table = allocate(1);
        reference(out.snapshot_table, cluster, 1);
    }
    const u32 refcount_bits = 1u << spec.refcount_order;
    if (refcounts.size() > cluster * 8 / refcount_bits) throw std::runtime_error("synthetic image too big");
    std::vector<u8> &img = out.image;
    img.assign(refcounts.size() * cluster, 0);

    u64 incompatible = spec.incompatible;
    if (spec.extended_l2) incompatible |= qcow2::INCOMPAT_extended_l2;
    if (external) incompatible |= qcow2::INCOMPAT_data_file;
    put_be(&img[0], qcow2::header_magic, 4);
    put_be(&img[4], spec.version, 4);
    put_be(&img[20], spec.cluster_bits, 4);
    put_be(&img[24], spec.size, 8);
    put_be(&img[36], l1_entries, 4);
    put_be(&img[40], out.l1, 8);
    put_be(&img[48], out.refcount_table, 8);
    put_be(&img[56], 1, 4);
    put_be(&img[60], spec.snapshot ? 1 : 0, 4);
    put_be(&img[64], out.snapshot_table, 8);
    u64 at = qcow2::v2_header_bytes;
    if (spec.version >= 3) {
        put_be(&img[72], incompatible, 8);
        put_be(&img[80], spec.compatible, 8);
        put_be(&img[88], spec.autoclear, 8);
        put_be(&img[96], spec.refcount_order, 4);
        put_be(&img[100], 112, 4);
        at = 112;
    }
    const auto extension = [&](u32 type, std::span<const u8> data) {
        put_be(&img[at], type, 4);
        put_be(&img[at + 4], data.size(), 4);
        std::memcpy(&img[at + 8], data.data(), data.size());
        at += 8 + round_up(data.size(), 8);
    };
    const auto text = [](const std::string &s) {
        return std::span(reinterpret_cast<const u8 *>(s.data()), s.size());
    };
    if (!spec.backing_format.empty()) extension(qcow2::EXT_backing_format, text(spec.backing_format));
    if (external) extension(qcow2::EXT_data_file, text(spec.data_file));
    if (spec.version >= 3 && cluster >= 4096) {
        std::vector<u8> names(48 * 2, 0);
        names[1] = 0;
        std::memcpy(&names[2], "dirty bit", 9);
        names[48 + 1] = 5;
        std::memcpy(&names[48 + 2], "test feature five", 17);
        extension(qcow2::EXT_feature_table, names);
    }
    at += 8;
    if (!spec.backing.empty()) {
        put_be(&img[8], at, 8);
        put_be(&img[16], spec.backing.size(), 4);
        std::memcpy(&img[at], spec.backing.data(), spec.backing.size());
        at += spec.backing.size();
    }
    if (at > cluster) throw std::runtime_error("synthetic header past its cluster");

    put_be(&img[out.refcount_table], out.refcount_block, 8);
    for (u64 n = 0; n < refcounts.size(); ++n) put_refcount(&img[out.refcount_block], n, refcounts[n], refcount_bits);
    for (const auto &[l1_index, table] : tables) {
        const u64 copied = refcounts[table / cluster] == 1 ? qcow2::oflag_copied : 0;
        put_be(&img[out.l1 + l1_index * 8], table | copied, 8);
        if (spec.snapshot) put_be(&img[out.snapshot_l1 + l1_index * 8], table, 8);
    }
    // A disk past 64 MB keeps no expected bytes: its test computes them from pattern().
    const bool keep_expected = spec.size <= (64u << 20);
    if (keep_expected) out.expected.assign(spec.size, 0);
    if (external && !keep_expected) throw std::runtime_error("synthetic data file too big");
    if (external) out.data_file.assign(round_up(spec.size, cluster), 0);
    const u64 subcluster = cluster / 32;
    for (const synth_cluster &c : clusters) {
        const u64 slot = tables[c.index / l2_entries] + (c.index % l2_entries) * entry_bytes;
        const u64 guest = c.index * cluster;
        const u64 bytes = std::min(cluster, spec.size - guest);
        u64 entry = 0;
        u64 bitmap = 0;
        if (c.kind == SK_data) {
            const u64 host = out.hosts[c.index];
            const bool copied = external || refcounts[host / cluster] == 1;
            entry = host | (copied ? qcow2::oflag_copied : 0);
            if (spec.extended_l2) bitmap = c.alloc | (u64{c.zero & ~c.alloc} << 32);
            std::vector<u8> &target = external ? out.data_file : img;
            for (u64 n = 0; n < cluster; ++n) {
                const bool data = !spec.extended_l2 || (c.alloc >> (n / subcluster) & 1);
                const u8 value = data ? pattern(c.seed, guest + n) : 0;
                target[host + n] = pattern(c.seed, guest + n);
                if (keep_expected && n < bytes) out.expected[guest + n] = value;
            }
        } else if (c.kind == SK_zero) {
            if (spec.extended_l2) bitmap = 0xffff'ffffull << 32;
            else entry = qcow2::oflag_zero;
        } else {
            const BLOB &blob = blobs[c.index];
            std::memcpy(&img[blob.offset], blob.bytes.data(), blob.bytes.size());
            const u64 sectors = (blob.offset % 512 + blob.bytes.size() + 511) / 512;
            const u32 shift = 62 - (spec.cluster_bits - 8);
            entry = qcow2::oflag_compressed | ((sectors - 1) << shift) | blob.offset;
            for (u64 n = 0; keep_expected && n < bytes; ++n) out.expected[guest + n] = pattern(c.seed, guest + n);
        }
        put_be(&img[slot], entry, 8);
        if (spec.extended_l2) put_be(&img[slot + 8], bitmap, 8);
    }
    if (spec.snapshot) {
        u8 *e = &img[out.snapshot_table];
        put_be(e, out.snapshot_l1, 8);
        put_be(e + 8, l1_entries, 4);
        put_be(e + 12, 1, 2);
        put_be(e + 14, 4, 2);
        put_be(e + 16, 1'700'000'000, 4);
        put_be(e + 20, 123'456'789, 4);
        put_be(e + 24, 987'654'321, 8);
        put_be(e + 32, 0, 4);
        put_be(e + 36, 32, 4);
        put_be(e + 40, 0, 8);
        put_be(e + 48, spec.size, 8);
        put_be(e + 56, ~0ull, 8);
        put_be(e + 64, 0x5a5a'0102'0304'a5a5ull, 8);
        std::memcpy(e + 72, "1", 1);
        std::memcpy(e + 73, "snap", 4);
    }
    if (spec.trim_tail && !blobs.empty()) {
        u64 end = 0;
        for (const auto &[index, blob] : blobs) end = std::max<u64>(end, blob.offset + blob.bytes.size());
        if (end > img.size() - cluster) img.resize(end);
    }
    return out;
}

} // namespace qcow2_test
