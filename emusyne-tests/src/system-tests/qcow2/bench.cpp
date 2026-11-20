#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <random>

#include "qcow2_host.h"

#include "support.h"
#include "synth_image.h"
#include "tests.h"

namespace qcow2_test {

namespace {

constexpr u64 block = 4096;

struct TIMER {
    std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    [[nodiscard]] f64 seconds() const {
        return std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
    }
};

void report(const char *what, u64 operations, f64 seconds) {
    std::printf("  %-44s %8.0f ops/s %8.1f MB/s (%" PRIu64 " x 4 KiB in %.2f s)\n", what, operations / seconds,
                operations * block / seconds / 1e6, operations, seconds);
}

std::unique_ptr<qcow2::image> fresh(const std::string &path, u64 size) {
    synth_spec spec;
    spec.size = size;
    save_file(path, build_image(spec).image);
    std::string error;
    auto file = qcow2_host::open_file(path, true, error);
    auto img = std::make_unique<qcow2::image>();
    qcow2::open_options options = qcow2_host::options();
    options.writable = true;
    if (!file || !img->open(std::move(file), path, options, error)) {
        std::fprintf(stderr, "bench: %s\n", error.c_str());
        return nullptr;
    }
    return img;
}

} // namespace

// Rough write and read rates for 4 KiB requests on a 64 KiB-cluster image in a file (the host's file
// cache warm for the reads), flushes included in the write times.
int run_bench(const std::string &work) {
    std::error_code ignored;
    std::filesystem::create_directories(work, ignored);
    const std::string path = (std::filesystem::path(work) / "bench.qcow2").string();
    const u64 region = 256ull << 20;
    std::vector<u8> data(block);
    std::mt19937_64 random(1);
    for (u8 &b : data) b = static_cast<u8>(random());
    std::printf("qcow2 bench: 64 KiB clusters, 16-bit refcounts, %s\n", path.c_str());

    auto img = fresh(path, 1ull << 30);
    if (!img) return 1;
    TIMER sequential;
    for (u64 at = 0; at < region; at += block) {
        if (!img->write(at, data)) return 1;
    }
    if (!img->flush()) return 1;
    report("sequential writes, allocating", region / block, sequential.seconds());
    const u64 count = 16384;
    TIMER in_place;
    for (u64 n = 0; n < count; ++n) {
        if (!img->write((random() % (region / block)) * block, data)) return 1;
    }
    if (!img->flush()) return 1;
    report("random writes into allocated clusters", count, in_place.seconds());
    TIMER sequential_read;
    for (u64 at = 0; at < region; at += block) {
        if (!img->read(at, data)) return 1;
    }
    report("sequential reads", region / block, sequential_read.seconds());
    TIMER random_read;
    for (u64 n = 0; n < count; ++n) {
        if (!img->read((random() % (region / block)) * block, data)) return 1;
    }
    report("random reads", count, random_read.seconds());
    TIMER flushes;
    for (u64 n = 0; n < 200; ++n) {
        if (!img->write((random() % (region / block)) * block, data) || !img->flush()) return 1;
    }
    report("random writes, each flushed", 200, flushes.seconds());
    img.reset();

    img = fresh(path, 1ull << 30);
    if (!img) return 1;
    TIMER allocating;
    for (u64 n = 0; n < count; ++n) {
        if (!img->write((random() % ((1ull << 30) / block)) * block, data)) return 1;
    }
    if (!img->flush()) return 1;
    report("random writes over 1 GiB, allocating", count, allocating.seconds());
    TIMER snapshot;
    if (!img->create_snapshot({"bench"})) return 1;
    std::printf("  snapshot of %" PRIu64 " clusters in %.3f s\n", count, snapshot.seconds());
    TIMER cow;
    for (u64 n = 0; n < count; ++n) {
        if (!img->write((random() % ((1ull << 30) / block)) * block, data)) return 1;
    }
    if (!img->flush()) return 1;
    report("random writes after the snapshot (copy on write)", count, cow.seconds());
    img.reset();
    std::filesystem::remove(path, ignored);
    return 0;
}

} // namespace qcow2_test
