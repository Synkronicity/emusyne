#include <atomic>
#include <chrono>
#include <cstdlib>
#include <new>

#include "support.h"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FATX_TEST_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define FATX_TEST_ASAN 1
#endif

namespace {
std::atomic<u64> largest_allocation{0};
}

// The largest single allocation, to show a hostile volume never makes the library allocate without
// bound. Address-sanitizer builds keep their own allocator (and its max_allocation_size_mb).
#if !defined(FATX_TEST_ASAN)
void *operator new(std::size_t bytes) {
    u64 seen = largest_allocation.load(std::memory_order_relaxed);
    while (bytes > seen && !largest_allocation.compare_exchange_weak(seen, bytes, std::memory_order_relaxed)) {}
    if (void *p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }

void operator delete(void *p, std::size_t) noexcept { std::free(p); }
#endif

namespace fatx_test {

namespace {

constexpr u64 allocation_limit = u64(48) << 20;

struct SEED {
    std::string name;
    std::vector<u8> bytes;
    u32 sector_bytes{};
    std::vector<std::pair<u64, u64>> hot; // ranges worth mutating: superblock, FAT, directories
};

SEED make_seed(const std::string &name, u64 size, u32 sector_bytes, u32 spc) {
    memory_volume m(size, sector_bytes, spc);
    fatx::volume &v = m.v;
    const fatx::times t{fatx::encode_time({2026, 11, 18, 12, 0, 0}), fatx::encode_time({2026, 11, 18, 12, 0, 2}),
                        fatx::encode_time({2026, 11, 18, 12, 0, 4})};
    rng r(size);
    check(v.make_directories("UDATA/4d530004/ABCDEF012345", t) && v.make_directories("TDATA/4d530004", t) &&
              v.make_directories("UDATA/57520002/0123456789AB", t),
          name + ": seed directories");
    for (u32 n = 0; n < 40; ++n) {
        std::vector<u8> bytes(r.below(v.cluster_bytes() * 3));
        for (u8 &b : bytes) b = static_cast<u8>(r.next());
        const char *dirs[]{"UDATA/4d530004", "UDATA/4d530004/ABCDEF012345", "TDATA/4d530004",
                           "UDATA/57520002/0123456789AB", ""};
        std::string dir = dirs[n % 5];
        check(v.write_file(dir + (dir.empty() ? "" : "/") + "file" + std::to_string(n), bytes, t),
              name + ": seed file " + v.error());
    }
    check(v.remove("UDATA/4d530004/file5") && v.remove("file9"), name + ": seed deletions");
    SEED seed;
    seed.name = name;
    seed.bytes = m.bytes;
    seed.sector_bytes = sector_bytes;
    const u64 cluster = v.cluster_bytes();
    const u64 fat_end = fatx::superblock_bytes + (v.wide() ? 4 : 2) * (size / cluster);
    seed.hot.push_back({0, 20});
    seed.hot.push_back({fatx::superblock_bytes, std::min<u64>(fat_end, size) - fatx::superblock_bytes});
    // The first clusters hold the directories and the first files.
    const u64 data = (fat_end + 4095) / 4096 * 4096;
    seed.hot.push_back({data, std::min<u64>(cluster * 24, size - data)});
    return seed;
}

// Mutates bytes, noting each byte's old value so a case that only reads can put them back.
void mutate(rng &r, SEED &seed, std::vector<u8> &bytes, std::vector<std::pair<u64, u8>> &undo) {
    const u32 count = 1 + r.below(8);
    for (u32 n = 0; n < count; ++n) {
        u64 at;
        if (r.below(8) == 0)
            at = r.next() % bytes.size();
        else {
            const auto &[start, length] = seed.hot[r.below(static_cast<u32>(seed.hot.size()))];
            at = start + r.next() % std::max<u64>(length, 1);
        }
        static constexpr u8 values[]{0x00, 0xFF, 0xE5, 0x01, 0x02, 0x10, 0x2A, 0x2B, 0x80, 0xF7, 0xF8};
        const u32 pick = r.below(3);
        u8 value = pick == 0 ? static_cast<u8>(r.next()) : values[r.below(std::size(values))];
        if (pick == 2 && at + 4 <= bytes.size()) {
            // A whole little-endian word: a cluster number, a size.
            const u32 word = r.below(2) ? r.below(4096) : static_cast<u32>(r.next());
            for (u32 b = 0; b < 4; ++b) {
                undo.emplace_back(at + b, bytes[at + b]);
                bytes[at + b] = static_cast<u8>(word >> (b * 8));
            }
            continue;
        }
        undo.emplace_back(at, bytes[at]);
        bytes[at] = value;
    }
}

// Lists, stats and reads everything reachable, within a budget of calls; what fails is skipped.
void walk(fatx::volume &v, const std::string &dir, u32 depth, u32 &budget) {
    if (depth > 70 || !budget) return;
    --budget;
    std::vector<fatx::entry> entries;
    if (!v.list(dir, entries)) return;
    for (const fatx::entry &e : entries) {
        if (!budget) return;
        --budget;
        const std::string path = dir.empty() ? e.name : dir + "/" + e.name;
        fatx::entry again;
        if (!fatx::valid_name(e.name) || !v.stat(path, again)) continue;
        // A mutated directory can hold a name twice: a path names the first, which stat found.
        if (again.directory())
            walk(v, path, depth + 1, budget);
        else {
            std::vector<u8> bytes;
            if (v.read(path, bytes)) check(bytes.size() == again.size, "a read's length is the file's size");
        }
    }
}

bool one_case(SEED &seed, rng &r, u64 index, bool writes) {
    // A case that writes works on a copy; one that reads mutates the seed and puts it back.
    std::vector<u8> copy;
    if (writes) copy = seed.bytes;
    std::vector<u8> &bytes = writes ? copy : seed.bytes;
    std::vector<std::pair<u64, u8>> undo;
    mutate(r, seed, bytes, undo);
    fatx::memory_io io(bytes, !writes);
    fatx::volume v;
    const auto start = std::chrono::steady_clock::now();
    if (v.open(io, 0, bytes.size(), seed.sector_bytes)) {
        u32 budget = 4000;
        walk(v, "", 0, budget);
        static_cast<void>(v.check());
        static_cast<void>(v.free_clusters());
        if (writes) {
            const fatx::times t{1, 2, 3};
            const std::vector<u8> small(1500, 0x5A);
            static_cast<void>(v.write_file("UDATA/4d530004/new", small, t));
            static_cast<void>(v.make_directory("UDATA/new dir", t));
            static_cast<void>(v.truncate("UDATA/4d530004/file0", 4000, 5));
            static_cast<void>(v.remove("UDATA/4d530004/file10"));
            static_cast<void>(v.remove_tree("TDATA"));
            static_cast<void>(v.rename("UDATA/57520002", "renamed"));
            u32 again = 4000;
            walk(v, "", 0, again);
            static_cast<void>(v.check());
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!writes)
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) bytes[it->first] = it->second;
    return check(seconds < 5.0, seed.name + " case " + std::to_string(index) + " took " + std::to_string(seconds) + " s");
}

} // namespace

int run_hostile(bool long_run) {
    std::vector<SEED> seeds;
    seeds.push_back(make_seed("FATX16", u64(1) << 20, 512, 1));
    seeds.push_back(make_seed("memory unit", u64(8) << 20, fatx::memory_unit_sector_bytes, 4));
    seeds.push_back(make_seed("FATX32", u64(33) << 20, 512, 1));
    const u64 cases = long_run ? 200000 : 20000;
    rng r(long_run ? 7 : 3);
    for (u64 n = 0; n < cases; ++n) {
        SEED &seed = seeds[n % 8 == 7 ? 2 : (n % 2)];
        if (!one_case(seed, r, n, seed.bytes.size() < (u64(16) << 20) ? n % 3 == 0 : n % 64 == 7)) break;
    }
#if !defined(FATX_TEST_ASAN)
    check(largest_allocation.load() <= allocation_limit,
          "the largest allocation was " + std::to_string(largest_allocation.load() >> 20) + " MB");
#endif
    return finish(long_run ? "hostile-long" : "hostile");
}

} // namespace fatx_test
