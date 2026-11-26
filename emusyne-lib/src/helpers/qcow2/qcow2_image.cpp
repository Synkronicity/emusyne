#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "qcow2_image.h"

namespace qcow2 {

namespace {

constexpr u32 max_slice_bytes = 4096;
constexpr u32 feature_name_bytes = 48;
constexpr u32 max_backing_format = 15;

u64 round8(u64 value) {
    return (value + 7) & ~7ull;
}

std::string hex(u64 value) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%" PRIx64, value);
    return text;
}

std::string feature_list(const std::vector<feature_name> &names, u64 mask) {
    std::string list;
    for (const feature_name &f : names) {
        if (f.type != 0 || f.bit > 63 || !(mask & (1ull << f.bit))) continue;
        if (!list.empty()) list += ", ";
        list += f.name;
        mask &= ~(1ull << f.bit);
    }
    if (mask) {
        if (!list.empty()) list += ", ";
        list += "unknown incompatible feature " + hex(mask);
    }
    return list;
}

} // namespace

image::image() = default;

image::~image() {
    if (write_enabled && !write_broken) {
        const bool flushed = flush();
        write_enabled = !flushed;
    }
}

bool image::fail(std::string why) {
    last_error = std::move(why);
    return false;
}

bool image::read_clipped(file_io &source, u64 source_bytes, u64 offset, std::span<u8> out) {
    const u64 n = offset < source_bytes ? std::min<u64>(out.size(), source_bytes - offset) : 0;
    if (n && !source.read_at(offset, out.first(n))) return false;
    std::memset(out.data() + n, 0, out.size() - n);
    return true;
}

bool image::table_fits(u64 offset, u64 bytes) const {
    return !(offset & (geo.cluster_size - 1)) && offset <= file_bytes && bytes <= file_bytes - offset;
}

bool image::open(std::unique_ptr<file_io> source, std::string_view path, const open_options &options,
                 std::string &error) {
    return open_at(std::move(source), path, options, 0, error);
}

bool image::open_at(std::unique_ptr<file_io> source, std::string_view path, const open_options &options, u32 depth,
                    std::string &error) {
    if (file) {
        error = "the image is already open";
        return false;
    }
    if (!source) {
        error = "no file to open";
        return false;
    }
    opts = options;
    const u64 size = source->size();
    std::array<u8, 112> head{};
    const u64 head_bytes = std::min<u64>(size, head.size());
    if (head_bytes < v2_header_bytes) {
        error = "not a qcow2 image";
        return false;
    }
    if (!source->read_at(0, std::span(head.data(), head_bytes))) {
        error = "cannot read the qcow2 header";
        return false;
    }
    if (!parse_header(std::span<const u8>(head.data(), head_bytes), hdr, error)) return false;
    if (size < hdr.header_length) {
        error = "truncated qcow2 header";
        return false;
    }
    file = std::move(source);
    file_bytes = size;
    geo = make_geometry(hdr);
    const u64 cluster = geo.cluster_size;

    std::string extension_error;
    const bool extensions_read = parse_extensions(extension_error);
    if (hdr.compression_type == 1) {
        error = "zstd-compressed qcow2 images are not supported";
        return false;
    }
    if (hdr.compression_type > 1) {
        error = "unknown qcow2 compression type " + std::to_string(hdr.compression_type);
        return false;
    }
    if (hdr.incompatible_features & INCOMPAT_compression) {
        error = "the compression type bit is set for deflate compression";
        return false;
    }
    if (const u64 unknown = hdr.incompatible_features & ~u64{INCOMPAT_known}) {
        error = "unsupported qcow2 feature(s): " + feature_list(features, unknown);
        return false;
    }
    if (!extensions_read) {
        error = extension_error;
        return false;
    }
    if (corrupt()) read_only_why = "the image is marked corrupt";
    if (opts.writable && !read_only_why.empty()) {
        error = read_only_why + "; it cannot be written";
        return false;
    }
    if (geo.extended_l2 && geo.subcluster_size < 512) {
        error = "unsupported subcluster size " + std::to_string(geo.subcluster_size);
        return false;
    }
    if (hdr.crypt_method) {
        error = "encrypted qcow2 images are not supported";
        return false;
    }

    if (!hdr.refcount_table_clusters) {
        error = "the image has no refcount table";
        return false;
    }
    const u64 refcount_table_bytes = u64{hdr.refcount_table_clusters} * cluster;
    if (refcount_table_bytes > max_refcount_table_bytes) {
        error = "refcount table too large";
        return false;
    }
    if (!table_fits(hdr.refcount_table_offset, refcount_table_bytes)) {
        error = "refcount table offset invalid";
        return false;
    }
    if (hdr.nb_snapshots > max_snapshots) {
        error = "snapshot table too large";
        return false;
    }
    const u64 signed_max = ~0ull >> 1;
    if ((hdr.snapshots_offset & (cluster - 1)) ||
        hdr.snapshots_offset > signed_max - u64{hdr.nb_snapshots} * snapshot_entry_bytes) {
        error = "snapshot table offset invalid";
        return false;
    }
    const u64 l1_bytes = u64{hdr.l1_size} * 8;
    if (l1_bytes > max_l1_bytes) {
        error = "active L1 table too large";
        return false;
    }
    if (!table_fits(hdr.l1_table_offset, l1_bytes)) {
        error = "active L1 table offset invalid";
        return false;
    }
    const u64 l1_needed = geo.l1_entries_for(hdr.size);
    if (l1_needed > 0x7fff'ffff) {
        error = "the image is too big";
        return false;
    }
    if (hdr.l1_size < l1_needed) {
        error = "L1 table too small";
        return false;
    }
    disk_bytes = hdr.size & ~511ull;
    if (!load_l1(hdr.l1_table_offset, hdr.l1_size, live.l1, error)) return false;
    live.disk_bytes = disk_bytes;

    if (hdr.incompatible_features & INCOMPAT_data_file) {
        if (data_name.empty()) {
            error = "the image's external data file is not named in it";
            return false;
        }
        if (!opts.open_file) {
            error = "the image's data file " + data_name + " cannot be opened here";
            return false;
        }
        std::string opened;
        std::string why;
        data_file = opts.open_file(file_request{FR_data, path, data_name, opts.writable}, opened, why);
        if (!data_file) {
            error = "data file " + data_name + ": " + why;
            return false;
        }
        data_bytes = data_file->size();
    } else if (hdr.autoclear_features & AUTOCLEAR_data_file_raw) {
        error = "the raw data file bit is set without a data file";
        return false;
    }

    if (hdr.backing_file_offset) {
        const u64 room = cluster - hdr.backing_file_offset;
        if (hdr.backing_file_size > std::min<u64>(max_backing_name, room)) {
            error = "backing file name too long";
            return false;
        }
        std::string name(hdr.backing_file_size, '\0');
        if (!read_clipped(*file, file_bytes, hdr.backing_file_offset,
                          std::span(reinterpret_cast<u8 *>(name.data()), name.size()))) {
            error = "cannot read the backing file name";
            return false;
        }
        backing_file_name = std::move(name);
        if (!open_backing(path, depth, error)) return false;
    }
    if (!parse_snapshots(error)) return false;
    cache.setup(opts.cache_bytes, static_cast<u32>(std::min<u64>(cluster, max_slice_bytes)));
    if (opts.writable) {
        if (!load_refcount_table()) {
            error = last_error;
            return false;
        }
        cluster_buffer.resize(cluster);
        write_enabled = true;
    }
    return true;
}

bool image::parse_extensions(std::string &error) {
    const u64 end = hdr.backing_file_offset ? hdr.backing_file_offset : geo.cluster_size;
    if (end <= hdr.header_length) return true;
    std::vector<u8> area(end - hdr.header_length);
    if (!read_clipped(*file, file_bytes, hdr.header_length, area)) {
        error = "cannot read the header extensions";
        return false;
    }
    u64 at = 0;
    while (at < area.size()) {
        if (area.size() - at < 8) {
            error = "header extension too large";
            return false;
        }
        const u32 type = static_cast<u32>(get_be(area.data() + at, 4));
        const u64 length = get_be(area.data() + at + 4, 4);
        at += 8;
        if (length > area.size() - at) {
            error = "header extension too large";
            return false;
        }
        const u8 *data = area.data() + at;
        switch (type) {
            case EXT_end:
                return true;
            case EXT_backing_format:
                if (length > max_backing_format) {
                    error = "backing format name too long";
                    return false;
                }
                backing_file_format.assign(reinterpret_cast<const char *>(data), length);
                break;
            case EXT_feature_table:
                for (u64 n = 0; n + feature_name_bytes <= length; n += feature_name_bytes) {
                    const char *name = reinterpret_cast<const char *>(data + n + 2);
                    features.push_back(feature_name{data[n], data[n + 1], std::string(name, strnlen(name, 46))});
                }
                break;
            case EXT_bitmaps: {
                if (length != 24) {
                    error = "invalid bitmaps extension length";
                    return false;
                }
                if (!(hdr.autoclear_features & AUTOCLEAR_bitmaps)) break;
                bitmaps_extension b;
                b.nb_bitmaps = static_cast<u32>(get_be(data, 4));
                b.directory_size = get_be(data + 8, 8);
                b.directory_offset = get_be(data + 16, 8);
                if (get_be(data + 4, 4)) {
                    error = "bitmaps extension reserved field is not zero";
                    return false;
                }
                if (!b.nb_bitmaps || b.nb_bitmaps > max_bitmaps) {
                    error = "invalid bitmap count " + std::to_string(b.nb_bitmaps);
                    return false;
                }
                if (b.directory_offset & (geo.cluster_size - 1)) {
                    error = "invalid bitmap directory offset";
                    return false;
                }
                if (b.directory_size > max_bitmap_directory_bytes) {
                    error = "bitmap directory too large";
                    return false;
                }
                bitmap_ext = b;
                has_bitmaps = true;
                break;
            }
            case EXT_crypto:
                if (!hdr.crypt_method) {
                    error = "encryption header extension in an unencrypted image";
                    return false;
                }
                break;
            case EXT_data_file:
                data_name.assign(reinterpret_cast<const char *>(data), length);
                break;
            default:
                unknown_ext.push_back(raw_extension{type, std::vector<u8>(data, data + length)});
                break;
        }
        at += round8(length);
    }
    return true;
}

bool image::open_backing(std::string_view path, u32 depth, std::string &error) {
    if (backing_file_name.empty()) return true;
    if (!opts.open_file) {
        error = "the image's backing file " + backing_file_name + " cannot be opened here";
        return false;
    }
    if (depth >= opts.max_chain) {
        error = "backing chain too long (or it loops) at " + backing_file_name;
        return false;
    }
    std::string opened;
    std::string why;
    const file_request request{FR_backing, path, backing_file_name, false};
    std::unique_ptr<file_io> source = opts.open_file(request, opened, why);
    if (!source) {
        error = "backing file " + backing_file_name + ": " + why;
        return false;
    }
    if (backing_file_format.empty()) {
        std::array<u8, 8> probe{};
        const bool qcow2 = source->size() >= probe.size() && source->read_at(0, probe) &&
                           get_be(probe.data(), 4) == header_magic && get_be(probe.data() + 4, 4) >= 2;
        backing_file_format = qcow2 ? "qcow2" : "raw";
    }
    if (backing_file_format == "qcow2") {
        open_options below = opts;
        below.writable = false;
        backing_qcow2 = std::make_unique<image>();
        if (!backing_qcow2->open_at(std::move(source), opened, below, depth + 1, why)) {
            error = "backing file " + backing_file_name + ": " + why;
            return false;
        }
        backing_bytes = backing_qcow2->size();
        return true;
    }
    if (backing_file_format == "raw") {
        backing_bytes = source->size();
        backing_raw = std::move(source);
        return true;
    }
    error = "backing file format " + backing_file_format + " is not supported";
    return false;
}

bool image::parse_snapshots(std::string &error) {
    snaps.clear();
    u64 at = hdr.snapshots_offset;
    for (u32 n = 0; n < hdr.nb_snapshots; ++n) {
        at = round8(at);
        std::array<u8, snapshot_entry_bytes> fixed{};
        if (at > file_bytes || fixed.size() > file_bytes - at) {
            error = "snapshot table extends past the end of the file";
            return false;
        }
        if (!file->read_at(at, fixed)) {
            error = "cannot read the snapshot table";
            return false;
        }
        snapshot s;
        s.l1_table_offset = get_be(fixed.data(), 8);
        s.l1_size = static_cast<u32>(get_be(fixed.data() + 8, 4));
        const u64 id_bytes = get_be(fixed.data() + 12, 2);
        const u64 name_bytes = get_be(fixed.data() + 14, 2);
        s.date_sec = static_cast<u32>(get_be(fixed.data() + 16, 4));
        s.date_nsec = static_cast<u32>(get_be(fixed.data() + 20, 4));
        s.vm_clock_nsec = get_be(fixed.data() + 24, 8);
        s.vm_state_size = get_be(fixed.data() + 32, 4);
        s.extra_data_size = static_cast<u32>(get_be(fixed.data() + 36, 4));
        if (s.extra_data_size > max_snapshot_extra) {
            error = "too much extra data in snapshot table entry " + std::to_string(n);
            return false;
        }
        at += fixed.size();
        const u64 rest = u64{s.extra_data_size} + id_bytes + name_bytes;
        if (rest > file_bytes - at) {
            error = "snapshot table extends past the end of the file";
            return false;
        }
        std::vector<u8> tail(rest);
        if (!file->read_at(at, tail)) {
            error = "cannot read the snapshot table";
            return false;
        }
        const u8 *extra = tail.data();
        if (s.extra_data_size >= 8) s.vm_state_size = get_be(extra, 8);
        s.disk_size = s.extra_data_size >= 16 ? get_be(extra + 8, 8) : disk_bytes;
        if (s.extra_data_size >= 24) s.icount = get_be(extra + 16, 8);
        if (s.extra_data_size > 24) s.unknown_extra.assign(extra + 24, extra + s.extra_data_size);
        const char *text = reinterpret_cast<const char *>(tail.data() + s.extra_data_size);
        s.id.assign(text, id_bytes);
        s.name.assign(text + id_bytes, name_bytes);
        at += rest;
        if (at - hdr.snapshots_offset > max_snapshot_table_bytes) {
            error = "snapshot table too large";
            return false;
        }
        snaps.push_back(std::move(s));
    }
    snapshot_table_bytes = hdr.nb_snapshots ? at - hdr.snapshots_offset : 0;
    return true;
}

bool image::load_l1(u64 offset, u32 entries, std::vector<u64> &out, std::string &error) {
    out.assign(entries, 0);
    if (!entries) return true;
    auto *bytes = reinterpret_cast<u8 *>(out.data());
    if (!file->read_at(offset, std::span(bytes, u64{entries} * 8))) {
        error = "cannot read the L1 table at " + hex(offset);
        out.clear();
        return false;
    }
    for (u64 &entry : out) entry = get_be(reinterpret_cast<const u8 *>(&entry), 8);
    return true;
}

bool image::load_refcount_table() {
    if (refcount_table_loaded) return true;
    const u64 entries = u64{hdr.refcount_table_clusters} * geo.cluster_size / 8;
    std::string error;
    if (!load_l1(hdr.refcount_table_offset, static_cast<u32>(entries), refcount_table, error)) {
        return fail("cannot read the refcount table");
    }
    refcount_table_loaded = true;
    return true;
}

i64 image::find_snapshot(std::string_view id_or_name) const {
    for (u64 n = 0; n < snaps.size(); ++n) {
        if (snaps[n].id == id_or_name) return static_cast<i64>(n);
    }
    for (u64 n = 0; n < snaps.size(); ++n) {
        if (snaps[n].name == id_or_name) return static_cast<i64>(n);
    }
    return -1;
}

u64 image::memory_bytes() const {
    u64 bytes = (live.l1.capacity() + snapshot_view.l1.capacity() + refcount_table.capacity()) * 8;
    bytes += cache.memory_bytes() + compressed_in.capacity() + compressed_out.capacity();
    if (backing_qcow2) bytes += backing_qcow2->memory_bytes();
    return bytes;
}

bool image::read(u64 offset, std::span<u8> out) {
    return read_view(live, offset, out);
}

bool image::next_data(u64 offset, u64 end, u64 &first) {
    const bool backed = backing_qcow2 || backing_raw;
    while (offset < end) {
        RUN run;
        if (!map(live, offset, end - offset, run)) return false;
        if (run.kind != RK_zero && (run.kind != RK_unallocated || backed)) break;
        offset += run.bytes;
    }
    first = offset;
    return true;
}

bool image::read_snapshot(u32 index, u64 offset, std::span<u8> out) {
    if (index >= snaps.size()) return fail("no snapshot " + std::to_string(index));
    if (snapshot_view.snapshot != index) {
        snapshot_view.snapshot = -1;
        if (!load_snapshot_l1(snaps[index], snapshot_view.l1)) return false;
        snapshot_view.snapshot = index;
        snapshot_view.disk_bytes = snaps[index].disk_size;
    }
    return read_view(snapshot_view, offset, out);
}

bool image::load_snapshot_l1(const snapshot &s, std::vector<u64> &out) {
    const u64 l1_bytes = u64{s.l1_size} * 8;
    if (s.l1_table_offset & (geo.cluster_size - 1)) return fail("snapshot " + s.id + ": L1 table offset invalid");
    if (l1_bytes > max_l1_bytes) return fail("snapshot " + s.id + ": L1 table too large");
    if (s.l1_table_offset > file_bytes || l1_bytes > file_bytes - s.l1_table_offset) {
        return fail("snapshot " + s.id + ": L1 table extends past the end of the file");
    }
    std::string error;
    return load_l1(s.l1_table_offset, s.l1_size, out, error) || fail(error);
}

bool image::read_view(VIEW &view, u64 offset, std::span<u8> out) {
    if (offset > view.disk_bytes || out.size() > view.disk_bytes - offset) return fail("read past the end of the disk");
    RUN current;
    u64 current_at = 0;
    bool pending = false;
    u64 done = 0;
    while (done < out.size()) {
        RUN next;
        if (!map(view, offset + done, out.size() - done, next)) return false;
        const bool joins = pending && next.kind == current.kind && next.kind != RK_compressed &&
                           (next.kind != RK_data || current.host + current.bytes == next.host);
        if (joins) {
            current.bytes += next.bytes;
        } else {
            if (pending && !fill(current, offset + current_at, out.subspan(current_at, current.bytes))) return false;
            current = next;
            current_at = done;
            pending = true;
        }
        done += next.bytes;
    }
    return !pending || fill(current, offset + current_at, out.subspan(current_at, current.bytes));
}

u8 *image::table_entry(u64 table, u64 byte) {
    const u32 slice = cache.slice_bytes();
    const u64 at = table + byte - byte % slice;
    if (u8 *held = cache.find(at)) return held + byte % slice;
    if (cache.victim_dirty() && !writeback()) return nullptr;
    u8 *fresh = cache.insert(at);
    if (!read_clipped(*file, file_bytes, at, std::span(fresh, slice))) {
        cache.drop(at);
        fail("cannot read the table at " + hex(at));
        return nullptr;
    }
    return fresh + byte % slice;
}

image::run_kinds image::subcluster_kind(u64 bitmap, u32 index) {
    if (bitmap & (1ull << (32 + index))) return RK_zero;
    if (bitmap & (1ull << index)) return RK_data;
    return RK_unallocated;
}

bool image::entry_fail(u64 table, u64 l2_index, const std::string &why) {
    return fail("L2 entry " + std::to_string(l2_index) + " of the table at " + hex(table) + ": " + why);
}

bool image::check_host(u64 table, u64 l2_index, u64 host, u64 guest) {
    if (host & (geo.cluster_size - 1)) {
        return entry_fail(table, l2_index, "offset " + hex(host) + " is not cluster aligned");
    }
    if (data_file && host != guest) {
        return entry_fail(table, l2_index, "data file offset " + hex(host) + " is not the guest offset");
    }
    return true;
}

bool image::map(const VIEW &view, u64 offset, u64 max_bytes, RUN &run) {
    const u64 cluster = geo.cluster_size;
    const u64 index = offset >> geo.cluster_bits;
    const u64 within = offset & (cluster - 1);
    run = RUN{RK_unallocated, 0, std::min(max_bytes, cluster - within)};
    const u64 l1_index = index / geo.l2_entries;
    if (l1_index >= view.l1.size()) return true;
    const u64 l1_entry = view.l1[l1_index];
    if (l1_entry & l1e_reserved_mask) return fail("L1 entry " + std::to_string(l1_index) + " has reserved bits set");
    const u64 table = l1_entry & l1e_offset_mask;
    if (!table) return true;
    if (table & (cluster - 1)) return fail("L2 table at " + hex(table) + " is not cluster aligned");
    if (table >= file_bytes) return fail("L2 table at " + hex(table) + " is past the end of the file");
    const u64 l2_index = index % geo.l2_entries;
    const u8 *at = table_entry(table, l2_index * geo.l2_entry_bytes);
    if (!at) return false;
    const u64 entry = get_be(at, 8);
    const u64 bitmap = geo.extended_l2 ? get_be(at + 8, 8) : 0;
    const bool external = data_file != nullptr;
    const u64 guest = index << geo.cluster_bits;
    if (entry & oflag_compressed) {
        if (external) return entry_fail(table, l2_index, "compressed cluster with an external data file");
        if (bitmap) return entry_fail(table, l2_index, "compressed cluster with a subcluster bitmap");
        const u64 coffset = entry & geo.coffset_mask;
        if (coffset > max_host_offset) return entry_fail(table, l2_index, "compressed offset has reserved bits set");
        if (coffset >= file_bytes) return entry_fail(table, l2_index, "compressed cluster past the end of the file");
        run.kind = RK_compressed;
        run.host = entry;
        return true;
    }
    if (entry & l2e_std_reserved_mask) return entry_fail(table, l2_index, "reserved bits set");
    const u64 host = entry & l2e_offset_mask;
    if (!geo.extended_l2) {
        if (entry & oflag_zero) {
            if (hdr.version < 3) return entry_fail(table, l2_index, "zero cluster in a version 2 image");
            if (host && !check_host(table, l2_index, host, guest)) return false;
            run.kind = RK_zero;
            return true;
        }
        if (!host && !(external && (entry & oflag_copied))) return true;
        if (!check_host(table, l2_index, host, guest)) return false;
        run.kind = RK_data;
        run.host = host + within;
        return true;
    }
    const bool allocated = host || (external && (entry & oflag_copied));
    const u64 alloc = bitmap & subcluster_alloc_mask;
    if (allocated ? ((bitmap >> 32) & bitmap) != 0 : alloc != 0) {
        return entry_fail(table, l2_index, "invalid subcluster bitmap");
    }
    if (allocated && !check_host(table, l2_index, host, guest)) return false;
    const u32 first = static_cast<u32>(within >> geo.subcluster_bits);
    const run_kinds kind = subcluster_kind(bitmap, first);
    u32 last = first;
    while (last + 1 < subclusters_per_cluster && subcluster_kind(bitmap, last + 1) == kind) ++last;
    run.kind = kind;
    run.bytes = std::min(run.bytes, (u64{last} + 1) * geo.subcluster_size - within);
    if (kind == RK_data) run.host = host + within;
    return true;
}

bool image::fill(const RUN &run, u64 offset, std::span<u8> out) {
    switch (run.kind) {
        case RK_zero:
            std::memset(out.data(), 0, out.size());
            return true;
        case RK_unallocated:
            return read_backing(offset, out);
        case RK_data:
            return read_data(run.host, out);
        case RK_compressed:
            return read_compressed(run.host, offset & (geo.cluster_size - 1), out);
    }
    return fail("unknown cluster kind");
}

bool image::read_data(u64 host, std::span<u8> out) {
    file_io &source = data_file ? *data_file : *file;
    if (!read_clipped(source, data_size(), host, out)) return fail("cannot read data at " + hex(host));
    return true;
}

bool image::read_backing(u64 offset, std::span<u8> out) {
    if (backing_qcow2) {
        const u64 n = offset < backing_bytes ? std::min<u64>(out.size(), backing_bytes - offset) : 0;
        if (n && !backing_qcow2->read(offset, out.first(n))) {
            return fail("backing file " + backing_file_name + ": " + backing_qcow2->error());
        }
        std::memset(out.data() + n, 0, out.size() - n);
        return true;
    }
    if (backing_raw) {
        if (!read_clipped(*backing_raw, backing_bytes, offset, out)) {
            return fail("cannot read the backing file " + backing_file_name);
        }
        return true;
    }
    std::memset(out.data(), 0, out.size());
    return true;
}

bool image::read_compressed(u64 entry, u64 within, std::span<u8> out) {
    if (!opts.inflate) return fail("compressed clusters cannot be read here");
    if (!compressed_valid || compressed_entry != entry) {
        compressed_valid = false;
        const u64 coffset = entry & geo.coffset_mask;
        const u64 sectors = ((entry >> geo.csize_shift) & geo.csize_mask) + 1;
        compressed_in.resize(sectors * 512 - (coffset & 511));
        compressed_out.resize(geo.cluster_size);
        if (!read_clipped(*file, file_bytes, coffset, compressed_in)) {
            return fail("cannot read the compressed cluster at " + hex(coffset));
        }
        if (!opts.inflate(compressed_in, compressed_out)) {
            return fail("the compressed cluster at " + hex(coffset) + " does not inflate");
        }
        compressed_entry = entry;
        compressed_valid = true;
    }
    std::memcpy(out.data(), compressed_out.data() + within, out.size());
    return true;
}

bool image::refcount(u64 cluster_index, u64 &value) {
    value = 0;
    if (!load_refcount_table()) return false;
    const u64 table_index = cluster_index / geo.refcount_block_entries;
    if (table_index >= refcount_table.size()) return true;
    const u64 block = refcount_table[table_index] & reft_offset_mask;
    if (!block) return true;
    if (block & (geo.cluster_size - 1)) return fail("refcount block at " + hex(block) + " is not cluster aligned");
    const u64 bit = (cluster_index % geo.refcount_block_entries) * geo.refcount_bits;
    const u8 *at = table_entry(block, bit / 8);
    if (!at) return false;
    if (geo.refcount_bits >= 8) value = get_be(at, geo.refcount_bits / 8);
    else value = (*at >> (bit % 8)) & geo.refcount_max;
    return true;
}

} // namespace qcow2
