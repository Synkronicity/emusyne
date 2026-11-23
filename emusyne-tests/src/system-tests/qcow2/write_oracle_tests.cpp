#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <thread>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "qcow2_host.h"

#include "disk_model.h"
#include "support.h"
#include "tests.h"

namespace qcow2_test {

namespace {

std::string number(u64 value) {
    return std::to_string(value);
}

std::vector<u8> pattern_bytes(u64 seed, u64 offset, u64 length) {
    std::vector<u8> out(length);
    for (u64 n = 0; n < length; ++n) out[n] = static_cast<u8>((seed * 0x51 + (offset + n) * 0x2b + ((offset + n) >> 9)) >> 2);
    return out;
}

qcow2::open_options writable_options() {
    qcow2::open_options options = host_options();
    options.writable = true;
    return options;
}

std::unique_ptr<qcow2::image> open_writable(const std::string &path, std::string &error) {
    auto file = qcow2_host::open_file(path, true, error);
    if (!file) return nullptr;
    auto img = std::make_unique<qcow2::image>();
    if (!img->open(std::move(file), path, writable_options(), error)) return nullptr;
    return img;
}

// An image qemu made, taken over by the writer: what it holds (the model) as qemu reads it first.
struct TAKEOVER {
    std::string name;
    std::string create; // qemu-img create options
    u64 size{};
    std::vector<std::string> fill; // qemu-io commands
    bool qemu_snapshot{};
    bool our_snapshots{true};
    bool abort{}; // the fill ends with qemu-io's abort: a dirty image
    bool bitmap{};
    std::string backing; // a qcow2 file made first under this name
    bool leaks_allowed{};
};

bool convert(const qemu_tools &q, const std::string &image, const std::string &snapshot, disk_model &out) {
    std::vector<u8> raw;
    if (!q.convert_raw(image, snapshot, raw)) return false;
    out = disk_model{};
    out.size = raw.size();
    out.write(0, raw);
    return true;
}

void compare_with_qemu(const qemu_tools &q, const std::string &path, const image_model &model, const std::string &label,
                       bool leaks_allowed) {
    u64 corruptions = 0;
    u64 leaks = 0;
    u64 errors = 0;
    if (check(q.check(path, corruptions, leaks, errors), label + ": qemu-img check runs")) {
        check(!corruptions && !errors && (leaks_allowed || !leaks),
              label + ": qemu-img check finds " + number(corruptions) + " corruptions, " + number(leaks) + " leaks");
    }
    const std::string raw = q.path("model.raw");
    save_file(raw, model.live.bytes(0, model.live.size));
    check(q.img("compare -f qcow2 -F raw " + quote(path) + " " + quote(raw)), label + ": qemu-img compare with the model");
    q.remove("model.raw");
    for (const auto &[name, disk] : model.snapshots) {
        disk_model got;
        check(convert(q, path, name, got) && got.bytes(0, got.size) == disk.bytes(0, disk.size),
              label + ": qemu's export of snapshot " + name);
    }
    const std::string listing = q.path("list.txt");
    const int listed = std::system(("qemu-img snapshot -l " + quote(path) + " >" + quote(listing) + " 2>&1").c_str());
    check(listed == 0, label + ": qemu-img snapshot -l");
    const std::vector<u8> bytes = load_file(listing);
    const std::string text(bytes.begin(), bytes.end());
    for (const auto &[name, disk] : model.snapshots) {
        check(text.find(" " + name + " ") != std::string::npos, label + ": qemu-img snapshot -l lists " + name);
    }
    q.remove("list.txt");
}

void takeover(const qemu_tools &q, const TAKEOVER &t, u64 seed, u32 steps) {
    const std::string path = q.path(t.name);
    q.remove(t.name);
    if (!t.backing.empty()) {
        q.remove(t.backing);
        check(q.img("create -f qcow2 " + quote(q.path(t.backing)) + " " + number(t.size)) &&
                  q.io(q.path(t.backing), {"write -P 0x5a 0 " + number(t.size / 2)}, "-f qcow2"),
              t.name + ": backing file");
    }
    if (!check(q.img("create -f qcow2 " + t.create + " " + quote(path) + " " + number(t.size)), t.name + ": create")) return;
    std::vector<std::string> fill = t.fill;
    if (t.abort) fill.push_back("abort");
    if (!q.io(path, fill, "-f qcow2") && !t.abort) {
        check(false, t.name + ": qemu-io fill");
        return;
    }
    if (t.qemu_snapshot && !check(q.img("snapshot -c qemu-made " + quote(path)), t.name + ": qemu snapshot")) return;
    if (t.bitmap && !check(q.img("bitmap --add " + quote(path) + " dirty0"), t.name + ": bitmap")) return;
    image_model model;
    if (!check(convert(q, path, "", model.live), t.name + ": qemu reads it")) return;
    if (t.qemu_snapshot) convert(q, path, "qemu-made", model.snapshots["qemu-made"]);

    std::string error;
    auto img = open_writable(path, error);
    if (!check(img != nullptr, t.name + ": opens writable (" + error + ")")) return;
    // While it is open here, qemu may not open it, even to read.
    check(!q.io(path, {"read 0 512"}, "-r -f qcow2"), t.name + ": qemu-io cannot open it while it is written here");
    std::mt19937_64 random(seed);
    const u64 cluster = img->layout().cluster_size;
    u32 made = 0;
    for (u32 n = 0; n < steps; ++n) {
        const u32 pick = static_cast<u32>(random() % 12);
        if (pick < 8 || !t.our_snapshots) {
            const u64 bytes = 1 + random() % std::min<u64>(t.size, random() % 2 ? 3 * cluster : 9000);
            const u64 at = random() % (t.size - bytes + 1);
            const std::vector<u8> data = pattern_bytes(random(), at, bytes);
            if (!check(img->write(at, data), t.name + ": write (" + img->error() + ")")) return;
            model.live.write(at, data);
        } else if (pick < 10) {
            const std::string name = "ours-" + number(made++);
            if (!check(img->create_snapshot({name, 1'763'000'000, 0, 0}), t.name + ": snapshot (" + img->error() + ")")) return;
            model.snapshots[name] = model.live;
        } else if (pick == 10 && !img->snapshots().empty()) {
            const u32 index = static_cast<u32>(random() % img->snapshots().size());
            const std::string name = img->snapshots()[index].name;
            if (!check(img->goto_snapshot(index), t.name + ": goto " + name + " (" + img->error() + ")")) return;
            model.live = model.snapshots[name];
        } else if (!img->snapshots().empty()) {
            const u32 index = static_cast<u32>(random() % img->snapshots().size());
            model.snapshots.erase(img->snapshots()[index].name);
            if (!check(img->delete_snapshot(index), t.name + ": delete (" + img->error() + ")")) return;
        }
        if (random() % 5 == 0) check(img->flush(), t.name + ": flush");
    }
    check(img->close(), t.name + ": closes");
    img.reset();
    compare_with_qemu(q, path, model, t.name + " after our writes", t.leaks_allowed);

    // qemu writes on over ours, and we read what it wrote; then we write over that again.
    std::vector<std::string> more;
    for (u32 n = 0; n < 6; ++n) {
        const u64 bytes = 512 * (1 + random() % 100);
        const u64 at = (random() % (t.size - bytes)) / 512 * 512;
        const u8 value = static_cast<u8>(0x10 + n);
        char text[64];
        std::snprintf(text, sizeof text, "write -P 0x%02x %" PRIu64 " %" PRIu64, value, at, bytes);
        more.push_back(text);
        model.live.fill(at, bytes, value);
    }
    check(q.io(path, more, "-f qcow2"), t.name + ": qemu-io writes on our image");
    compare_with_qemu(q, path, model, t.name + " after qemu's writes", t.leaks_allowed);
    img = open_writable(path, error);
    if (check(img != nullptr, t.name + ": opens writable again (" + error + ")")) {
        std::vector<u8> live(model.live.size);
        check(img->read(0, live) && live == model.live.bytes(0, model.live.size), t.name + ": we read qemu's writes");
        const std::vector<u8> data = pattern_bytes(seed, 4096, 70000);
        check(img->write(4096, data) && img->close(), t.name + ": writes after qemu's");
        model.live.write(4096, data);
        img.reset();
        compare_with_qemu(q, path, model, t.name + " after ours again", t.leaks_allowed);
    }
    q.remove(t.name);
    if (!t.backing.empty()) q.remove(t.backing);
}

std::vector<TAKEOVER> takeovers() {
    const std::vector<std::string> fill = {"write -P 0x11 0 300000", "write -P 0x22 1048576 70000",
                                           "write -z 400000 140000", "write -c -P 0x33 2097152 65536"};
    std::vector<TAKEOVER> out;
    out.push_back({"w-v3.qcow2", "-o lazy_refcounts=on", 4 << 20, fill, true});
    out.push_back({"w-v2-4k.qcow2", "-o compat=0.10,cluster_size=4096", 4 << 20, fill, true});
    out.push_back({"w-512-r64.qcow2", "-o cluster_size=512,refcount_bits=64", 3 << 20, {"write -P 0x44 0 60000"}, true});
    TAKEOVER one_bit{"w-r1.qcow2", "-o cluster_size=4096,refcount_bits=1", 2 << 20, {"write -P 0x55 0 200000"}};
    one_bit.our_snapshots = false;
    out.push_back(one_bit);
    TAKEOVER x{"w-xl2.qcow2", "-o extended_l2=on -b w-xl2-base.qcow2 -F qcow2", 4 << 20,
               {"write -P 0x66 4096 2048", "write -z 65536 4096"}, true};
    x.backing = "w-xl2-base.qcow2";
    out.push_back(x);
    out.push_back({"w-2m.qcow2", "-o cluster_size=2097152", 12 << 20, {"write -P 0x77 0 3000000"}, true});
    TAKEOVER dirty{"w-dirty.qcow2", "-o lazy_refcounts=on", 4 << 20, {"write -P 0x88 0 500000", "write -P 0x89 2000000 9000"}};
    dirty.abort = true;
    out.push_back(dirty);
    TAKEOVER bitmaps{"w-bitmap.qcow2", "", 4 << 20, {"write -P 0x99 0 100000"}};
    bitmaps.bitmap = true;
    bitmaps.leaks_allowed = true;
    out.push_back(bitmaps);
    return out;
}

void data_files(const qemu_tools &q) {
    for (const char *raw : {"off", "on"}) {
        const std::string name = std::string("w-df-") + raw + ".qcow2";
        const std::string data = q.path(std::string("w-df-") + raw + ".raw");
        q.remove(name);
        const std::string path = q.path(name);
        check(q.img("create -f qcow2 -o " + quote("data_file=" + data + ",data_file_raw=" + raw) + " " + quote(path) +
                    " 3145728") &&
                  q.io(path, {"write -P 0x21 0 100000"}, "-f qcow2"),
              name + ": create");
        image_model model;
        convert(q, path, "", model.live);
        std::string error;
        auto img = open_writable(path, error);
        if (!check(img != nullptr, name + ": opens writable (" + error + ")")) continue;
        std::mt19937_64 random(raw[1]);
        for (u32 n = 0; n < 30; ++n) {
            const u64 bytes = 1 + random() % 100000;
            const u64 at = random() % (model.live.size - bytes);
            const std::vector<u8> bytes_in = pattern_bytes(n, at, bytes);
            check(img->write(at, bytes_in), name + ": write");
            model.live.write(at, bytes_in);
        }
        check(img->close(), name + ": closes");
        img.reset();
        compare_with_qemu(q, path, model, name, false);
        q.remove(name);
        std::error_code ignored;
        std::filesystem::remove(data, ignored);
    }
}

// A qemu-io run holding the image: our opens are refused while it lasts (probed only once it has
// started: an open here takes the locks first, and would keep qemu-io from starting).
void locking(const qemu_tools &q) {
    const std::string path = q.path("w-lock.qcow2");
    q.remove("w-lock.qcow2");
    if (!check(q.img("create -f qcow2 " + quote(path) + " 1M"), "lock: create")) return;
    const auto start = std::chrono::steady_clock::now();
    check(std::system(("qemu-io -f qcow2 -c 'sleep 3000' " + quote(path) + " >/dev/null 2>&1 &").c_str()) == 0,
          "lock: qemu-io holds the image");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    const std::string in_use = "in use by another program";
    std::string error;
    auto refused = open_writable(path, error);
    check(!refused && error.find(in_use) != std::string::npos,
          "lock: our writable open is refused while qemu-io has the image (" + error + ")");
    refused.reset();
    opened_image ro = open_path(path, host_options());
    check(!ro.img && ro.error.find(in_use) != std::string::npos,
          "lock: our read-only open is refused while qemu-io writes it (" + ro.error + ")");
    ro.img.reset();
    std::string shared_error;
    check(qcow2_host::open_file(path, false, shared_error, true) != nullptr, "lock: force_share reads it anyway");
    std::unique_ptr<qcow2::image> img;
    while (!img && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(10000)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        img = open_writable(path, error);
    }
    check(img != nullptr, "lock: our writable open succeeds once qemu-io is done (" + error + ")");
    check(!q.io(path, {"read 0 512"}, "-f qcow2"), "lock: qemu-io is refused while we write it");
    check(!q.io(path, {"read 0 512"}, "-r -f qcow2"), "lock: qemu-io -r is refused while we write it");
    std::vector<u8> log = load_file(q.log);
    const std::string text(log.begin(), log.end());
    check(text.find("Failed to get") != std::string::npos, "lock: qemu names the lock it could not get");
    opened_image reader = open_path(path, host_options());
    check(!reader.img, "lock: a second open here is refused while one writes");
    img.reset();
    opened_image after = open_path(path, host_options());
    check(after.img != nullptr, "lock: readers coexist once the writer closes");
    opened_image second = open_path(path, host_options());
    check(second.img != nullptr && q.io(path, {"read 0 512"}, "-r -f qcow2"), "lock: readers here and in qemu coexist");
    check(!q.io(path, {"write 0 512"}, "-f qcow2"), "lock: qemu-io cannot write while we read");
    q.remove("w-lock.qcow2");
}

// qemu reverts to our disk-only snapshot offline, and refuses to load it as a VM snapshot.
void disk_only(const qemu_tools &q) {
    const std::string path = q.path("w-snap.qcow2");
    q.remove("w-snap.qcow2");
    check(q.img("create -f qcow2 " + quote(path) + " 2M"), "disk-only: create");
    std::string error;
    auto img = open_writable(path, error);
    if (!check(img != nullptr, "disk-only: opens (" + error + ")")) return;
    const std::vector<u8> before = pattern_bytes(1, 0, 100000);
    const std::vector<u8> after = pattern_bytes(2, 0, 100000);
    check(img->write(0, before) && img->create_snapshot({"ours", 1'763'000'000, 0, 0}) && img->write(0, after) &&
              img->close(),
          "disk-only: snapshot between writes");
    img.reset();
    check(q.img("snapshot -a ours " + quote(path)), "disk-only: qemu-img snapshot -a applies ours");
    disk_model live;
    check(convert(q, path, "", live) && live.bytes(0, before.size()) == before, "disk-only: qemu reverted to it");
    const char *system_qemu = "/opt/homebrew/bin/qemu-system-i386";
    if (std::system((std::string("test -x ") + system_qemu).c_str()) != 0) {
        std::printf("qcow2 write oracle: no qemu-system-i386; the VM-snapshot refusal is not checked\n");
    } else {
        // Exits at once: the machine has no devices and loadvm stops at the snapshot's missing VM state.
        const std::string out = q.path("loadvm.txt");
        const int status = std::system(("perl -e 'alarm 20; exec @ARGV' " + std::string(system_qemu) +
                                        " -machine none -nodefaults -display none -S -drive " +
                                        quote("file=" + path + ",if=none,format=qcow2,id=d0") + " -loadvm ours >" +
                                        quote(out) + " 2>&1")
                                           .c_str());
        check(status != 0, "disk-only: qemu-system exits with an error");
        const std::vector<u8> bytes = load_file(out);
        const std::string text(bytes.begin(), bytes.end());
        check(text.find("disk-only snapshot") != std::string::npos, "disk-only: qemu refuses -loadvm of it (" + text + ")");
        q.remove("loadvm.txt");
    }
    q.remove("w-snap.qcow2");
}

// The clusters a deleted snapshot frees give their space back to the host's filesystem.
void punching(const qemu_tools &q) {
#if !defined(_WIN32)
    const std::string path = q.path("w-punch.qcow2");
    q.remove("w-punch.qcow2");
    if (!check(q.img("create -f qcow2 " + quote(path) + " 64M"), "punch: create")) return;
    std::string error;
    auto img = open_writable(path, error);
    if (!check(img != nullptr, "punch: opens (" + error + ")")) return;
    const u64 bytes = 16u << 20;
    check(img->write(0, pattern_bytes(1, 0, bytes)) && img->create_snapshot({"old"}) &&
              img->write(0, pattern_bytes(2, 0, bytes)) && img->flush(),
          "punch: a snapshot's clusters copied on write");
    struct stat before{};
    struct stat after{};
    check(::stat(path.c_str(), &before) == 0, "punch: stat");
    check(img->delete_snapshot(0) && img->close(), "punch: the snapshot deleted");
    img.reset();
    check(::stat(path.c_str(), &after) == 0, "punch: stat again");
    const u64 freed = (static_cast<u64>(before.st_blocks) - static_cast<u64>(after.st_blocks)) * 512;
    check(before.st_blocks > after.st_blocks && freed >= bytes * 3 / 4,
          "punch: the file gives back the snapshot's 16 MiB (" + number(freed) + " bytes)");
    u64 corruptions = 0;
    u64 leaks = 0;
    u64 errors = 0;
    check(q.check(path, corruptions, leaks, errors) && !corruptions && !leaks && !errors, "punch: qemu-img check");
    q.remove("w-punch.qcow2");
#endif
}

// Discarded clusters as qemu reads the image after: zeros, the snapshot sharing some of them unchanged, the
// file shorter by those freed at its end, and qemu-img check clean.
void discarding(const qemu_tools &q) {
#if !defined(_WIN32)
    const std::string path = q.path("w-discard.qcow2");
    q.remove("w-discard.qcow2");
    if (!check(q.img("create -f qcow2 " + quote(path) + " 64M"), "discard: create")) return;
    std::string error;
    auto img = open_writable(path, error);
    if (!check(img != nullptr, "discard: opens (" + error + ")")) return;
    const u64 mb = 1 << 20, cluster = 65536;
    image_model model;
    model.live.size = 64 * mb;
    const std::vector<u8> first = pattern_bytes(1, 0, 16 * mb);
    model.live.write(0, first);
    check(img->write(0, first) && img->create_snapshot({"keep"}), "discard: written, then a snapshot");
    model.snapshots["keep"] = model.live;
    const std::vector<u8> later = pattern_bytes(2, 32 * mb, 8 * mb);
    model.live.write(32 * mb, later);
    check(img->write(32 * mb, later) && img->flush(), "discard: more written after it");
    struct stat before{};
    struct stat after{};
    check(::stat(path.c_str(), &before) == 0, "discard: stat");
    // 8 MiB the snapshot shares (a byte past a cluster's start: that cluster stays), and all of the later writes.
    check(img->discard(4 * mb + 100, 8 * mb) && img->discard(32 * mb, 8 * mb) && img->close(), "discard: discarded");
    img.reset();
    model.live.fill(4 * mb + cluster, 8 * mb - cluster, 0);
    model.live.fill(32 * mb, 8 * mb, 0);
    check(::stat(path.c_str(), &after) == 0, "discard: stat again");
    check(static_cast<u64>(before.st_size) >= static_cast<u64>(after.st_size) + 8 * mb,
          "discard: the file ends 8 MiB sooner (" + number(static_cast<u64>(before.st_size)) + " -> " +
              number(static_cast<u64>(after.st_size)) + ")");
    compare_with_qemu(q, path, model, "discard", false);
    q.remove("w-discard.qcow2");
#endif
}

// qemu-img info's JSON for an image, without what differs between two files of the same image (their
// names and the space the filesystem gave them).
std::string info_text(const qemu_tools &q, const std::string &path) {
    const std::string out = q.path("info.json");
    if (std::system(("qemu-img info --output=json " + quote(path) + " >" + quote(out) + " 2>>" + quote(q.log)).c_str()) != 0)
        return {};
    const std::vector<u8> bytes = load_file(out);
    q.remove("info.json");
    std::string text, line;
    for (const u8 c : bytes) {
        line += static_cast<char>(c);
        if (c != '\n') continue;
        if (line.find("\"filename\"") == std::string::npos && line.find("\"actual-size\"") == std::string::npos)
            text += line;
        line.clear();
    }
    return text;
}

// New images made here (qcow2::create) are the ones qemu-img create -f qcow2 makes, byte for byte;
// qemu checks them clean; and a disk written here reads the same to qemu.
void creating(const qemu_tools &q) {
    const u64 sizes[] = {512, 1 << 20, 1000000000, 8ull << 30, 300ull << 30, 5ull << 40, 33ull << 40};
    for (const u64 size : sizes) {
        const std::string label = "create " + number(size) + ": ";
        const std::string ours = q.path("c-ours.qcow2");
        const std::string theirs = q.path("c-qemu.qcow2");
        q.remove("c-ours.qcow2");
        q.remove("c-qemu.qcow2");
        std::string error;
        bool made = save_file(ours, {});
        if (made) {
            auto file = qcow2_host::open_file(ours, true, error);
            made = file && qcow2::create(*file, size, error);
        }
        if (!check(made, label + "made (" + error + ")")) continue;
        if (!check(q.img("create -q -f qcow2 " + quote(theirs) + " " + number(size)), label + "qemu-img create"))
            continue;
        check(load_file(ours) == load_file(theirs), label + "the same bytes as qemu-img create's");
        u64 corruptions = 1, leaks = 1, errors = 1;
        check(q.check(ours, corruptions, leaks, errors) && !corruptions && !leaks && !errors,
              label + "qemu-img check finds nothing");
        const std::string info = info_text(q, ours);
        check(!info.empty() && info == info_text(q, theirs), label + "qemu-img info as for qemu's own");
        if (size != (8ull << 30)) continue;

        // xemu's disk size: a pattern written here at the disk's start, across L2 tables' reach and
        // at its end; qemu-img compare finds the same disk as a raw file holding the same pattern.
        auto img = open_writable(ours, error);
        if (!check(img != nullptr, label + "opens writable (" + error + ")")) continue;
        const std::pair<u64, u64> pieces[] = {{0, 300000}, {(1ull << 29) - 4096, 8192}, {3ull << 30, 65536 * 3 + 7},
                                              {size - 512, 512}};
        bool written = true;
        const std::string raw = q.path("c-model.raw");
        {
            std::ofstream model(raw, std::ios::binary | std::ios::trunc);
            for (const auto &[offset, bytes] : pieces) {
                const std::vector<u8> data = pattern_bytes(9, offset, bytes);
                written &= img->write(offset, data);
                model.seekp(static_cast<std::streamoff>(offset));
                model.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            }
            written &= bool(model);
        }
        check(written && img->close(), label + "a pattern written and the image closed");
        img.reset();
        opened_image back = open_path(ours, host_options());
        bool same = back.img != nullptr;
        for (const auto &[offset, bytes] : pieces) {
            std::vector<u8> got(bytes);
            same = same && back.img->read(offset, got) && got == pattern_bytes(9, offset, bytes);
        }
        check(same, label + "the pattern reads back here");
        back.img.reset();
        corruptions = leaks = errors = 1;
        check(q.check(ours, corruptions, leaks, errors) && !corruptions && !leaks && !errors,
              label + "qemu-img check finds nothing after the writes");
        check(q.img("compare -q -f qcow2 -F raw " + quote(ours) + " " + quote(raw)),
              label + "qemu-img compare with the raw pattern");
        q.remove("c-model.raw");
    }
    q.remove("c-ours.qcow2");
    q.remove("c-qemu.qcow2");
}

} // namespace

int run_write_oracle(const std::string &work, bool long_run) {
    qemu_tools q(work);
    if (!q.available) {
        std::printf("qcow2 write oracle: qemu-img and qemu-io are not on PATH; skipped\n");
        return skip_status;
    }
    const std::vector<TAKEOVER> all = takeovers();
    for (u64 seed = 1; seed <= (long_run ? 12u : 1u); ++seed) {
        for (const TAKEOVER &t : all) takeover(q, t, seed, long_run ? 80 : 25);
    }
    creating(q);
    data_files(q);
    locking(q);
    disk_only(q);
    punching(q);
    discarding(q);
    std::printf("qcow2 write oracle checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks, totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
