#pragma once
#include <cstdio>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/int.h"

namespace fatx_test {

// Exit status for a test that cannot run here (ctest's SKIP_RETURN_CODE).
constexpr int skip_status = 77;

struct tally {
    u64 checks{};
    u64 failures{};
};
extern tally totals;

// Counts a check; prints the label when it fails. Returns good.
bool check(bool good, const std::string &label);
int finish(const char *suite);

// A small random-number source with a fixed seed per run.
struct rng {
    u64 state;
    explicit rng(u64 seed) : state(seed * 0x9E3779B97F4A7C15ull + 1) {}
    u64 next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }

    u32 below(u32 n) { return n ? static_cast<u32>(next() % n) : 0; }
};

// A volume formatted over memory: its bytes and the FATX volume opened on them.
struct memory_volume {
    std::vector<u8> bytes;
    fatx::memory_io io;
    fatx::volume v;
    memory_volume(u64 size, u32 sector_bytes, u32 sectors_per_cluster);
};

// Every path below dir with what it holds: a file's bytes, or none for a directory.
struct tree_item {
    std::string path;
    fatx::entry e;
    std::vector<u8> bytes;
};
bool read_tree(fatx::volume &v, const std::string &dir, std::vector<tree_item> &out, u32 depth = 0);

int run_unit();
int run_patches();
int run_soundtracks();
int run_model(bool long_run);
int run_hostile(bool long_run);
int run_fixture(const std::string &path);
int run_saves(const std::string &work, const std::string &fixture);
int run_signing(const std::string &work, const std::string &fixture);
// ContentMeta.xbx and content folders (content_tests.cpp); a ContentMeta.xbx from elsewhere described.
void xbox_content_tests();
int run_content(const std::string &path);

} // namespace fatx_test
