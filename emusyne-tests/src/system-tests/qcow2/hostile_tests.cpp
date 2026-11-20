#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <random>

#include "helpers/qcow2/qcow2_format.h"

#include "disk_model.h"
#include "support.h"
#include "synth_image.h"
#include "tests.h"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define QCOW2_TEST_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define QCOW2_TEST_ASAN 1
#endif

namespace {
std::atomic<u64> largest_allocation{0};
}

// The largest single allocation, to show a hostile image never makes the library allocate without
// bound. Address-sanitizer builds keep their own allocator (and its max_allocation_size_mb).
#if !defined(QCOW2_TEST_ASAN)
void *operator new(std::size_t bytes) {
    u64 seen = largest_allocation.load(std::memory_order_relaxed);
    while (bytes > seen && !largest_allocation.compare_exchange_weak(seen, bytes, std::memory_order_relaxed)) {}
    if (void *p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept {
    std::free(p);
}

void operator delete(void *p, std::size_t) noexcept {
    std::free(p);
}
#endif

namespace qcow2_test {

namespace {

constexpr u64 allocation_limit = 48ull << 20;

struct SEED {
    std::string name;
    std::vector<u8> bytes;
    memory_files files;
    u64 cluster{};
};

std::vector<SEED> synthetic_seeds() {
    std::vector<SEED> seeds;
    const auto add = [&](const std::string &name, const synth_spec &spec, memory_files files = {}) {
        const synth_image b = build_image(spec);
        if (!spec.data_file.empty()) files[spec.data_file] = b.data_file;
        seeds.push_back(SEED{name, b.image, std::move(files), 1ull << spec.cluster_bits});
    };
    synth_spec plain;
    plain.snapshot = true;
    plain.clusters = {{0, SK_data, 1}, {2, SK_zero, 0}, {3, SK_compressed, 9}, {9, SK_data, 2}, {15, SK_compressed, 4}};
    add("synthetic v3 64k", plain);
    synth_spec v2 = plain;
    v2.version = 2;
    v2.cluster_bits = 9;
    v2.size = 200 << 10;
    v2.clusters = {{0, SK_data, 1}, {3, SK_compressed, 9}, {70, SK_data, 2}, {300, SK_data, 3}};
    add("synthetic v2 512", v2);
    synth_spec x = plain;
    x.cluster_bits = 14;
    x.extended_l2 = true;
    x.size = 1 << 20;
    x.backing = "base.img";
    x.clusters = {{0, SK_data, 1, 0x00ff'00ff, 0xff00'0000}, {1, SK_compressed, 3}, {5, SK_zero, 0}, {9, SK_data, 2}};
    std::vector<u8> base(900 << 10);
    for (u64 n = 0; n < base.size(); ++n) base[n] = static_cast<u8>(n * 3 + 1);
    add("synthetic extended L2 over raw", x, memory_files{{"base.img", base}});
    synth_spec r1 = plain;
    r1.refcount_order = 0;
    r1.cluster_bits = 12;
    r1.snapshot = false;
    add("synthetic 1-bit refcounts", r1);
    synth_spec d = plain;
    d.snapshot = false;
    d.data_file = "data.raw";
    d.clusters = {{0, SK_data, 1}, {4, SK_data, 2}, {6, SK_zero, 0}};
    add("synthetic data file", d);
    synth_spec big;
    big.size = 2ull << 40;
    big.clusters = {{0, SK_data, 1}, {(1ull << 24) - 1, SK_compressed, 2}};
    add("synthetic 2 TB", big);
    return seeds;
}

void qemu_seeds(const qemu_tools &q, std::vector<SEED> &seeds) {
    const auto make = [&](const std::string &name, const std::string &options, u64 size,
                          const std::vector<std::string> &io, bool snapshot) {
        const std::string path = q.path(name);
        q.remove(name);
        if (!q.img("create -f qcow2 -o " + quote(options) + " " + quote(path) + " " + std::to_string(size))) return;
        const bool aborts = !io.empty() && io.back() == "abort";
        if (!q.io(path, io, "-f qcow2") && !aborts) return;
        if (snapshot && !q.img("snapshot -c snap " + quote(path))) return;
        if (snapshot) q.io(path, {"write -P 0x99 0 3000"}, "-f qcow2");
        const std::vector<u8> bytes = load_file(path);
        if (bytes.size() < 512) return;
        seeds.push_back(SEED{"qemu " + name, bytes, {}, 1ull << qcow2::get_be(bytes.data() + 20, 4)});
        q.remove(name);
    };
    const std::vector<std::string> io = {"write -P 0x11 0 100000", "write -c -P 0x22 196608 65536",
                                         "write -z 300000 70000", "write -P 0x33 500000 4096"};
    make("h-v3.qcow2", "cluster_size=65536", 1 << 20, io, true);
    make("h-v2-4k.qcow2", "compat=0.10,cluster_size=4096", 1 << 20,
         {"write -P 0x11 0 10000", "write -c -P 0x22 65536 4096", "write -P 0x33 500000 4096"}, true);
    make("h-xl2.qcow2", "extended_l2=on,cluster_size=16384", 1 << 20,
         {"write -P 0x11 512 1024", "write -c -P 0x22 65536 16384", "write -z 100000 2048"}, true);
    make("h-512-r64.qcow2", "cluster_size=512,refcount_bits=64", 1 << 20, io, false);
    make("h-lazy.qcow2", "lazy_refcounts=on,cluster_size=4096", 1 << 20,
         {"write -P 0x44 0 20000", "write -P 0x45 600000 9000", "abort"}, false);
}

u64 interesting(std::mt19937_64 &random, u64 file_bytes, u64 cluster) {
    const u64 values[] = {0, 1, 2, 7, 8, 0x7f, 0x80, 0xff, 0x100, 0x1ff, 0x200, 0xffff, 0x1'0000, 0x7fff'ffff,
                          0x8000'0000, 0xffff'ffff, 1ull << 32, (1ull << 56) - 1, 1ull << 56, 1ull << 62,
                          1ull << 63, ~0ull, file_bytes, file_bytes - 8, file_bytes + cluster, file_bytes - cluster,
                          cluster, cluster - 1, cluster + 1, cluster * 2};
    if (random() % 4 == 0) return random();
    return values[random() % (sizeof values / sizeof values[0])];
}

void mutate(std::vector<u8> &bytes, std::mt19937_64 &random, u64 cluster) {
    const u64 size = bytes.size();
    if (size < 128) return;
    switch (random() % 9) {
        case 0:
            for (u64 n = 1 + random() % 4; n--;) bytes[random() % size] ^= static_cast<u8>(1u << (random() % 8));
            break;
        case 1:
            bytes[random() % std::min<u64>(size, 512)] ^= static_cast<u8>(1u << (random() % 8));
            break;
        case 2: {
            const u64 at = (random() % 26) * 4;
            qcow2::put_be(&bytes[at], interesting(random, size, cluster), 4);
            break;
        }
        case 3: {
            const u64 fields[] = {8, 24, 40, 48, 64, 72, 80, 88};
            qcow2::put_be(&bytes[fields[random() % 8]], interesting(random, size, cluster), 8);
            break;
        }
        case 4: {
            const u64 at = (random() % (size / 8)) * 8;
            const u64 flags[] = {0, qcow2::oflag_copied, qcow2::oflag_compressed, qcow2::oflag_zero, 1ull << 61};
            const u64 value = random() % 3 ? interesting(random, size, cluster) : qcow2::get_be(&bytes[at], 8);
            qcow2::put_be(&bytes[at], value | flags[random() % 5], 8);
            break;
        }
        case 5: {
            const u64 cut = random() % 2 ? random() % size : (size / cluster - random() % 2) * cluster + random() % 1024;
            bytes.resize(std::min(size, cut));
            break;
        }
        case 6: {
            const u64 at = random() % size;
            for (u64 n = 0; n < 1 + random() % 64 && at + n < size; ++n) bytes[at + n] = static_cast<u8>(random());
            break;
        }
        case 7:
            for (u64 n = 1 + random() % 4096; n--;) bytes.push_back(static_cast<u8>(random()));
            break;
        default: {
            const u64 at = (random() % (std::min<u64>(size, cluster) / 4)) * 4;
            qcow2::put_be(&bytes[at], interesting(random, size, cluster), 4);
            break;
        }
    }
}

// Reads parts of a disk (snapshot ~0u: the live one); every failure says why.
bool exercise(qcow2::image &img, u32 snapshot, std::mt19937_64 &random, std::vector<u8> *whole) {
    const bool live = snapshot == ~0u;
    const u64 size = live ? img.size() : img.snapshots()[snapshot].disk_size;
    bool clean = true;
    std::vector<u8> piece(1 << 20);
    const auto read = [&](u64 offset, u64 bytes) {
        const std::span<u8> out(piece.data(), bytes);
        const bool ok = live ? img.read(offset, out) : img.read_snapshot(snapshot, offset, out);
        if (!ok) clean = false;
        return ok || check(!img.error().empty(), "a failed read says why");
    };
    if (whole && size <= (16u << 20)) {
        whole->assign(size, 0);
        for (u64 at = 0; at < size; at += piece.size()) {
            const u64 n = std::min<u64>(piece.size(), size - at);
            read(at, n);
            std::copy(piece.begin(), piece.begin() + static_cast<std::ptrdiff_t>(n),
                      whole->begin() + static_cast<std::ptrdiff_t>(at));
        }
        return clean;
    }
    for (u64 at = 0; at < std::min<u64>(size, 4u << 20); at += piece.size()) read(at, std::min<u64>(piece.size(), size - at));
    if (size > 65536) read(size - 65536, 65536);
    for (u32 n = 0; n < 8 && size; ++n) {
        const u64 at = random() % size;
        read(at, std::min<u64>(size - at, 1 + random() % 65536));
    }
    return clean;
}

// The writer on a mutated image: writes, a flush and a snapshot change succeed or fail with a
// message, and never read past the file.
void write_to(const SEED &seed, const std::vector<u8> &bytes, std::mt19937_64 &random) {
    std::shared_ptr<fault_state> state;
    auto file = make_fault_file(bytes, &state);
    qcow2::open_options options = memory_options(&seed.files);
    options.writable = true;
    qcow2::image img;
    std::string error;
    if (!img.open(std::move(file), "mutated.qcow2", options, error)) {
        check(!error.empty(), seed.name + ": a writable refusal says why");
        return;
    }
    // Within the disk's first 16 MiB: a data file grows to the offsets written (sparse on a disk,
    // whole in this test's memory file).
    std::vector<u8> data(1 + random() % 100000, 0x6b);
    const u64 span = std::min<u64>(img.size(), 16u << 20);
    for (u32 n = 0; n < 4 && span; ++n) {
        const u64 at = random() % span;
        const u64 length = std::min<u64>(data.size(), span - at);
        if (!img.write(at, std::span(data.data(), length))) check(!img.error().empty(), seed.name + ": a failed write says why");
    }
    switch (random() % 4) {
        case 0:
            if (!img.create_snapshot({"h"})) check(!img.error().empty(), seed.name + ": a refused snapshot says why");
            break;
        case 1:
            if (!img.snapshots().empty() && !img.delete_snapshot(0)) check(!img.error().empty(), "delete says why");
            break;
        case 2:
            if (!img.snapshots().empty() && !img.goto_snapshot(0)) check(!img.error().empty(), "goto says why");
            break;
        default:
            break;
    }
    if (!img.flush()) check(!img.error().empty(), seed.name + ": a failed flush says why");
    check(state->out_of_bounds_reads == 0, seed.name + ": the writer reads nothing past the file");
}

struct STATS {
    u64 refused{};
    u64 opened{};
    u64 read_clean{};
    u64 checked{};
    u64 compared{};
    u64 qemu_refused{};
    u64 differed{};
};

void one(const SEED &seed, std::vector<u8> bytes, std::mt19937_64 &random, const qemu_tools *q, STATS &stats) {
    opened_image o = open_memory(bytes, memory_options(&seed.files));
    if (!o.img) {
        ++stats.refused;
        check(!o.error.empty(), seed.name + ": a refusal says why");
        check(o.state->out_of_bounds_reads == 0, seed.name + ": no reads past the file (refused)");
        return;
    }
    ++stats.opened;
    qcow2::image &img = *o.img;
    std::vector<u8> whole;
    const bool clean = exercise(img, ~0u, random, q ? &whole : nullptr);
    if (clean) ++stats.read_clean;
    for (u32 n = 0; n < std::min<u64>(img.snapshots().size(), 3); ++n) exercise(img, n, random, nullptr);
    u64 value = 0;
    for (u32 n = 0; n < 4; ++n) {
        if (!img.refcount(random() % (bytes.size() / seed.cluster + 4), value))
            check(!img.error().empty(), "refcount error says why");
    }
    if (bytes.size() <= (2u << 20) && random() % 4 == 0) {
        ++stats.checked;
        const qcow2::check_report report = img.check();
        check(report.messages.size() <= qcow2::check_report::max_messages, seed.name + ": check stays bounded");
    }
    check(o.state->out_of_bounds_reads == 0, seed.name + ": no reads past the file");
    if (random() % 3 == 0) write_to(seed, bytes, random);
    if (!q || !clean || whole.empty() || !seed.files.empty()) return;
    const std::string path = q->path("mutated.qcow2");
    save_file(path, bytes);
    std::vector<u8> raw;
    if (!q->convert_raw(path, "", raw)) {
        // Images this library reads and qemu refuses, kept for a look.
        if (stats.qemu_refused++ < 16)
            save_file(q->path("qemu-refused-" + std::to_string(stats.qemu_refused) + ".qcow2"), bytes);
        return;
    }
    ++stats.compared;
    if (raw != whole) {
        ++stats.differed;
        static u32 kept = 0;
        const std::string keep = q->path("differs-" + std::to_string(kept++) + ".qcow2");
        save_file(keep, bytes);
        check(false, seed.name + ": a mutated image reads as qemu reads it (kept as " + keep + ")");
    }
}

// Mutations a reader must take without a refusal: a data byte changes the disk there and nowhere
// else, and a byte in the unused tail of the header cluster changes nothing.
void exact_mutations(std::mt19937_64 &random) {
    synth_spec plain;
    plain.snapshot = true;
    plain.clusters = {{0, SK_data, 1}, {9, SK_data, 2}};
    const synth_image b = build_image(plain);
    for (u32 n = 0; n < 16; ++n) {
        std::vector<u8> bytes = b.image;
        const u64 guest = (random() % 2 ? 9 : 0) * 65536 + random() % 65536;
        const u64 host = b.hosts.at(guest / 65536) + guest % 65536;
        bytes[host] ^= 0x5a;
        std::vector<u8> expected = b.expected;
        expected[guest] ^= 0x5a;
        opened_image o = open_memory(bytes, memory_options());
        if (!check(o.img != nullptr, "exact: a data byte keeps the image open")) return;
        check(reads_match(*o.img, expected, ~0u, "exact data byte"), "exact: the live disk changes at that byte");
        check(reads_match(*o.img, expected, 0, "exact data byte"), "exact: so does the snapshot sharing it");
        bytes = b.image;
        bytes[4096 + random() % 60000] ^= 0xff;
        o = open_memory(bytes, memory_options());
        check(o.img && reads_match(*o.img, b.expected, ~0u, "exact header tail"), "exact: an unused header byte");
    }
}

} // namespace

int run_hostile(const std::string &work, bool long_run) {
    std::vector<SEED> seeds = synthetic_seeds();
    qemu_tools q(work);
    if (q.available) {
        const u64 synthetic = seeds.size();
        qemu_seeds(q, seeds);
        check(seeds.size() == synthetic + 5, "every qemu seed is made");
    }
    else std::printf("qcow2 hostile: qemu-img is not on PATH; synthetic seeds only, no qemu comparison\n");
    const char *count = std::getenv("QCOW2_HOSTILE_ITERATIONS");
    const u64 iterations = count ? std::strtoull(count, nullptr, 10) : long_run ? 200'000 : 20'000;
    const u64 compare_every = long_run ? 8 : 0;
    std::mt19937_64 random(20261118);
    STATS stats;
    const auto start = std::chrono::steady_clock::now();
    exact_mutations(random);
    for (u64 n = 0; n < iterations; ++n) {
        const SEED &seed = seeds[n % seeds.size()];
        std::vector<u8> bytes = seed.bytes;
        for (u64 m = 1 + random() % 3; m--;) mutate(bytes, random, seed.cluster);
        const bool compare = q.available && compare_every && n % compare_every == 0;
        one(seed, std::move(bytes), random, compare ? &q : nullptr, stats);
    }
    const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
#if !defined(QCOW2_TEST_ASAN)
    check(largest_allocation.load() <= allocation_limit,
          "no allocation over 48 MB (largest " + std::to_string(largest_allocation.load()) + ")");
#endif
    std::printf("qcow2 hostile: %" PRIu64 " images, %" PRIu64 " refused, %" PRIu64 " opened (%" PRIu64
                " read cleanly), %" PRIu64 " checked, %" PRIu64 " compared with qemu (%" PRIu64 " qemu refused, %" PRIu64
                " differed), largest allocation %" PRIu64 ", %.1f s\n",
                iterations, stats.refused,
                stats.opened, stats.read_clean,
                stats.checked, stats.compared,
                stats.qemu_refused, stats.differed,
                largest_allocation.load(), seconds);
    std::printf("qcow2 hostile checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks,
                totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
