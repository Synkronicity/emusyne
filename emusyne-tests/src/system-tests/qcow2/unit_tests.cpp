#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "helpers/qcow2/qcow2_format.h"
#include "qcow2_host.h"

#include "support.h"
#include "synth_image.h"
#include "tests.h"

namespace qcow2_test {

namespace {

using qcow2::get_be;
using qcow2::put_be;

std::string name_of(const synth_spec &s) {
    return "v" + std::to_string(s.version) + " c" + std::to_string(s.cluster_bits) + " r" +
           std::to_string(1u << s.refcount_order) + (s.extended_l2 ? " xl2" : "") + (s.snapshot ? " snap" : "");
}

synth_spec base_spec(u32 version, u32 cluster_bits, u32 order, bool extended, bool snapshot) {
    synth_spec s;
    s.version = version;
    s.cluster_bits = cluster_bits;
    s.refcount_order = order;
    s.extended_l2 = extended;
    s.snapshot = snapshot;
    const u64 cluster = 1ull << cluster_bits;
    const u64 coverage = cluster * (cluster / (extended ? 16 : 8));
    s.size = coverage <= (1u << 20) ? coverage * 2 + cluster * 5 / 2 : 4ull << 20;
    s.size = (s.size + 511) / 512 * 512;
    const u64 clusters = (s.size + cluster - 1) / cluster;
    s.clusters.push_back({0, SK_data, 1});
    s.clusters.push_back({3, SK_data, 2});
    if (version >= 3) s.clusters.push_back({4, SK_zero, 0});
    s.clusters.push_back({5, SK_compressed, 3});
    s.clusters.push_back({7, SK_compressed, 41});
    s.clusters.push_back({clusters - 1, SK_data, 4});
    if (clusters > coverage / cluster + 2) s.clusters.push_back({coverage / cluster + 1, SK_data, 5});
    if (extended) s.clusters.push_back({8, SK_data, 6, 0x0f0f'00ff, 0xf000'0000});
    if (extended) s.clusters.push_back({9, SK_data, 7, 0, 0});
    return s;
}

void synthetic_matrix() {
    for (u32 version : {2u, 3u}) {
        for (u32 bits : {9u, 12u, 14u, 16u}) {
            for (u32 order : {0u, 4u, 6u}) {
                if (version == 2 && order != 4) continue;
                for (bool extended : {false, true}) {
                    if (extended && (version < 3 || bits < 14)) continue;
                    for (bool snapshot : {false, true}) {
                        if (snapshot && order == 0) continue;
                        const synth_spec spec = base_spec(version, bits, order, extended, snapshot);
                        const std::string label = "synthetic " + name_of(spec);
                        const synth_image built = build_image(spec);
                        opened_image o = open_memory(built.image, memory_options());
                        if (!check(o.img != nullptr, label + ": opens (" + o.error + ")")) continue;
                        qcow2::image &img = *o.img;
                        check(img.size() == spec.size, label + ": size");
                        reads_match(img, built.expected, ~0u, label);
                        if (snapshot) {
                            check(img.snapshots().size() == 1, label + ": one snapshot");
                            reads_match(img, built.expected, 0, label + " snapshot");
                        }
                        const qcow2::check_report report = img.check();
                        check(report.clean(), label + ": check clean" +
                                                  (report.messages.empty() ? "" : " (" + report.messages[0] + ")"));
                        u64 value = 0;
                        check(img.refcount(0, value) && value == 1, label + ": header refcount");
                        check(img.refcount(built.l2_tables[0] >> bits, value) && value == (snapshot ? 2u : 1u),
                              label + ": L2 table refcount");
                        check(img.refcount(1u << 30, value) && value == 0, label + ": refcount past the table");
                        opened_image tiny = open_memory(built.image, memory_options(nullptr, 1));
                        check(tiny.img && tiny.img->table_cache().memory_bytes() <= 4096, label + ": one-slice cache");
                        if (tiny.img) reads_match(*tiny.img, built.expected, ~0u, label + " one-slice cache");
                        check(o.state->out_of_bounds_reads == 0, label + ": no reads past the file");
                    }
                }
            }
        }
    }
}

synth_spec plain_spec() {
    synth_spec s;
    s.size = 1 << 20;
    s.snapshot = true;
    s.clusters = {{0, SK_data, 1}, {2, SK_zero, 0}, {3, SK_compressed, 9}, {15, SK_data, 2}};
    return s;
}

void expect_refused(std::vector<u8> bytes, const std::string &needle, const std::string &label,
                    const memory_files *files = nullptr) {
    opened_image o = open_memory(std::move(bytes), memory_options(files));
    check(!o.img && o.error.find(needle) != std::string::npos, "refuses " + label + " (got: " + o.error + ")");
}

void expect_read_error(std::vector<u8> bytes, const std::string &needle, const std::string &label,
                       qcow2::open_options options = memory_options()) {
    opened_image o = open_memory(std::move(bytes), options);
    if (!check(o.img != nullptr, label + ": opens (" + o.error + ")")) return;
    std::vector<u8> all(o.img->size());
    const bool ok = o.img->read(0, all);
    check(!ok && o.img->error().find(needle) != std::string::npos,
          "read error for " + label + " (got: " + (ok ? std::string("success") : o.img->error()) + ")");
    check(o.state->out_of_bounds_reads == 0, label + ": no reads past the file");
}

std::vector<u8> with(std::vector<u8> bytes, u64 offset, u64 value, u32 width) {
    if (offset + width > bytes.size()) bytes.resize(offset + width, 0);
    put_be(&bytes[offset], value, width);
    return bytes;
}

void header_refusals() {
    const synth_image b = build_image(plain_spec());
    const std::vector<u8> &img = b.image;
    expect_refused(with(img, 0, 0x12345678, 4), "not a qcow2 image", "a bad magic");
    expect_refused(with(img, 4, 1, 4), "unsupported qcow2 version 1", "version 1");
    expect_refused(with(img, 4, 4, 4), "unsupported qcow2 version 4", "version 4");
    expect_refused(with(img, 20, 8, 4), "unsupported cluster size", "256-byte clusters");
    expect_refused(with(img, 20, 22, 4), "unsupported cluster size", "4 MB clusters");
    expect_refused(with(img, 100, 96, 4), "header too short", "a short v3 header");
    expect_refused(with(img, 100, 0x2'0000, 4), "exceeds the cluster size", "a header past its cluster");
    expect_refused(with(img, 8, 0x1'0008, 8), "invalid backing file offset", "a backing name past cluster 0");
    expect_refused(with(img, 96, 7, 4), "refcount width", "128-bit refcounts");
    expect_refused(with(img, 32, 1, 4), "encrypted", "AES encryption");
    expect_refused(with(img, 32, 2, 4), "encrypted", "LUKS encryption");
    expect_refused(with(with(img, 104, 1, 1), 72, qcow2::INCOMPAT_compression, 8), "zstd", "zstd compression");
    expect_refused(with(with(img, 104, 2, 1), 72, qcow2::INCOMPAT_compression, 8), "compression type 2",
                   "an unknown compression type");
    expect_refused(with(img, 104, 1, 1), "zstd", "zstd without its bit");
    expect_refused(with(img, 72, qcow2::INCOMPAT_compression, 8), "compression type bit", "the bit for deflate");
    expect_refused(with(img, 72, 1ull << 5, 8), "test feature five", "a named unknown feature");
    expect_refused(with(img, 72, 1ull << 40, 8), "unknown incompatible feature 0x10000000000", "an unnamed one");
    expect_refused(with(img, 56, 0, 4), "no refcount table", "no refcount table");
    expect_refused(with(img, 56, 200, 4), "refcount table too large", "a 12 MB refcount table");
    expect_refused(with(img, 48, b.refcount_table + 512, 8), "refcount table offset invalid", "an unaligned refcount table");
    expect_refused(with(img, 56, 100, 4), "refcount table offset invalid", "a refcount table past the file");
    expect_refused(with(img, 60, 65537, 4), "snapshot table too large", "65537 snapshots");
    expect_refused(with(img, 64, b.snapshot_table + 8, 8), "snapshot table offset invalid", "an unaligned snapshot table");
    expect_refused(with(with(img, 60, 0, 4), 64, 1ull << 63, 8), "snapshot table offset invalid",
                   "an empty snapshot table past 2^63");
    expect_refused(with(img, 36, 5u << 20, 4), "L1 table too large", "a 40 MB L1 table");
    expect_refused(with(img, 40, b.l1 + 512, 8), "L1 table offset invalid", "an unaligned L1 table");
    expect_refused(with(img, 36, 1'000'000, 4), "L1 table offset invalid", "an L1 table past the file");
    expect_refused(with(img, 36, 0, 4), "L1 table too small", "an L1 table too small for the disk");
    expect_refused(with(img, 24, 1ull << 62, 8), "too big", "a 4 EB disk");
    expect_refused(with(img, 72, qcow2::INCOMPAT_data_file, 8), "not named", "a data file with no name");
    expect_refused(with(img, 88, qcow2::AUTOCLEAR_data_file_raw, 8), "raw data file bit", "data-file-raw alone");
    expect_refused(with(with(img, 8, 0x800, 8), 16, 2000, 4), "backing file name too long", "a 2000-byte name");
    expect_refused(with(with(img, 8, 0x800, 8), 16, 4, 4), "cannot be opened here", "a backing file, no resolver");
    expect_refused(with(with(img, 112, 0x1234'5678, 4), 116, 0xff'ffff, 4), "header extension too large",
                   "an extension past the area");
    expect_refused(with(with(img, 112, qcow2::EXT_backing_format, 4), 116, 16, 4), "backing format name too long",
                   "a 16-byte format name");
    expect_refused(with(with(with(img, 88, qcow2::AUTOCLEAR_bitmaps, 8), 112, qcow2::EXT_bitmaps, 4), 116, 23, 4),
                   "bitmaps extension length", "a short bitmaps extension");
    expect_refused(with(with(img, 112, qcow2::EXT_crypto, 4), 116, 16, 4), "encryption header extension",
                   "a crypto extension, no encryption");
    expect_refused(with(img, b.snapshot_table + 36, 2000, 4), "too much extra data", "2000 bytes of snapshot extra");
    expect_refused(with(img, 60, 2000, 4), "past the end of the file", "a snapshot table past the file");
    std::vector<u8> tiny(img.begin(), img.begin() + 71);
    expect_refused(tiny, "not a qcow2 image", "a 71-byte file");
    std::vector<u8> short_v3(img.begin(), img.begin() + 100);
    expect_refused(short_v3, "truncated", "a 100-byte v3 file");
    std::vector<u8> extended = build_image([] {
        synth_spec s;
        s.cluster_bits = 12;
        s.size = 1 << 16;
        return s;
    }()).image;
    expect_refused(with(extended, 72, qcow2::INCOMPAT_extended_l2, 8), "subcluster size", "128-byte subclusters");
}

void read_errors() {
    const synth_image b = build_image(plain_spec());
    const std::vector<u8> &img = b.image;
    const u64 l2 = b.l2_tables[0];
    expect_read_error(with(img, b.l1, l2 | 1, 8), "reserved bits", "an L1 entry's reserved bit");
    expect_read_error(with(img, b.l1, l2 + 512, 8), "not cluster aligned", "an unaligned L2 table");
    expect_read_error(with(img, b.l1, 1ull << 40, 8), "past the end of the file", "an L2 table past the file");
    expect_read_error(with(img, l2, get_be(&img[l2], 8) | 2, 8), "reserved bits set", "an L2 entry's reserved bit");
    expect_read_error(with(img, l2, b.hosts.at(0) + 512, 8), "not cluster aligned", "an unaligned data cluster");
    const u64 compressed_slot = l2 + 3 * 8;
    const u64 entry = get_be(&img[compressed_slot], 8);
    expect_read_error(with(img, compressed_slot, (entry & ~((1ull << 54) - 1)) | (1ull << 50), 8),
                      "compressed cluster past the end", "compressed data past the file");
    std::vector<u8> garbage = img;
    std::memset(&garbage[b.hosts.at(3)], 0xff, 64);
    expect_read_error(garbage, "does not inflate", "corrupt deflate data");
    qcow2::open_options no_inflate = memory_options();
    no_inflate.inflate = nullptr;
    expect_read_error(img, "cannot be read here", "no inflater", no_inflate);

    synth_spec v2 = plain_spec();
    v2.version = 2;
    v2.clusters = {{0, SK_data, 1}};
    const synth_image b2 = build_image(v2);
    expect_read_error(with(b2.image, b2.l2_tables[0] + 8, 1, 8), "zero cluster in a version 2 image", "a v2 zero flag");

    synth_spec small = plain_spec();
    small.cluster_bits = 9;
    small.snapshot = false;
    small.size = 64 << 10;
    const synth_image b9 = build_image(small);
    const u64 slot9 = b9.l2_tables[0] + 3 * 8;
    expect_read_error(with(b9.image, slot9, get_be(&b9.image[slot9], 8) | (1ull << 57), 8), "reserved bits",
                      "compressed offset bits past 55");

    synth_spec x = plain_spec();
    x.extended_l2 = true;
    x.clusters = {{0, SK_data, 1, 0xff, 0}, {1, SK_compressed, 5}};
    const synth_image bx = build_image(x);
    const u64 xl2 = bx.l2_tables[0];
    expect_read_error(with(bx.image, xl2 + 8, 0x1ull | (0x1ull << 32), 8), "invalid subcluster bitmap",
                      "a subcluster both allocated and zero");
    expect_read_error(with(with(bx.image, xl2 + 32, 0, 8), xl2 + 40, 0x10, 8), "invalid subcluster bitmap",
                      "allocated subclusters in an unallocated cluster");
    expect_read_error(with(bx.image, xl2 + 24, 0x1, 8), "subcluster bitmap", "a compressed cluster's bitmap");

    std::shared_ptr<fault_state> st;
    for (u64 nth = 1; nth < 12; ++nth) {
        opened_image o = open_memory(img, memory_options());
        if (!check(o.img != nullptr, "fault reads: opens")) return;
        const u64 before = o.state->reads;
        o.state->fail_read = before + nth;
        std::vector<u8> all(o.img->size());
        const bool failed = !o.img->read(0, all);
        if (o.state->reads >= before + nth) {
            check(failed && !o.img->error().empty(), "a failed file read fails the disk read (" + std::to_string(nth) + ")");
        }
        o.state->fail_read = 0;
        check(o.img->read(0, all) && all == b.expected, "reads after a failed one are whole (" + std::to_string(nth) + ")");
    }
}

void edge_cases() {
    const synth_image b = build_image(plain_spec());
    for (u64 bit : {u64{qcow2::INCOMPAT_dirty}, u64{qcow2::INCOMPAT_corrupt}}) {
        opened_image o = open_memory(with(b.image, 72, bit, 8), memory_options());
        if (!check(o.img != nullptr, "flagged image opens (" + o.error + ")")) continue;
        check(reads_match(*o.img, b.expected, ~0u, "flagged image"), "flagged image reads");
        if (bit == qcow2::INCOMPAT_dirty) check(o.img->dirty() && o.img->read_only_reason().empty(), "dirty, writable");
        else check(o.img->corrupt() && !o.img->read_only_reason().empty(), "corrupt is read-only");
    }
    opened_image extra = open_memory(with(with(b.image, 80, ~0ull, 8), 88, ~3ull, 8), memory_options());
    check(extra.img != nullptr, "unknown compatible and autoclear bits open (" + extra.error + ")");

    opened_image o = open_memory(b.image, memory_options());
    if (!check(o.img != nullptr, "plain opens")) return;
    qcow2::image &img = *o.img;
    std::vector<u8> one(1);
    check(!img.read(img.size(), one) && !img.error().empty(), "a read past the disk fails");
    check(img.read(img.size(), std::span<u8>()), "an empty read at the end");
    check(!img.read(~0ull, one), "an overflowing read fails");
    check(img.snapshots().size() == 1, "one snapshot");
    if (!img.snapshots().empty()) {
        const qcow2::snapshot &s = img.snapshots()[0];
        check(s.id == "1" && s.name == "snap" && s.date_sec == 1'700'000'000 && s.date_nsec == 123'456'789 &&
                  s.vm_clock_nsec == 987'654'321 && s.vm_state_size == 0 && s.disk_size == img.size() &&
                  s.icount == ~0ull && s.extra_data_size == 32 && s.unknown_extra.size() == 8 &&
                  get_be(s.unknown_extra.data(), 8) == 0x5a5a'0102'0304'a5a5ull,
              "snapshot table fields");
        check(img.find_snapshot("1") == 0 && img.find_snapshot("snap") == 0 && img.find_snapshot("x") == -1,
              "snapshots by id and name");
    }
    check(!img.read_snapshot(1, 0, one), "no second snapshot");
    u64 value = 0;
    check(img.refcount(b.hosts.at(0) >> 16, value) && value == 2, "a shared data cluster's refcount");

    // Data and tables past the end of the file read as zeros (the file ends inside a cluster).
    std::vector<u8> past = with(b.image, b.l2_tables[0] + 15 * 8, (b.image.size() + (1 << 16)) | qcow2::oflag_copied, 8);
    opened_image p = open_memory(past, memory_options());
    std::vector<u8> expected = b.expected;
    std::fill(expected.begin() + 15 * 65536, expected.begin() + 16 * 65536, 0);
    check(p.img && reads_match(*p.img, expected, ~0u, "data past the file"), "data past the file reads zeros");

    synth_spec t = plain_spec();
    t.snapshot = false;
    t.trim_tail = true;
    t.clusters = {{0, SK_data, 1}, {9, SK_compressed, 7}};
    const synth_image bt = build_image(t);
    check(bt.image.size() % 65536 != 0, "trimmed image ends inside a cluster");
    opened_image ot = open_memory(bt.image, memory_options());
    check(ot.img && reads_match(*ot.img, bt.expected, ~0u, "trimmed"), "compressed data at the end of the file");
    check(ot.img && ot.img->check().clean(), "trimmed image checks clean");

    // A 2 TB disk opens in little memory and reads at its far end.
    synth_spec big;
    big.size = 2ull << 40;
    big.clusters = {{0, SK_data, 1}, {(1ull << 24) - 1, SK_data, 2}, {1ull << 23, SK_compressed, 3}};
    const synth_image bb = build_image(big);
    opened_image ob = open_memory(bb.image, memory_options());
    if (check(ob.img != nullptr, "2 TB opens (" + ob.error + ")")) {
        check(ob.img->memory_bytes() < (2u << 20), "2 TB opens in under 2 MB (" + std::to_string(ob.img->memory_bytes()) + ")");
        for (u64 index : {0ull, (1ull << 24) - 1, 1ull << 23, 12345ull}) {
            std::vector<u8> got(65536);
            std::vector<u8> want(65536, 0);
            if (index != 12345)
                for (u64 n = 0; n < want.size(); ++n)
                    want[n] = pattern(index == 0 ? 1 : index == (1ull << 23) ? 3 : 2, index * 65536 + n);
            check(ob.img->read(index * 65536, got) && got == want, "2 TB cluster " + std::to_string(index));
        }
        check(ob.img->check().clean(), "2 TB checks clean");
    }

    // The checker finds refcounts below and above the references, and wrong OFLAG_COPIED flags.
    const u64 data_cluster = b.hosts.at(15) >> 16;
    opened_image low = open_memory(with(b.image, b.refcount_block + data_cluster * 2, 1, 2), memory_options());
    if (low.img) {
        const qcow2::check_report r = low.img->check();
        // The cluster's refcount of 1 also contradicts its entry's clear OFLAG_COPIED.
        check(r.corruptions == 2 && r.leaks == 0, "a refcount below its references is a corruption");
    }
    opened_image high = open_memory(with(b.image, b.refcount_block + data_cluster * 2, 3, 2), memory_options());
    if (high.img) {
        const qcow2::check_report r = high.img->check();
        check(r.corruptions == 0 && r.leaks == 1, "a refcount above its references is a leak");
    }
    synth_spec single = plain_spec();
    single.snapshot = false;
    const synth_image bs = build_image(single);
    const u64 slot = bs.l2_tables[0];
    const u64 uncopied = get_be(&bs.image[slot], 8) & ~qcow2::oflag_copied;
    opened_image flag = open_memory(with(bs.image, slot, uncopied, 8), memory_options());
    if (flag.img) {
        const qcow2::check_report r = flag.img->check();
        check(r.corruptions == 1 && r.leaks == 0, "a missing OFLAG_COPIED is a corruption");
    }
    std::vector<u8> leaked = bs.image;
    leaked.resize(leaked.size() + 65536);
    const u64 spare = leaked.size() / 65536 - 1;
    put_be(&leaked[bs.refcount_block + spare * 2], 1, 2);
    opened_image lk = open_memory(leaked, memory_options());
    if (lk.img) {
        const qcow2::check_report r = lk.img->check();
        check(r.corruptions == 0 && r.leaks == 1, "an unreferenced cluster is a leak");
    }
}

void chains() {
    synth_spec base = plain_spec();
    base.snapshot = false;
    base.size = 768 << 10;
    base.clusters = {{0, SK_data, 21}, {1, SK_data, 22}, {2, SK_data, 23}, {11, SK_data, 24}};
    const synth_image bb = build_image(base);
    synth_spec top = plain_spec();
    top.snapshot = false;
    top.backing = "base.qcow2";
    top.clusters = {{1, SK_data, 31}, {2, SK_zero, 0}, {14, SK_data, 32}};
    const synth_image bt = build_image(top);
    std::vector<u8> expected(top.size, 0);
    for (u64 n = 0; n < base.size; ++n) expected[n] = bb.expected[n];
    for (u64 n = 65536; n < 2 * 65536; ++n) expected[n] = bt.expected[n];
    std::fill(expected.begin() + 2 * 65536, expected.begin() + 3 * 65536, 0);
    for (u64 n = 14 * 65536; n < 15 * 65536; ++n) expected[n] = bt.expected[n];
    memory_files files{{"base.qcow2", bb.image}};
    opened_image o = open_memory(bt.image, memory_options(&files));
    if (check(o.img != nullptr, "qcow2 backing opens (" + o.error + ")")) {
        check(o.img->backing_format() == "qcow2" && o.img->backing_image(), "the backing format is probed");
        reads_match(*o.img, expected, ~0u, "qcow2 backing");
        check(o.img->check().clean(), "qcow2 backing: the top checks clean");
    }
    files = {{"base.qcow2", bb.expected}};
    top.backing_format = "raw";
    const synth_image br = build_image(top);
    o = open_memory(br.image, memory_options(&files));
    if (check(o.img != nullptr, "raw backing opens (" + o.error + ")")) reads_match(*o.img, expected, ~0u, "raw backing");
    std::vector<u8> shorter(bb.expected.begin(), bb.expected.begin() + 100000);
    files = {{"base.qcow2", shorter}};
    std::vector<u8> cut = expected;
    for (u64 n = 100000; n < base.size; ++n) {
        if (n >= 3 * 65536 || n < 65536) cut[n] = 0;
    }
    o = open_memory(br.image, memory_options(&files));
    if (o.img) reads_match(*o.img, cut, ~0u, "a raw backing file shorter than the disk");
    top.backing_format = "vmdk";
    expect_refused(build_image(top).image, "backing file format vmdk", "a vmdk backing file", &files);
    top.backing_format.clear();
    top.backing = "missing.qcow2";
    expect_refused(build_image(top).image, "missing.qcow2", "a missing backing file", &files);
    top.backing = "self.qcow2";
    const synth_image self = build_image(top);
    files = {{"self.qcow2", self.image}};
    expect_refused(self.image, "loops", "a backing file naming itself", &files);

    synth_spec xt = top;
    xt.backing = "base.qcow2";
    xt.extended_l2 = true;
    xt.clusters = {{1, SK_data, 31, 0x0000'ffff, 0xff00'0000}};
    const synth_image bx = build_image(xt);
    files = {{"base.qcow2", bb.image}};
    std::vector<u8> mixed = bb.expected;
    mixed.resize(xt.size, 0);
    for (u64 n = 65536; n < 2 * 65536; ++n) {
        const u64 sub = (n - 65536) / 2048;
        if (sub < 16) mixed[n] = bx.expected[n];
        else if (sub >= 24) mixed[n] = 0;
    }
    o = open_memory(bx.image, memory_options(&files));
    if (check(o.img != nullptr, "extended L2 over a backing file opens (" + o.error + ")"))
        reads_match(*o.img, mixed, ~0u, "extended L2 over a backing file");

    synth_spec df = plain_spec();
    df.snapshot = false;
    df.data_file = "data.raw";
    df.clusters = {{0, SK_data, 1}, {2, SK_zero, 0}, {6, SK_data, 2}};
    const synth_image bd = build_image(df);
    files = {{"data.raw", bd.data_file}};
    o = open_memory(bd.image, memory_options(&files));
    if (check(o.img != nullptr, "data file opens (" + o.error + ")")) {
        reads_match(*o.img, bd.expected, ~0u, "data file");
        check(o.img->check().clean(), "data file checks clean");
    }
    files.clear();
    expect_refused(bd.image, "data file data.raw", "a missing data file", &files);
    files = {{"data.raw", bd.data_file}};
    const u64 slot = bd.l2_tables[0] + 6 * 8;
    opened_image wrong = open_memory(with(bd.image, slot, (5ull << 16) | qcow2::oflag_copied, 8), memory_options(&files));
    if (wrong.img) {
        std::vector<u8> all(wrong.img->size());
        check(!wrong.img->read(0, all) && wrong.img->error().find("not the guest offset") != std::string::npos,
              "a data file offset that is not the guest's");
    }
}

void inflater() {
    std::vector<u8> plain(70000);
    for (u64 n = 0; n < plain.size(); ++n) plain[n] = static_cast<u8>(n * 13);
    const std::vector<u8> packed = deflate_stored(plain);
    std::vector<u8> out(plain.size());
    check(qcow2_host::inflate(packed, out) && out == plain, "inflate: stored blocks");
    std::vector<u8> padded = packed;
    padded.resize(padded.size() + 300, 0xee);
    check(qcow2_host::inflate(padded, out) && out == plain, "inflate: data followed by sector padding");
    std::vector<u8> half(plain.size() / 2);
    check(qcow2_host::inflate(packed, half), "inflate: a full out ends it");
    std::vector<u8> more(plain.size() + 1);
    check(!qcow2_host::inflate(packed, more), "inflate: data too short for out");
    check(!qcow2_host::inflate(std::span(packed.data(), packed.size() / 2), out), "inflate: truncated data");
    std::vector<u8> junk(100, 0xff);
    check(!qcow2_host::inflate(junk, out), "inflate: not deflate");
}

} // namespace

int run_unit() {
    synthetic_matrix();
    header_refusals();
    read_errors();
    edge_cases();
    chains();
    inflater();
    std::printf("qcow2 unit checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks,
                totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
