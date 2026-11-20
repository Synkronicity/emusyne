#include <cstring>

#include "support.h"

namespace fatx_test {

namespace {

std::vector<u8> pattern(u64 size, u8 seed) {
    std::vector<u8> out(size);
    for (u64 n = 0; n < size; ++n) out[n] = static_cast<u8>(seed + n * 7 + (n >> 9));
    return out;
}

u32 le32(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }

void times_and_names() {
    const fatx::date_time when{2026, 11, 18, 20, 31, 4};
    const u32 stamp = fatx::encode_time(when);
    const fatx::date_time back = fatx::decode_time(stamp);
    check(back.year == 2026 && back.month == 11 && back.day == 18 && back.hour == 20 && back.minute == 31 &&
              back.second == 4,
          "a time decodes as it was encoded");
    check(fatx::time_text(stamp) == "2026-11-18 20:31:04", "time text: " + fatx::time_text(stamp));
    check(fatx::encode_time({1999, 1, 1, 0, 0, 0}) == fatx::encode_time({2000, 1, 1, 0, 0, 0}), "years clamp at 2000");
    check(fatx::valid_name("TitleMeta.xbx"), "a plain name");
    check(fatx::valid_name(std::string(42, 'a')), "42 characters");
    check(!fatx::valid_name(std::string(43, 'a')), "43 characters");
    check(!fatx::valid_name(""), "an empty name");
    check(!fatx::valid_name(".") && !fatx::valid_name(".."), "dot names");
    check(!fatx::valid_name("a/b") && !fatx::valid_name("a:b") && !fatx::valid_name("a*") && !fatx::valid_name("a\x7f"),
          "refused characters");
    check(fatx::valid_name("Save Game #1 (copy)"), "spaces and punctuation");
    check(fatx::same_name("UDATA", "udata") && !fatx::same_name("UDATA", "UDATAX"), "names compare without case");
    std::vector<std::string> names;
    check(fatx::split_path("/UDATA\\4d530004//save/", names) && names.size() == 3 && names[2] == "save",
          "paths split at either slash");
    check(!fatx::split_path("UDATA/a:b", names), "a bad name in a path");
}

void piece_disk() {
    fatx::piece_io disk(1 << 20);
    const std::vector<u8> a(100, 1), b(50, 2), c(10, 3);
    check(disk.write(1000, a) && disk.write(1100, b) && disk.write(5000, c) && disk.write(1050, c), "piece writes");
    const std::vector<disk_piece> pieces = disk.pieces();
    check(pieces.size() == 2 && pieces[0].offset == 1000 && pieces[0].bytes.size() == 150 && pieces[1].offset == 5000,
          "adjoining and overlapping writes join");
    std::vector<u8> out(200);
    check(disk.read(990, out), "piece read");
    check(out[0] == 0 && out[10] == 1 && out[60] == 3 && out[69] == 3 && out[70] == 1 && out[110] == 2 && out[160] == 0,
          "a read sees the runs over zeros");
    check(!disk.write((1 << 20) - 5, a), "a write past the end");
}

void geometry() {
    // 16-bit entries below 65525 clusters, 32-bit from there.
    memory_volume narrow(u64(2) << 20, 512, 1);
    check(!narrow.v.wide() && narrow.v.cluster_bytes() == 512, "a 2 MB volume of 512-byte clusters is FATX16");
    memory_volume wide(u64(33) << 20, 512, 1);
    check(wide.v.wide(), "a 33 MB volume of 512-byte clusters is FATX32");
    // A memory unit: 8 MB, 4 KB pages as sectors, 4 to a cluster: FAT in the page after the superblock,
    // the root directory in the page after that, 511 clusters.
    memory_volume mu(u64(8) << 20, fatx::memory_unit_sector_bytes, 4);
    check(mu.v.cluster_bytes() == 16384 && mu.v.cluster_count() == 511, "a memory unit's clusters");
    check(mu.bytes[0x1000] == 0xF8 && mu.bytes[0x1001] == 0xFF && mu.bytes[0x1002] == 0xFF && mu.bytes[0x1003] == 0xFF,
          "a memory unit's FAT");
    check(mu.bytes[0x2000] == 0xFF, "a memory unit's empty root");
    check(mu.v.free_clusters() == 510, "510 blocks free on a new memory unit");
    check(std::memcmp(mu.bytes.data(), "FATX", 4) == 0 && le32(&mu.bytes[8]) == 4 && le32(&mu.bytes[12]) == 1,
          "a memory unit's superblock");
    // The retail partitions: 16 KB clusters, C: FATX16, E: FATX32.
    fatx::piece_io disk(u64(8) << 30);
    std::string error;
    for (const fatx::partition &p : fatx::retail_partitions) {
        fatx::format_options options;
        options.zeroed = true;
        check(fatx::format(disk, p.offset, p.size, options, error), std::string("format ") + p.letter);
    }
    fatx::volume c, e;
    check(c.open_partition(disk, 'C') && !c.wide() && c.cluster_bytes() == 16384, "C: is FATX16");
    check(e.open_partition(disk, 'e') && e.wide(), "E: is FATX32");
    check(e.check().clean() && c.check().clean(), "new partitions check clean");
    check(fatx::find_partition('Q') == nullptr, "no partition Q");
    fatx::volume not_one;
    check(!not_one.open_partition(disk, 'Q'), "opening a partition there is not");
    std::vector<u8> zeros(4096, 0);
    fatx::memory_io blank(zeros);
    check(!not_one.open(blank, 0, zeros.size(), 512), "a volume without a superblock is refused");
}

void files_and_directories() {
    memory_volume m(u64(2) << 20, 512, 4); // 2 KB clusters, 32 entries to a directory cluster
    fatx::volume &v = m.v;
    const fatx::times t{fatx::encode_time({2026, 1, 2, 3, 4, 6}), fatx::encode_time({2026, 2, 3, 4, 5, 8}),
                        fatx::encode_time({2026, 3, 4, 5, 6, 10})};
    check(v.make_directory("UDATA", t) && v.make_directory("UDATA", t), "mkdir, twice");
    check(v.make_directories("UDATA/4d530004/ABCDEF012345", t), "mkdir -p");
    const std::vector<u8> meta = pattern(5000, 3);
    check(v.write_file("udata/4D530004/TitleMeta.xbx", meta, t), "write a file through a differently cased path");
    fatx::entry e;
    check(v.stat("UDATA/4d530004/titlemeta.XBX", e) && e.size == 5000 && e.name == "TitleMeta.xbx", "stat");
    check(e.stamps.created == t.created && e.stamps.written == t.written && e.stamps.accessed == t.accessed,
          "times as written");
    std::vector<u8> back;
    check(v.read("UDATA/4d530004/TitleMeta.xbx", back) && back == meta, "read back");
    std::vector<u8> part(100);
    check(v.read_at(e, 4090, part) && std::equal(part.begin(), part.end(), meta.begin() + 4090), "read across clusters");
    check(!v.read_at(e, 4950, part), "a read past the end");
    // Replaced: the old clusters are freed.
    const u32 free_before = v.free_clusters();
    const std::vector<u8> shorter = pattern(100, 9);
    check(v.write_file("UDATA/4d530004/TitleMeta.xbx", shorter, t) && v.read("UDATA/4d530004/TitleMeta.xbx", back) &&
              back == shorter,
          "replace a file");
    check(v.free_clusters() == free_before + 2, "a replaced file's extra clusters are freed");
    // Truncate down, up, to zero.
    check(v.write_file("UDATA/f", pattern(7000, 1), t), "write f");
    check(v.truncate("UDATA/f", 3000, t.written) && v.read("UDATA/f", back) && back.size() == 3000 &&
              std::equal(back.begin(), back.end(), pattern(7000, 1).begin()),
          "truncate down");
    check(v.truncate("UDATA/f", 9000, t.written) && v.read("UDATA/f", back) && back.size() == 9000 && back[2999] ==
              pattern(7000, 1)[2999] && back[3000] == 0 && back[8999] == 0,
          "truncate up reads zeros");
    check(v.truncate("UDATA/f", 0, t.written) && v.stat("UDATA/f", e) && e.size == 0 && e.first_cluster == 0,
          "truncate to zero");
    check(v.truncate("UDATA/f", 10, t.written) && v.read("UDATA/f", back) && back == std::vector<u8>(10, 0),
          "grow an empty file");
    // Rename within the directory; clashes refused, a change of case allowed.
    check(v.rename("UDATA/f", "g") && v.stat("UDATA/g", e) && !v.stat("UDATA/f", e), "rename");
    check(v.write_file("UDATA/h", {}, t) && !v.rename("UDATA/g", "H"), "rename onto another name");
    check(v.rename("UDATA/g", "G") && v.stat("UDATA/g", e) && e.name == "G", "rename to another case");
    check(!v.rename("UDATA/G", "bad:name"), "rename to a bad name");
    // Times and attributes.
    const fatx::times later{t.created + 1, t.written + 2, t.accessed + 3};
    check(v.set_times("UDATA/G", later) && v.stat("UDATA/G", e) && e.stamps.written == later.written, "set times");
    check(v.set_attributes("UDATA/G", fatx::A_read_only | fatx::A_directory) && v.stat("UDATA/G", e) &&
              e.attributes == fatx::A_read_only,
          "set attributes (a file stays a file)");
    // Removing: a non-empty directory refused; trees go whole.
    check(!v.remove("UDATA/4d530004"), "remove a non-empty directory");
    check(!v.remove(""), "remove the root");
    check(v.remove("UDATA/h") && !v.stat("UDATA/h", e), "remove a file");
    check(v.remove_tree("UDATA/4d530004") && !v.stat("UDATA/4d530004", e), "remove a tree");
    check(!v.make_directory("UDATA/G", t), "mkdir where a file is");
    check(!v.write_file("UDATA", meta, t), "write where a directory is");
    check(!v.write_file("nowhere/x", meta, t), "write into a missing directory");
    std::vector<fatx::entry> listed;
    check(!v.list("UDATA/G", listed), "list a file");
    // A directory grows past its first cluster, and its deleted slots are used again.
    check(v.make_directory("many", t), "mkdir many");
    for (u32 n = 0; n < 100; ++n)
        check(v.write_file("many/file" + std::to_string(n), pattern(n * 37, static_cast<u8>(n)), t), "many files");
    check(v.list("many", listed) && listed.size() == 100, "100 entries listed");
    for (u32 n = 0; n < 100; n += 3) check(v.remove("many/file" + std::to_string(n)), "remove every third");
    fatx::entry dir;
    check(v.stat("many", dir), "stat many");
    for (u32 n = 0; n < 30; ++n) check(v.write_file("many/again" + std::to_string(n), {}, t), "refill");
    check(v.list("many", listed) && listed.size() == 96, "deleted slots are used again");
    const fatx::check_report report = v.check();
    check(report.clean() && report.notes == 0, "the checker is clean after all that");
    for (const std::string &line : report.messages) std::fprintf(stderr, "  %s\n", line.c_str());
}

void full_volume() {
    memory_volume m(u64(256) << 10, 512, 1);
    fatx::volume &v = m.v;
    const fatx::times t{1, 2, 3};
    const u32 free = v.free_clusters();
    check(!v.write_file("big", pattern(u64(free + 1) * 512, 1), t), "a file larger than the free space");
    check(v.free_clusters() == free && v.check().clean(), "a failed write changes nothing");
    check(v.write_file("big", pattern(u64(free - 1) * 512, 1), t), "a file of all but one cluster");
    std::vector<u8> back;
    check(v.read("big", back) && back == pattern(u64(free - 1) * 512, 1), "read it back");
    check(v.free_clusters() == 1 && v.check().clean(), "one cluster left");
}

void read_only() {
    memory_volume m(u64(1) << 20, 512, 1);
    const fatx::times t{1, 2, 3};
    check(m.v.write_file("a", pattern(10, 1), t), "write before");
    fatx::memory_io ro(m.bytes, true);
    fatx::volume v;
    check(v.open(ro, 0, m.bytes.size(), 512), "open read-only");
    check(!v.write_file("b", pattern(10, 1), t) && !v.remove("a") && !v.make_directory("d", t), "writes refused");
    std::vector<u8> back;
    check(v.read("a", back) && back == pattern(10, 1), "reads work");
}

void checker_finds() {
    const fatx::times t{1, 2, 3};
    {
        memory_volume m(u64(1) << 20, 512, 1);
        check(m.v.write_file("a", pattern(2000, 1), t) && m.v.write_file("b", pattern(2000, 2), t), "write a, b");
        fatx::entry a, b;
        check(m.v.stat("a", a) && m.v.stat("b", b), "stat a, b");
        // b's chain made to run into a's: a cross-link.
        const u64 fat = fatx::superblock_bytes;
        m.bytes[fat + u64(b.first_cluster) * 2] = static_cast<u8>(a.first_cluster);
        m.bytes[fat + u64(b.first_cluster) * 2 + 1] = static_cast<u8>(a.first_cluster >> 8);
        fatx::volume v;
        check(v.open(m.io, 0, m.bytes.size(), 512), "reopen");
        const fatx::check_report r = v.check();
        check(!r.clean() && r.cross_links >= 1 && r.lost_clusters >= 1, "a cross-link and the clusters it orphans");
    }
    {
        memory_volume m(u64(1) << 20, 512, 1);
        check(m.v.write_file("a", pattern(2000, 1), t), "write a");
        fatx::entry a;
        check(m.v.stat("a", a), "stat a");
        // a's chain made to loop onto itself.
        const u64 fat = fatx::superblock_bytes;
        const u32 second = a.first_cluster + 1;
        m.bytes[fat + u64(second) * 2] = static_cast<u8>(a.first_cluster);
        m.bytes[fat + u64(second) * 2 + 1] = static_cast<u8>(a.first_cluster >> 8);
        fatx::volume v;
        check(v.open(m.io, 0, m.bytes.size(), 512), "reopen");
        std::vector<u8> back;
        check(!v.read("a", back) || back.size() == 2000, "a looping chain reads no further than its size");
        check(!v.remove("a"), "a looping chain is not freed");
        const fatx::check_report r = v.check();
        check(!r.clean() && r.errors >= 1, "a loop");
    }
    {
        memory_volume m(u64(1) << 20, 512, 1);
        check(m.v.write_file("a", pattern(600, 1), t), "write a");
        // A cluster marked used that nothing holds.
        const u64 fat = fatx::superblock_bytes;
        m.bytes[fat + 300 * 2] = 0xFF;
        m.bytes[fat + 300 * 2 + 1] = 0xFF;
        fatx::volume v;
        check(v.open(m.io, 0, m.bytes.size(), 512), "reopen");
        const fatx::check_report r = v.check();
        check(r.lost_clusters == 1 && r.errors == 0 && !r.clean(), "one lost cluster");
    }
    {
        memory_volume m(u64(1) << 20, 512, 1);
        check(m.v.write_file("a", pattern(600, 1), t) && m.v.write_file("b", pattern(10, 1), t), "write a, b");
        // The root's first entry: a's size set past its two clusters; the second's name length past 42.
        const u64 root = fatx::superblock_bytes + 4096;
        m.bytes[root + 48 + 1] = 0x10;
        m.bytes[root + 64] = 60;
        fatx::volume v;
        check(v.open(m.io, 0, m.bytes.size(), 512), "reopen");
        std::vector<u8> back;
        check(!v.read("a", back), "a size past the chain fails the read");
        const fatx::check_report r = v.check();
        check(r.bad_chains >= 1 && r.bad_entries >= 1, "a short chain and a bad name length");
    }
}

} // namespace

int run_unit() {
    times_and_names();
    piece_disk();
    geometry();
    files_and_directories();
    full_volume();
    read_only();
    checker_finds();
    return finish("unit");
}

} // namespace fatx_test
