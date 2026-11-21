#include <cinttypes>
#include <cstdio>
#include <random>
#include <set>

#include "disk_model.h"
#include "support.h"
#include "synth_image.h"
#include "tests.h"

namespace qcow2_test {

namespace {

std::string number(u64 value) {
    return std::to_string(value);
}

std::string hex8(u8 value) {
    char text[8];
    std::snprintf(text, sizeof text, "0x%02x", value);
    return text;
}

// An image qemu-io writes, and what it should hold: writes and snapshots go to both.
struct SCENARIO {
    SCENARIO(const qemu_tools &tools, std::string file, u64 cluster_bytes)
        : q(tools), image(std::move(file)), cluster(cluster_bytes) {}
    const qemu_tools &q;
    std::string image;
    u64 cluster{};
    bool v2{};
    bool backed{};
    u32 refcount_bits{16};
    bool leaky{};
    bool failed{};
    image_model model;
    std::vector<std::string> pending;
    std::set<u64> touched; // clusters an operation may have given a host offset

    void touch(u64 offset, u64 bytes) {
        for (u64 c = offset / cluster; bytes && c <= (offset + bytes - 1) / cluster; ++c) touched.insert(c);
    }

    void write(u64 offset, u64 bytes, u8 value) {
        pending.push_back("write -P " + hex8(value) + " " + number(offset) + " " + number(bytes));
        model.live.fill(offset, bytes, value);
        touch(offset, bytes);
    }

    void zero(u64 offset, u64 bytes, bool unmap = false) {
        pending.push_back(std::string("write -z ") + (unmap ? "-u " : "") + number(offset) + " " + number(bytes));
        model.live.fill(offset, bytes, 0);
        touch(offset, bytes);
    }

    // A compressed write, which qcow2 takes only into a cluster with no host offset; a plain write of
    // the cluster where one may have it. Each ends its qemu-io run: in one run, freeing a compressed
    // cluster's host cluster and reusing it for a table makes qemu 11.1.2's next compressed write
    // overlap the table (it refuses the write and marks the image corrupt).
    void compressed(u64 offset, u8 value) {
        const u64 bytes = std::min(cluster, model.live.size - offset);
        if (touched.count(offset / cluster)) return write(offset, bytes, value);
        pending.push_back("write -c -P " + hex8(value) + " " + number(offset) + " " + number(bytes));
        model.live.fill(offset, bytes, value);
        touch(offset, bytes);
        flush();
    }

    void discard(u64 offset, u64 bytes) {
        pending.push_back("discard " + number(offset) + " " + number(bytes));
        touch(offset, bytes);
        if (v2 && backed) return;
        const u64 first = (offset + cluster - 1) / cluster * cluster;
        const u64 end = std::min(model.live.size, (offset + bytes) / cluster * cluster);
        if (end > first) model.live.fill(first, end - first, 0);
    }

    bool flush() {
        if (pending.empty() || failed) return !failed;
        failed = !q.io(image, pending, "-f qcow2");
        pending.clear();
        return check(!failed, image + ": qemu-io");
    }

    // A snapshot; with refcounts under 16 bits qemu refuses one that would overflow a refcount (every
    // snapshot adds a reference to each cluster, and compressed clusters share host clusters), and
    // qemu 11.1.2 leaks the cluster it had taken for the snapshot's L1 table.
    void snapshot(const std::string &name) {
        flush();
        if (failed) return;
        if (q.img("snapshot -c " + quote(name) + " " + quote(image))) {
            model.snapshot(name);
            return;
        }
        failed = !check(refcount_bits < 16, image + ": snapshot " + name);
        leaky = true;
    }

    void drop_snapshot(const std::string &name) {
        if (!model.snapshots.count(name)) return;
        flush();
        failed = failed || !check(q.img("snapshot -d " + quote(name) + " " + quote(image)), image + ": delete " + name);
        model.snapshots.erase(name);
    }
};

// The image against qemu: its live disk and every snapshot's against qemu-img convert's and the
// model's, the checker's counts against qemu-img check's, and the reads again through a one-slice
// cache.
void verify(const qemu_tools &q, const std::string &image, const image_model *model, const std::string &label,
            bool clean = true) {
    opened_image o = open_path(image, host_options());
    if (!check(o.img != nullptr, label + ": opens (" + o.error + ")")) return;
    qcow2::image &img = *o.img;
    std::vector<u8> raw;
    if (check(q.convert_raw(image, "", raw), label + ": qemu-img convert")) {
        check(raw.size() == img.size(), label + ": size " + number(img.size()) + " is qemu's " + number(raw.size()));
        if (raw.size() == img.size()) reads_match(img, raw, ~0u, label);
        if (model) check(model->live.bytes(0, model->live.size) == raw, label + ": qemu's disk is the model's");
        opened_image tiny = open_path(image, host_options(1));
        if (tiny.img && raw.size() == img.size()) reads_match(*tiny.img, raw, ~0u, label + " (one-slice cache)");
    }
    check(!model || img.snapshots().size() == model->snapshots.size(), label + ": snapshot count");
    for (u32 n = 0; n < img.snapshots().size(); ++n) {
        const qcow2::snapshot &s = img.snapshots()[n];
        if (!check(q.convert_raw(image, s.name, raw), label + ": convert snapshot " + s.name)) continue;
        const std::string what = label + " snapshot " + s.name;
        check(raw.size() == s.disk_size, what + ": size");
        if (raw.size() == s.disk_size) reads_match(img, raw, n, what);
        if (model && model->snapshots.count(s.name))
            check(model->snapshots.at(s.name).bytes(0, raw.size()) == raw, what + ": qemu's disk is the model's");
    }
    u64 corruptions = 0;
    u64 leaks = 0;
    u64 errors = 0;
    if (check(q.check(image, corruptions, leaks, errors), label + ": qemu-img check")) {
        const qcow2::check_report report = img.check();
        check(report.corruptions == corruptions && report.leaks == leaks && report.check_errors == errors,
              label + ": check finds qemu-img check's " + number(corruptions) + " corruptions, " + number(leaks) +
                  " leaks (found " + number(report.corruptions) + ", " + number(report.leaks) + ", errors " +
                  number(report.check_errors) + (report.messages.empty() ? "" : ": " + report.messages[0]) + ")");
        if (clean) check(!corruptions && !leaks, label + ": qemu-img check is clean");
    }
}

std::string create(const qemu_tools &q, const std::string &name, const std::string &options, u64 size) {
    const std::string path = q.path(name);
    q.remove(name);
    check(q.img("create -f qcow2 -o " + quote(options) + " " + quote(path) + " " + number(size)), name + ": create");
    return path;
}

// The writes every matrix image gets: across clusters, at odd offsets, zeroed, compressed, discarded,
// and copied on write under two snapshots.
void matrix_image(const qemu_tools &q, const std::string &compat, u32 cluster_bits, u32 refcount_bits, bool long_run) {
    const u64 cluster = 1ull << cluster_bits;
    const u64 size = cluster_bits >= 21 ? 16ull << 20 : long_run ? 24ull << 20 : 4ull << 20;
    const std::string name = "m-" + compat + "-" + number(cluster) + "-" + number(refcount_bits) + ".qcow2";
    const std::string options =
        "compat=" + compat + ",cluster_size=" + number(cluster) + ",refcount_bits=" + number(refcount_bits);
    SCENARIO s(q, create(q, name, options, size), cluster);
    s.v2 = compat == "0.10";
    s.refcount_bits = refcount_bits;
    s.model.live.size = size;
    s.write(0, cluster * 3 / 2 + 100, 0x11);
    s.write(size / 2 - 777, 5000, 0x22);
    s.write(size - 4096, 4096, 0x33);
    s.zero(cluster + 512, cluster);
    s.compressed(4 * cluster, 0x44);
    const bool snapshots = refcount_bits > 1;
    if (snapshots) s.snapshot("s1");
    s.write(100, 1000, 0x55);
    s.compressed(4 * cluster, 0x66);
    s.compressed(6 * cluster, 0x67);
    s.discard(size / 2 - cluster * 2, cluster * 3);
    if (snapshots) s.snapshot("s2");
    s.write(size - cluster - 300, 600, 0x77);
    s.zero(0, cluster, true);
    if (long_run) {
        for (u32 n = 0; n < 24; ++n)
            s.write((n * 7919 * 512 + n * 13) % (size - 70000), 1 + (n * 4099) % 65000, static_cast<u8>(0x80 + n));
        if (snapshots) s.snapshot("s3");
        for (u32 n = 0; n < 8; ++n) s.compressed((n * 5 % (size / cluster)) * cluster, static_cast<u8>(0xa0 + n));
        if (snapshots) s.drop_snapshot("s2");
    }
    s.flush();
    if (!s.failed) verify(q, s.image, &s.model, name, !s.leaky);
    q.remove(name);
}

void extended_l2(const qemu_tools &q, u32 cluster_bits) {
    const u64 cluster = 1ull << cluster_bits;
    const u64 sub = cluster / 32;
    const u64 size = cluster_bits >= 21 ? 16ull << 20 : 4ull << 20;
    const std::string tag = number(cluster);
    const std::string base_name = "x-base-" + tag + ".qcow2";
    SCENARIO base(q, create(q, base_name, "cluster_size=" + tag, size), cluster);
    base.model.live.size = size;
    base.write(0, 3 * cluster, 0x31);
    base.flush();
    const std::string top_name = "x-top-" + tag + ".qcow2";
    const std::string top = q.path(top_name);
    check(q.img("create -f qcow2 -b " + quote(base.image) + " -F qcow2 -o " +
                quote("extended_l2=on,cluster_size=" + tag) + " " + quote(top) + " " + number(size)),
          top_name + ": create");
    SCENARIO s(q, top, cluster);
    s.backed = true;
    s.model.live = base.model.live;
    s.write(sub, sub, 0x41);
    s.write(5 * sub + 100, 77, 0x42);
    s.zero(9 * sub, 2 * sub);
    s.write(cluster + 31 * sub, sub + 512, 0x43);
    s.compressed(2 * cluster, 0x44);
    s.snapshot("before");
    s.write(sub + 3, 10, 0x45);
    s.zero(cluster, sub, true);
    s.write(5 * cluster + 7 * sub, 3 * sub, 0x46);
    s.flush();
    if (!s.failed) verify(q, s.image, &s.model, top_name);
    q.remove(top_name);
    q.remove(base_name);
}

void compressed_convert(const qemu_tools &q, const std::string &options, const std::string &tag) {
    const u64 size = 3ull << 20;
    SCENARIO src(q, create(q, "c-src.qcow2", "cluster_size=65536", size), 65536);
    src.model.live.size = size;
    src.write(0, 300000, 0x51);
    src.write(1 << 20, 3000, 0x52);
    src.write(size - 70000, 70000, 0x53);
    src.flush();
    const std::string name = "c-" + tag + ".qcow2";
    const std::string out = q.path(name);
    q.remove(name);
    check(q.img("convert -c -O qcow2 -o " + quote(options) + " " + quote(src.image) + " " + quote(out)),
          name + ": convert -c");
    verify(q, out, &src.model, name);
    q.remove(name);
    q.remove("c-src.qcow2");
}

void chains(const qemu_tools &q) {
    const u64 cluster = 65536;
    SCENARIO base(q, create(q, "b-base.qcow2", "cluster_size=65536", 2 << 20), cluster);
    base.model.live.size = 2 << 20;
    base.write(0, 1 << 20, 0x61);
    base.write((2 << 20) - 5000, 5000, 0x62);
    base.flush();
    const std::string mid = q.path("b-mid.qcow2");
    check(q.img("create -f qcow2 -b b-base.qcow2 -F qcow2 " + quote(mid) + " " + number(3 << 20)), "mid: create");
    SCENARIO m(q, mid, cluster);
    m.backed = true;
    m.model.live = base.model.live;
    m.model.live.size = 3 << 20;
    m.write(100000, 200000, 0x63);
    m.zero(400000, 100000);
    m.flush();
    const std::string top = q.path("b-top.qcow2");
    check(q.img("create -f qcow2 -b b-mid.qcow2 -F qcow2 " + quote(top) + " " + number(4 << 20)), "top: create");
    SCENARIO t(q, top, cluster);
    t.backed = true;
    t.model.live = m.model.live;
    t.model.live.size = 4 << 20;
    t.write(50000, 20000, 0x64);
    t.discard(0, 2 * cluster);
    t.write((3 << 20) + 1000, 5000, 0x65);
    t.compressed(5 * cluster, 0x66);
    t.flush();
    verify(q, top, &t.model, "qcow2 over qcow2 over qcow2");

    const std::string raw = q.path("b-base.raw");
    std::vector<u8> bytes(1536 * 1024 + 300);
    for (u64 n = 0; n < bytes.size(); ++n) bytes[n] = static_cast<u8>(n * 5 + (n >> 9));
    save_file(raw, bytes);
    const std::string over_raw = q.path("b-raw-top.qcow2");
    check(q.img("create -f qcow2 -b b-base.raw -F raw -o compat=0.10 " + quote(over_raw) + " " + number(2 << 20)),
          "over raw: create");
    SCENARIO r(q, over_raw, cluster);
    r.v2 = true;
    r.backed = true;
    r.model.live.size = 2 << 20;
    r.model.live.write(0, bytes);
    r.write(70000, 10000, 0x67);
    r.write((1536 << 10) - 100, 1000, 0x68);
    r.flush();
    verify(q, over_raw, &r.model, "qcow2 v2 over raw");
    for (const char *f : {"b-base.qcow2", "b-mid.qcow2", "b-top.qcow2", "b-base.raw", "b-raw-top.qcow2"}) q.remove(f);
}

void data_files(const qemu_tools &q) {
    for (const char *raw_bit : {"off", "on"}) {
        const std::string tag = raw_bit;
        const std::string name = "d-" + tag + ".qcow2";
        const std::string data = "d-" + tag + ".raw";
        q.remove(data);
        SCENARIO s(q, create(q, name, "data_file=" + q.path(data) + ",data_file_raw=" + tag, 3 << 20), 65536);
        s.model.live.size = 3 << 20;
        s.write(0, 100000, 0x71);
        s.write(2 << 20, 65536 * 2, 0x72);
        s.zero(70000, 5000);
        s.flush();
        // qemu opens a relative data file name from its current directory (a relative backing file
        // name from the image's), so these images name theirs absolutely.
        if (!s.failed) verify(q, s.image, &s.model, name);
        q.remove(name);
        q.remove(data);
    }
}

void dirty(const qemu_tools &q) {
    SCENARIO s(q, create(q, "l-lazy.qcow2", "lazy_refcounts=on", 4 << 20), 65536);
    s.model.live.size = 4 << 20;
    s.write(0, 200000, 0x81);
    s.flush();
    s.snapshot("clean");
    s.write(65536, 100, 0x82);
    s.write(3 << 20, 70000, 0x83);
    s.pending.push_back("abort");
    q.io(s.image, s.pending, "-f qcow2");
    s.pending.clear();
    opened_image o = open_path(s.image, host_options());
    check(o.img && o.img->dirty(), "lazy refcounts: abort leaves the image dirty");
    u64 corruptions = 0;
    u64 leaks = 0;
    u64 errors = 0;
    check(q.check(s.image, corruptions, leaks, errors) && corruptions,
          "lazy refcounts: qemu-img check finds the stale refcounts");
    verify(q, s.image, &s.model, "dirty image", false);
    q.remove("l-lazy.qcow2");
}

void snapshots(const qemu_tools &q) {
    SCENARIO s(q, create(q, "s-many.qcow2", "cluster_size=4096", 2 << 20), 4096);
    s.model.live.size = 2 << 20;
    for (u32 n = 0; n < 6; ++n) {
        s.write(n * 50000, 30000, static_cast<u8>(0x90 + n));
        s.compressed(n * 4096 * 7, static_cast<u8>(0xa0 + n));
        s.snapshot("snap-" + number(n));
    }
    s.drop_snapshot("snap-2");
    s.zero(0, 100000, true);
    s.drop_snapshot("snap-0");
    s.write(10, 5, 0xb0);
    s.snapshot("snap-2");
    s.flush();
    verify(q, s.image, &s.model, "snapshots");
    q.remove("s-many.qcow2");
}

void large(const qemu_tools &q) {
    const u64 size = 2ull << 40;
    SCENARIO s(q, create(q, "t-2tb.qcow2", "cluster_size=65536", size), 65536);
    s.model.live.size = size;
    const u64 spots[] = {0, (1ull << 40) - 4096, size - 65536, 123456789ull * 512};
    u8 value = 0xc0;
    for (u64 at : spots) s.write(at, 65536 - (at == spots[3] ? 1000 : 0), value++);
    s.zero(spots[1], 512);
    s.snapshot("far");
    s.write(size - 512, 512, 0xcf);
    s.flush();
    opened_image o = open_path(s.image, host_options());
    if (!check(o.img != nullptr, "2 TB: opens (" + o.error + ")")) return;
    qcow2::image &img = *o.img;
    check(img.memory_bytes() < (4u << 20), "2 TB: under 4 MB to open (" + number(img.memory_bytes()) + ")");
    std::vector<std::string> verify_reads;
    for (u64 at : spots) {
        for (u64 where : {at, at + 65536, at > 65536 ? at - 65536 : 0}) {
            if (where + 65536 > size) continue;
            std::vector<u8> got(65536);
            check(img.read(where, got) && got == s.model.live.bytes(where, 65536), "2 TB: live at " + number(where));
            check(img.read_snapshot(0, where, got) && got == s.model.snapshots["far"].bytes(where, 65536),
                  "2 TB: snapshot at " + number(where));
            const std::vector<u8> live = s.model.live.bytes(where, 65536);
            for (u64 piece = 0; piece < live.size(); piece += 512) {
                bool uniform = true;
                for (u64 n = piece; n < piece + 512; ++n) uniform = uniform && live[n] == live[piece];
                if (uniform) verify_reads.push_back("read -P " + hex8(live[piece]) + " " + number(where + piece) + " 512");
            }
        }
    }
    check(q.io(s.image, verify_reads, "-r -f qcow2"), "2 TB: qemu-io reads the model's bytes too");
    u64 corruptions = 0;
    u64 leaks = 0;
    u64 errors = 0;
    if (q.check(s.image, corruptions, leaks, errors)) {
        const qcow2::check_report r = img.check();
        check(r.corruptions == corruptions && r.leaks == leaks && !corruptions, "2 TB: check agrees with qemu-img");
    }
    q.remove("t-2tb.qcow2");
}

void bitmaps(const qemu_tools &q) {
    SCENARIO s(q, create(q, "p-bitmaps.qcow2", "cluster_size=65536", 4 << 20), 65536);
    s.model.live.size = 4 << 20;
    s.write(0, 70000, 0xd1);
    s.flush();
    check(q.img("bitmap --add " + quote(s.image) + " b0") && q.img("bitmap --add -g 4096 " + quote(s.image) + " b1"),
          "bitmaps: add");
    s.write(1 << 20, 300000, 0xd2);
    s.flush();
    opened_image o = open_path(s.image, host_options());
    check(o.img && o.img->bitmaps() && o.img->bitmaps()->nb_bitmaps == 2, "bitmaps: the extension is read");
    verify(q, s.image, &s.model, "bitmaps");
    q.remove("p-bitmaps.qcow2");
}

// Images this test writes itself, read by qemu: the builder makes what qemu reads, and qemu finds
// them consistent.
void synthetic_through_qemu(const qemu_tools &q) {
    for (u32 bits : {9u, 16u}) {
        for (bool extended : {false, true}) {
            if (extended && bits < 14) continue;
            synth_spec spec;
            spec.cluster_bits = bits;
            spec.extended_l2 = extended;
            spec.snapshot = true;
            spec.size = bits == 9 ? 100 << 10 : 2 << 20;
            spec.clusters = {{0, SK_data, 1}, {2, SK_zero, 0}, {3, SK_compressed, 5}, {6, SK_compressed, 7},
                             {spec.size / (1ull << bits) - 1, SK_data, 9}};
            if (extended) spec.clusters.push_back({8, SK_data, 3, 0x00ff'0f0f, 0xf000'0000});
            const synth_image b = build_image(spec);
            const std::string name = "y-" + number(bits) + (extended ? "x" : "") + ".qcow2";
            save_file(q.path(name), b.image);
            image_model model;
            model.live.size = spec.size;
            model.live.write(0, b.expected);
            model.snapshot("snap");
            verify(q, q.path(name), &model, "synthetic " + name);
            q.remove(name);
        }
    }
}

// Random sequences of writes, zero writes, discards, compressed writes and snapshot changes, each
// image read against qemu's.
void random_images(const qemu_tools &q, u32 count) {
    for (u32 seed = 0; seed < count; ++seed) {
        std::mt19937_64 random(seed * 7919 + 1);
        const u32 bits_choice[] = {9, 12, 14, 16, 16, 21};
        const u32 bits = bits_choice[random() % 6];
        const bool v2 = random() % 4 == 0;
        const bool extended = !v2 && bits >= 14 && random() % 3 == 0;
        const u32 refbits_choice[] = {1, 2, 8, 16, 32, 64};
        const u32 refbits = v2 ? 16 : refbits_choice[random() % 6];
        const bool lazy = !v2 && random() % 4 == 0;
        const u64 cluster = 1ull << bits;
        const u64 size = bits >= 21 ? 12ull << 20 : (1 + random() % 6) << 20;
        std::string options = std::string("compat=") + (v2 ? "0.10" : "1.1") + ",cluster_size=" + number(cluster) +
                              ",refcount_bits=" + number(refbits);
        if (extended) options += ",extended_l2=on";
        if (lazy) options += ",lazy_refcounts=on";
        const std::string name = "r-" + number(seed) + ".qcow2";
        SCENARIO s(q, create(q, name, options, size), cluster);
        s.v2 = v2;
        s.refcount_bits = refbits;
        s.model.live.size = size;
        u32 snapshot_number = 0;
        const u32 steps = 10 + static_cast<u32>(random() % 30);
        for (u32 n = 0; n < steps && !s.failed; ++n) {
            const u64 at = random() % size;
            const u64 bytes = std::min<u64>(size - at, 1 + random() % (3 * cluster + 5000));
            switch (random() % 10) {
                case 0:
                    s.zero(at, bytes, random() % 2);
                    break;
                case 1:
                    if (!extended) s.discard(at, bytes);
                    break;
                case 2:
                    s.compressed(at / cluster * cluster, static_cast<u8>(random()));
                    break;
                case 3:
                    if (refbits > 1) s.snapshot("r" + number(snapshot_number++));
                    break;
                case 4:
                    if (!s.model.snapshots.empty() && random() % 2) s.drop_snapshot(s.model.snapshots.begin()->first);
                    break;
                default:
                    s.write(at, bytes, static_cast<u8>(random() | 1));
                    break;
            }
        }
        s.flush();
        if (!s.failed) verify(q, s.image, &s.model, name + " (" + options + ")", !s.leaky);
        q.remove(name);
    }
}

} // namespace

int run_oracle(const std::string &work, bool long_run) {
    qemu_tools q(work);
    if (!q.available) {
        std::printf("qcow2 oracle: qemu-img and qemu-io are not on PATH; skipped\n");
        return skip_status;
    }
    for (u32 bits : {9u, 12u, 16u, 21u}) {
        matrix_image(q, "0.10", bits, 16, long_run);
        for (u32 refbits : {1u, 16u, 64u}) matrix_image(q, "1.1", bits, refbits, long_run);
    }
    if (long_run) {
        for (u32 bits : {10u, 13u, 14u, 15u, 17u, 18u, 19u, 20u})
            for (u32 refbits : {2u, 4u, 8u, 32u}) matrix_image(q, "1.1", bits, refbits, true);
    }
    for (u32 bits : {14u, 16u, 21u}) extended_l2(q, bits);
    compressed_convert(q, "compat=1.1", "v3");
    compressed_convert(q, "compat=0.10,cluster_size=4096", "v2-4k");
    compressed_convert(q, "cluster_size=512,refcount_bits=1", "512-r1");
    chains(q);
    data_files(q);
    dirty(q);
    snapshots(q);
    large(q);
    bitmaps(q);
    synthetic_through_qemu(q);
    random_images(q, long_run ? 300 : 6);
    std::printf("qcow2 oracle checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks,
                totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
