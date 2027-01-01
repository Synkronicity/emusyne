#include <algorithm>
#include <cstring>

#include "fatx.h"

namespace fatx {

namespace {

constexpr u32 fat_page_bytes = 4096;
constexpr u64 max_directory_bytes = static_cast<u64>(65536) * entry_bytes;
constexpr u32 max_depth = 64;
constexpr u8 end_mark = 0xFF;
constexpr u8 end_mark_zero = 0x00;
constexpr u8 deleted_mark = 0xE5;

bool power_of_two(u64 v) { return v && !(v & (v - 1)); }

} // namespace

volume::volume() = default;
volume::~volume() = default;

bool volume::fail(std::string why) {
    last_error = std::move(why);
    return false;
}

u32 volume::get32(const u8 *p) const {
    if (fam == family::xbox360)
        return static_cast<u32>(p[0]) << 24 | static_cast<u32>(p[1]) << 16 | static_cast<u32>(p[2]) << 8 | p[3];
    return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24;
}

void volume::put32(u8 *p, u32 v) const {
    for (u32 i = 0; i < 4; ++i)
        p[fam == family::xbox360 ? 3 - i : i] = static_cast<u8>(v >> 8 * i);
}

bool volume::open(block_io &disk, u64 offset, u64 size, u32 sector_bytes) {
    io = nullptr;
    fat_pages.clear();
    fat_dirty.clear();
    free_hint = 1;
    free_count = -1;
    if (offset > disk.size() || size > disk.size() - offset) return fail("the volume passes the end of the disk");
    if (size < superblock_bytes) return fail("the volume is too small to hold one");
    u8 super[18];
    if (!disk.read(offset, super)) return fail("its superblock could not be read");
    if (std::memcmp(super, "FATX", 4) == 0)
        fam = family::xbox;
    else if (std::memcmp(super, "XTAF", 4) == 0)
        fam = family::xbox360;
    else
        return fail("it is not a FATX volume");
    const u32 spc = get32(super + 8);
    if (!power_of_two(spc) || !power_of_two(sector_bytes) || static_cast<u64>(spc) * sector_bytes > (static_cast<u64>(1) << 20))
        return fail("its cluster size is not one FATX uses");
    const u32 cs = spc * sector_bytes;
    // The chain map's entries: the original Xbox's one per cluster the partition could hold (cluster
    // numbers from 1, so the last can't be used), the 360's one more.
    const u64 raw = size / cs;
    if (raw < 2) return fail("the volume is too small for its clusters");
    const u64 entries = fam == family::xbox360 ? raw + 1 : raw;
    const u32 entry = entries < (fam == family::xbox360 ? 0xFFF0u : 65525u) ? 2 : 4;
    if (entries >= 0xFFFFFFF0) return fail("the volume has more clusters than FATX numbers");
    const u64 table = (entries * entry + fat_page_bytes - 1) / fat_page_bytes * fat_page_bytes;
    const u64 first_data = superblock_bytes + table;
    if (first_data + cs > size) return fail("the volume is too small for its FAT");
    const u64 count = std::min<u64>(entries - 1, (size - first_data) / cs);
    const u32 root_cluster = get32(super + 12);
    if (root_cluster < 1 || root_cluster > count) return fail("its root directory is outside the volume");
    io = &disk;
    base = offset;
    bytes = size;
    id = get32(super + 4);
    cluster_size = cs;
    clusters = static_cast<u32>(count);
    root = root_cluster;
    fat_entry_bytes = entry;
    fat_bytes = table;
    data = first_data;
    fat_pages.resize(table / fat_page_bytes);
    fat_dirty.assign(table / fat_page_bytes, 0);
    last_error.clear();
    return true;
}

bool volume::open_partition(block_io &disk, char letter) {
    const partition *p = find_partition(letter);
    if (!p) return fail(std::string("there is no retail partition ") + letter + ":");
    return open(disk, p->offset, p->size, hdd_sector_bytes);
}

bool volume::open_memory_unit(block_io &disk) { return open(disk, 0, disk.size(), memory_unit_sector_bytes); }

bool volume::open_xbox360_partition(block_io &disk, std::string_view name) {
    const xbox360_partition *p = find_xbox360_partition(name);
    if (!p) return fail("there is no 360 partition \"" + std::string(name) + "\"");
    if (p->offset >= disk.size()) return fail("the drive ends before its " + std::string(p->name) + " partition");
    if (!open(disk, p->offset, p->size ? p->size : disk.size() - p->offset, hdd_sector_bytes)) return false;
    if (fam != family::xbox360) return fail("the " + std::string(p->name) + " partition is not a 360 volume (XTAF)");
    return true;
}

u64 volume::cluster_offset(u32 cluster) const { return base + data + static_cast<u64>(cluster - 1) * cluster_size; }

bool volume::fat_page(u32 page, u8 *&out) {
    if (page >= fat_pages.size()) return fail("a FAT entry past the FAT");
    if (!fat_pages[page]) {
        auto bytes_in = std::make_unique<u8[]>(fat_page_bytes);
        if (!io->read(base + superblock_bytes + static_cast<u64>(page) * fat_page_bytes, {bytes_in.get(), fat_page_bytes}))
            return fail("the FAT could not be read");
        fat_pages[page] = std::move(bytes_in);
    }
    out = fat_pages[page].get();
    return true;
}

bool volume::fat_get(u32 cluster, u32 &value) {
    const u64 at = static_cast<u64>(cluster) * fat_entry_bytes;
    u8 *page = nullptr;
    if (!fat_page(static_cast<u32>(at / fat_page_bytes), page)) return false;
    const u8 *p = page + at % fat_page_bytes;
    if (fat_entry_bytes == 4)
        value = get32(p);
    else
        value = fam == family::xbox360 ? (static_cast<u32>(p[0]) << 8 | p[1]) : (static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8);
    return true;
}

bool volume::fat_set(u32 cluster, u32 value) {
    const u64 at = static_cast<u64>(cluster) * fat_entry_bytes;
    const u32 page_index = static_cast<u32>(at / fat_page_bytes);
    u8 *page = nullptr;
    if (!fat_page(page_index, page)) return false;
    u8 *p = page + at % fat_page_bytes;
    if (fat_entry_bytes == 2) {
        p[fam == family::xbox360] = static_cast<u8>(value);
        p[fam != family::xbox360] = static_cast<u8>(value >> 8);
    } else
        put32(p, value);
    fat_dirty[page_index] = 1;
    return true;
}

bool volume::end_value(u32 value) const { return wide() ? value >= 0xFFFFFFF8 : value >= 0xFFF8; }

bool volume::chain(u32 first, u64 max_clusters, std::vector<u32> &out, bool whole) {
    out.clear();
    if (first < 1 || first > clusters) return fail("a chain starts outside the volume");
    u32 at = first, saved = first;
    u64 power = 1, length = 0;
    for (;;) {
        out.push_back(at);
        if (!whole && out.size() >= max_clusters) return true;
        if (out.size() > max_clusters) return fail("a chain is longer than it can be");
        u32 next = 0;
        if (!fat_get(at, next)) return false;
        if (end_value(next)) return true;
        if (next == 0) return fail("a chain runs into a free cluster");
        if (next < 1 || next > clusters) return fail("a chain links outside the volume");
        at = next;
        if (at == saved) return fail("a chain loops");
        if (++length == power) {
            saved = at;
            power *= 2;
            length = 0;
        }
    }
}

bool volume::directory_clusters(u32 first, std::vector<u32> &out) {
    return chain(first, std::max<u64>(1, max_directory_bytes / cluster_size), out, true);
}

bool volume::read_directory(u32 first, std::vector<FOUND> &out) {
    out.clear();
    std::vector<u32> list;
    if (!directory_clusters(first, list)) return false;
    std::vector<u8> cluster(cluster_size);
    for (const u32 c : list) {
        if (!io->read(cluster_offset(c), cluster)) return fail("a directory could not be read");
        for (u32 index = 0; index < cluster_size / entry_bytes; ++index) {
            const u8 *e = cluster.data() + index * entry_bytes;
            if (e[0] == end_mark || e[0] == end_mark_zero) return true;
            if (e[0] == deleted_mark || e[0] > max_name) continue;
            FOUND found;
            found.e.name.assign(reinterpret_cast<const char *>(e + 2), e[0]);
            found.e.attributes = e[1];
            found.e.first_cluster = get32(e + 44);
            found.e.size = get32(e + 48);
            found.e.stamps = {get32(e + 52), get32(e + 56), get32(e + 60)};
            found.at = {c, index};
            found.parent_cluster = first;
            out.push_back(std::move(found));
        }
    }
    return true;
}

bool volume::find_in(u32 directory, std::string_view name, FOUND &out, bool &found) {
    found = false;
    std::vector<FOUND> entries;
    if (!read_directory(directory, entries)) return false;
    for (FOUND &f : entries) {
        if (!same_name(f.e.name, name)) continue;
        out = std::move(f);
        found = true;
        return true;
    }
    return true;
}

bool volume::resolve(std::string_view path, FOUND &out) {
    if (!io) return fail("no volume is open");
    std::vector<std::string> names;
    if (!split_path(path, names)) return fail("\"" + std::string(path) + "\" is not a FATX path");
    out = {};
    out.e.attributes = A_directory;
    out.e.first_cluster = root;
    for (size_t n = 0; n < names.size(); ++n) {
        if (!out.e.directory()) return fail(out.e.name + " is not a directory");
        if (n >= max_depth) return fail("the path is too deep");
        FOUND next;
        bool found = false;
        if (!find_in(out.e.first_cluster, names[n], next, found)) return false;
        if (!found) return fail(names[n] + " was not found");
        out = std::move(next);
    }
    return true;
}

bool volume::resolve_parent(std::string_view path, u32 &parent_cluster, std::string &leaf) {
    if (!io) return fail("no volume is open");
    std::vector<std::string> names;
    if (!split_path(path, names) || names.empty()) return fail("\"" + std::string(path) + "\" is not a FATX path");
    leaf = names.back();
    std::string parent;
    for (size_t n = 0; n + 1 < names.size(); ++n) parent += names[n] + "/";
    FOUND dir;
    if (!resolve(parent, dir)) return false;
    if (!dir.e.directory()) return fail(dir.e.name + " is not a directory");
    if (!dir.e.first_cluster) return fail(dir.e.name + " has no clusters");
    parent_cluster = dir.e.first_cluster;
    return true;
}

bool volume::stat(std::string_view path, entry &out) {
    FOUND found;
    if (!resolve(path, found)) return false;
    out = found.e;
    return true;
}

bool volume::list(std::string_view path, std::vector<entry> &out) {
    out.clear();
    FOUND dir;
    if (!resolve(path, dir)) return false;
    if (!dir.e.directory()) return fail(dir.e.name + " is not a directory");
    std::vector<FOUND> entries;
    if (!read_directory(dir.e.first_cluster, entries)) return false;
    out.reserve(entries.size());
    for (FOUND &f : entries) out.push_back(std::move(f.e));
    return true;
}

bool volume::read_at(const entry &file, u64 offset, std::span<u8> out) {
    if (!io) return fail("no volume is open");
    if (file.directory()) return fail(file.name + " is a directory");
    if (offset > file.size || out.size() > file.size - offset) return fail("a read past the end of " + file.name);
    if (out.empty()) return true;
    if (!file.first_cluster) return fail(file.name + " has a size but no clusters");
    const u64 need = (offset + out.size() + cluster_size - 1) / cluster_size;
    std::vector<u32> list;
    if (!chain(file.first_cluster, need, list, false)) return false;
    if (list.size() < need) return fail(file.name + " is shorter on the disk than its size");
    u64 done = 0;
    u64 index = offset / cluster_size;
    u64 within = offset % cluster_size;
    while (done < out.size()) {
        u64 run = 1;
        while (index + run < list.size() && list[index + run] == list[index] + run) ++run;
        const u64 take = std::min<u64>(out.size() - done, run * cluster_size - within);
        if (!io->read(cluster_offset(list[index]) + within, out.subspan(done, take)))
            return fail(file.name + " could not be read");
        done += take;
        index += run;
        within = 0;
    }
    return true;
}

bool volume::read(std::string_view path, std::vector<u8> &out) {
    out.clear();
    FOUND found;
    if (!resolve(path, found)) return false;
    if (found.e.directory()) return fail(found.e.name + " is a directory");
    if (found.e.size) {
        if (!found.e.first_cluster) return fail(found.e.name + " has a size but no clusters");
        std::vector<u32> list;
        const u64 need = (static_cast<u64>(found.e.size) + cluster_size - 1) / cluster_size;
        if (!chain(found.e.first_cluster, need, list, false)) return false;
        if (list.size() < need) return fail(found.e.name + " is shorter on the disk than its size");
    }
    out.resize(found.e.size);
    return read_at(found.e, 0, out);
}

bool volume::write_entry(const LOCATION &at, const entry &e) {
    if (!valid_name(e.name)) return fail("\"" + e.name + "\" is not a name FATX accepts");
    u8 raw[entry_bytes];
    std::memset(raw, 0xFF, sizeof raw);
    raw[0] = static_cast<u8>(e.name.size());
    raw[1] = e.attributes;
    std::memcpy(raw + 2, e.name.data(), e.name.size());
    put32(raw + 44, e.first_cluster);
    put32(raw + 48, e.size);
    put32(raw + 52, e.stamps.created);
    put32(raw + 56, e.stamps.written);
    put32(raw + 60, e.stamps.accessed);
    if (!io->write(cluster_offset(at.cluster) + static_cast<u64>(at.index) * entry_bytes, raw))
        return fail("a directory entry could not be written");
    return true;
}

bool volume::mark_deleted(const LOCATION &at) {
    const u8 mark[1]{deleted_mark};
    if (!io->write(cluster_offset(at.cluster) + static_cast<u64>(at.index) * entry_bytes, mark))
        return fail("a directory entry could not be written");
    return true;
}

bool volume::fill_cluster(u32 cluster, u8 value) {
    const std::vector<u8> fill(cluster_size, value);
    if (!io->write(cluster_offset(cluster), fill)) return fail("a cluster could not be written");
    return true;
}

bool volume::free_slot(u32 directory, LOCATION &out) {
    std::vector<u32> list;
    if (!directory_clusters(directory, list)) return false;
    const u32 per_cluster = cluster_size / entry_bytes;
    std::vector<u8> cluster(cluster_size);
    for (size_t n = 0; n < list.size(); ++n) {
        if (!io->read(cluster_offset(list[n]), cluster)) return fail("a directory could not be read");
        for (u32 index = 0; index < per_cluster; ++index) {
            const u8 mark = cluster[index * entry_bytes];
            if (mark == deleted_mark) {
                out = {list[n], index};
                return true;
            }
            if (mark != end_mark && mark != end_mark_zero) continue;
            out = {list[n], index};
            const u8 end[1]{end_mark};
            if (index + 1 < per_cluster) {
                const u8 next = cluster[(index + 1) * entry_bytes];
                if (next != end_mark && next != end_mark_zero &&
                    !io->write(cluster_offset(list[n]) + static_cast<u64>(index + 1) * entry_bytes, end))
                    return fail("a directory could not be written");
            } else if (n + 1 < list.size()) {
                u8 next[1];
                if (!io->read(cluster_offset(list[n + 1]), next)) return fail("a directory could not be read");
                if (next[0] != end_mark && next[0] != end_mark_zero && !io->write(cluster_offset(list[n + 1]), end))
                    return fail("a directory could not be written");
            }
            return true;
        }
    }
    if (static_cast<u64>(list.size() + 1) * cluster_size > max_directory_bytes) return fail("the directory is full");
    std::vector<u32> extra;
    if (!allocate(1, extra) || !fill_cluster(extra[0], end_mark) || !fat_set(list.back(), extra[0]) || !flush())
        return false;
    out = {extra[0], 0};
    return true;
}

bool volume::allocate(u32 count, std::vector<u32> &out) {
    out.clear();
    if (!count) return true;
    for (u32 c = std::max<u32>(free_hint, 1); c <= clusters && out.size() < count; ++c) {
        u32 value = 0;
        if (!fat_get(c, value)) return false;
        if (!value) out.push_back(c);
    }
    if (out.size() < count) {
        out.clear();
        return fail("the volume is full");
    }
    if (!link(out)) return false;
    free_hint = out.back() + 1;
    if (free_count >= 0) free_count -= count;
    return true;
}

bool volume::link(const std::vector<u32> &list) {
    for (size_t n = 0; n < list.size(); ++n)
        if (!fat_set(list[n], n + 1 < list.size() ? list[n + 1] : end_of_chain())) return false;
    return true;
}

bool volume::free_chain(u32 first) {
    if (!first) return true;
    std::vector<u32> list;
    if (!chain(first, clusters, list, true)) return fail("a chain to free is damaged (" + last_error + ")");
    for (const u32 c : list) {
        if (!fat_set(c, 0)) return false;
        free_hint = std::min(free_hint, c);
    }
    if (free_count >= 0) free_count += static_cast<i64>(list.size());
    return true;
}

bool volume::write_clusters(const std::vector<u32> &list, std::span<const u8> in) {
    u64 done = 0;
    size_t index = 0;
    while (index < list.size()) {
        size_t run = 1;
        while (index + run < list.size() && list[index + run] == list[index] + run) ++run;
        const u64 span_bytes = static_cast<u64>(run) * cluster_size;
        const u64 take = std::min<u64>(in.size() - done, span_bytes);
        if (take && !io->write(cluster_offset(list[index]), in.subspan(done, take)))
            return fail("a file's clusters could not be written");
        if (take < span_bytes) {
            const std::vector<u8> zeros(span_bytes - take, 0);
            if (!io->write(cluster_offset(list[index]) + take, zeros)) return fail("a cluster could not be written");
        }
        done += take;
        index += run;
    }
    return true;
}

bool volume::make_directory(std::string_view path, const times &stamps) {
    if (!writable()) return fail("the volume is read-only");
    u32 parent = 0;
    std::string leaf;
    if (!resolve_parent(path, parent, leaf)) return false;
    FOUND existing;
    bool found = false;
    if (!find_in(parent, leaf, existing, found)) return false;
    if (found) return existing.e.directory() || fail(leaf + " is a file");
    LOCATION slot;
    std::vector<u32> cluster;
    if (!free_slot(parent, slot) || !allocate(1, cluster) || !fill_cluster(cluster[0], end_mark) || !flush())
        return false;
    entry e;
    e.name = leaf;
    e.attributes = A_directory;
    e.first_cluster = cluster[0];
    e.stamps = stamps;
    return write_entry(slot, e);
}

bool volume::make_directories(std::string_view path, const times &stamps) {
    std::vector<std::string> names;
    if (!split_path(path, names)) return fail("\"" + std::string(path) + "\" is not a FATX path");
    std::string prefix;
    for (const std::string &name : names) {
        prefix += name + "/";
        if (!make_directory(prefix, stamps)) return false;
    }
    return true;
}

bool volume::release(const std::vector<u32> &list) {
    for (const u32 c : list) {
        if (!fat_set(c, 0)) return false;
        free_hint = std::min(free_hint, c);
    }
    if (free_count >= 0) free_count += static_cast<i64>(list.size());
    return true;
}

bool volume::write_file_from(std::string_view path, u64 size, const file_source &source, const times &stamps, u8 attributes) {
    if (!writable()) return fail("the volume is read-only");
    if (size > 0xFFFFFFFFull) return fail("a FATX file holds less than 4 GB");
    std::vector<u32> list;
    if (!allocate(static_cast<u32>((size + cluster_size - 1) / cluster_size), list)) return false;
    const auto give_up = [&] {
        const std::string why = last_error;
        static_cast<void>(release(list) && flush());
        last_error = why;
        return false;
    };
    // The bytes, in pieces of whole clusters that follow each other on the disk.
    const size_t most = std::max<size_t>(1, (size_t{1} << 20) / cluster_size);
    std::vector<u8> piece;
    u64 done = 0;
    for (size_t at = 0; at < list.size();) {
        size_t run = 1;
        while (run < most && at + run < list.size() && list[at + run] == list[at] + run) ++run;
        piece.assign(run * cluster_size, 0);
        const size_t take = static_cast<size_t>(std::min<u64>(size - done, piece.size()));
        if (!source(done, {piece.data(), take})) {
            last_error = "its bytes could not be read";
            return give_up();
        }
        if (!io->write(cluster_offset(list[at]), piece)) {
            last_error = "a file's clusters could not be written";
            return give_up();
        }
        done += take;
        at += run;
    }
    return place_file(path, list.empty() ? 0 : list[0], static_cast<u32>(size), stamps, attributes) || give_up();
}

// A file's entry, for bytes that are on the disk already, its directories made where they are not there.
bool volume::place_file(std::string_view path, u32 first, u32 size, const times &stamps, u8 attributes) {
    const size_t slash = path.find_last_of('/');
    if (slash != std::string_view::npos && !make_directories(path.substr(0, slash), stamps)) return false;
    u32 parent = 0;
    std::string leaf;
    FOUND existing;
    bool found = false;
    if (!resolve_parent(path, parent, leaf) || !find_in(parent, leaf, existing, found)) return false;
    if (found && existing.e.directory()) return fail(leaf + " is a directory");
    LOCATION slot = existing.at;
    if ((!found && !free_slot(parent, slot)) || !flush()) return false;
    entry e;
    e.name = found ? existing.e.name : leaf;
    e.attributes = static_cast<u8>(attributes & ~A_directory);
    e.first_cluster = first;
    e.size = size;
    e.stamps = stamps;
    if (!write_entry(slot, e)) return false;
    // (The file is there from here on: what it replaced gives its clusters back, and a failure at that leaves them lost, not it.)
    if (found) static_cast<void>(free_chain(existing.e.first_cluster) && flush());
    return true;
}

bool volume::write_file(std::string_view path, std::span<const u8> in, const times &stamps, u8 attributes) {
    if (!writable()) return fail("the volume is read-only");
    if (in.size() > 0xFFFFFFFFull) return fail("a FATX file holds less than 4 GB");
    u32 parent = 0;
    std::string leaf;
    if (!resolve_parent(path, parent, leaf)) return false;
    FOUND existing;
    bool found = false;
    if (!find_in(parent, leaf, existing, found)) return false;
    if (found && existing.e.directory()) return fail(leaf + " is a directory");
    LOCATION slot = existing.at;
    if (!found && !free_slot(parent, slot)) return false;
    std::vector<u32> list;
    const u32 need = static_cast<u32>((in.size() + cluster_size - 1) / cluster_size);
    if (!allocate(need, list) || !write_clusters(list, in) || !flush()) return false;
    entry e;
    e.name = found ? existing.e.name : leaf;
    e.attributes = static_cast<u8>(attributes & ~A_directory);
    e.first_cluster = list.empty() ? 0 : list[0];
    e.size = static_cast<u32>(in.size());
    e.stamps = stamps;
    if (!found) return write_entry(slot, e);
    return write_entry(slot, e) && free_chain(existing.e.first_cluster) && flush();
}

bool volume::truncate(std::string_view path, u32 size, u32 written) {
    if (!writable()) return fail("the volume is read-only");
    FOUND found;
    if (!resolve(path, found)) return false;
    entry e = found.e;
    if (e.directory()) return fail(e.name + " is a directory");
    const u64 had = (static_cast<u64>(e.size) + cluster_size - 1) / cluster_size;
    const u64 need = (static_cast<u64>(size) + cluster_size - 1) / cluster_size;
    std::vector<u32> list;
    if (had && (!e.first_cluster || !chain(e.first_cluster, had, list, false) || list.size() < had))
        return fail(e.name + "'s chain is damaged");
    if (need < had) {
        const u32 first = e.first_cluster;
        e.size = size;
        e.stamps.written = written;
        if (!need) e.first_cluster = 0;
        if (!write_entry(found.at, e)) return false;
        if (!need) return free_chain(first) && flush();
        u32 rest = 0;
        if (!fat_get(list[need - 1], rest) || !fat_set(list[need - 1], end_of_chain())) return false;
        return (end_value(rest) || free_chain(rest)) && flush();
    }
    if (size > e.size && had) {
        const u64 tail_start = e.size, tail_end = std::min<u64>(size, had * cluster_size);
        if (tail_end > tail_start) {
            const std::vector<u8> zeros(tail_end - tail_start, 0);
            const u64 cluster_index = tail_start / cluster_size;
            if (!io->write(cluster_offset(list[cluster_index]) + tail_start % cluster_size, zeros))
                return fail(e.name + " could not be written");
        }
    }
    if (need > had) {
        std::vector<u32> extra;
        if (!allocate(static_cast<u32>(need - had), extra)) return false;
        for (const u32 c : extra)
            if (!fill_cluster(c, 0)) return false;
        if (had && !fat_set(list.back(), extra[0])) return false;
        if (!flush()) return false;
        if (!had) e.first_cluster = extra[0];
    }
    e.size = size;
    e.stamps.written = written;
    return write_entry(found.at, e);
}

bool volume::remove_found(const FOUND &found) {
    if (found.e.directory() && found.e.first_cluster) {
        std::vector<FOUND> children;
        if (!read_directory(found.e.first_cluster, children)) return false;
        if (!children.empty()) return fail(found.e.name + " is not empty");
    }
    if (found.e.first_cluster) {
        std::vector<u32> list;
        if (!chain(found.e.first_cluster, clusters, list, true))
            return fail(found.e.name + "'s chain is damaged (" + last_error + ")");
    }
    return mark_deleted(found.at) && free_chain(found.e.first_cluster) && flush();
}

bool volume::remove(std::string_view path) {
    if (!writable()) return fail("the volume is read-only");
    FOUND found;
    if (!resolve(path, found)) return false;
    if (!found.at.cluster) return fail("the root directory cannot be removed");
    return remove_found(found);
}

bool volume::remove_tree(std::string_view path) {
    if (!writable()) return fail("the volume is read-only");
    FOUND top;
    if (!resolve(path, top)) return false;
    if (!top.at.cluster) return fail("the root directory cannot be removed");
    struct PENDING {
        FOUND found;
        bool expanded{};
    };
    std::vector<PENDING> stack{{top, false}};
    std::vector<u32> seen;
    while (!stack.empty()) {
        PENDING &item = stack.back();
        if (!item.found.e.directory() || !item.found.e.first_cluster || item.expanded) {
            const FOUND f = item.found;
            stack.pop_back();
            if (!remove_found(f)) return false;
            continue;
        }
        item.expanded = true;
        if (std::find(seen.begin(), seen.end(), item.found.e.first_cluster) != seen.end() || stack.size() > max_depth)
            return fail("the directory tree is damaged");
        seen.push_back(item.found.e.first_cluster);
        std::vector<FOUND> children;
        if (!read_directory(item.found.e.first_cluster, children)) return false;
        for (FOUND &child : children) stack.push_back({std::move(child), false});
    }
    return true;
}

bool volume::rename(std::string_view path, std::string_view new_name) {
    if (!writable()) return fail("the volume is read-only");
    if (!valid_name(new_name)) return fail("\"" + std::string(new_name) + "\" is not a name FATX accepts");
    FOUND found;
    if (!resolve(path, found)) return false;
    if (!found.at.cluster) return fail("the root directory has no name");
    FOUND other;
    bool exists = false;
    if (!find_in(found.parent_cluster, new_name, other, exists)) return false;
    if (exists && (other.at.cluster != found.at.cluster || other.at.index != found.at.index))
        return fail(std::string(new_name) + " is there already");
    entry e = found.e;
    e.name = new_name;
    return write_entry(found.at, e);
}

bool volume::set_times(std::string_view path, const times &stamps) {
    if (!writable()) return fail("the volume is read-only");
    FOUND found;
    if (!resolve(path, found)) return false;
    if (!found.at.cluster) return fail("the root directory has no times");
    found.e.stamps = stamps;
    return write_entry(found.at, found.e);
}

bool volume::set_attributes(std::string_view path, u8 attributes) {
    if (!writable()) return fail("the volume is read-only");
    FOUND found;
    if (!resolve(path, found)) return false;
    if (!found.at.cluster) return fail("the root directory has no attributes");
    found.e.attributes = static_cast<u8>((attributes & ~A_directory) | (found.e.attributes & A_directory));
    return write_entry(found.at, found.e);
}

bool volume::flush() {
    if (!io) return fail("no volume is open");
    for (size_t page = 0; page < fat_dirty.size(); ++page) {
        if (!fat_dirty[page]) continue;
        if (!io->write(base + superblock_bytes + static_cast<u64>(page) * fat_page_bytes, {fat_pages[page].get(), fat_page_bytes}))
            return fail("the FAT could not be written");
        fat_dirty[page] = 0;
    }
    return true;
}

u32 volume::free_clusters() {
    if (!io) return 0;
    if (free_count < 0) {
        i64 count = 0;
        for (u32 c = 1; c <= clusters; ++c) {
            u32 value = 0;
            if (!fat_get(c, value)) return 0;
            if (!value) ++count;
        }
        free_count = count;
    }
    return static_cast<u32>(free_count);
}

bool volume::free_ranges(std::vector<std::pair<u64, u64>> &out) {
    out.clear();
    if (!io) return fail("no volume is open");
    for (u32 c = 1; c <= clusters; ++c) {
        u32 value = 0;
        if (!fat_get(c, value)) return false;
        if (value) continue;
        const u64 at = cluster_offset(c);
        if (!out.empty() && out.back().first + out.back().second == at) out.back().second += cluster_size;
        else out.emplace_back(at, cluster_size);
    }
    return true;
}

} // namespace fatx
