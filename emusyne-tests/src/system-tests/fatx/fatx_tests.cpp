#include <cstdio>
#include <string>

#include "support.h"

namespace fatx_test {

tally totals;

bool check(bool good, const std::string &label) {
    ++totals.checks;
    if (!good) {
        ++totals.failures;
        if (totals.failures <= 50) std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
    return good;
}

int finish(const char *suite) {
    std::printf("fatx %s: %llu checks, %llu failures\n", suite, static_cast<unsigned long long>(totals.checks),
                static_cast<unsigned long long>(totals.failures));
    return totals.failures ? 1 : 0;
}

memory_volume::memory_volume(u64 size, u32 sector_bytes, u32 sectors_per_cluster) : bytes(size, 0), io(bytes) {
    std::string error;
    fatx::format_options options;
    options.volume_id = 0x12345678;
    options.sector_bytes = sector_bytes;
    options.sectors_per_cluster = sectors_per_cluster;
    options.zeroed = true;
    check(fatx::format(io, 0, size, options, error), "format: " + error);
    check(v.open(io, 0, size, sector_bytes), "open a new volume: " + v.error());
}

bool read_tree(fatx::volume &v, const std::string &dir, std::vector<tree_item> &out, u32 depth) {
    if (depth > 64) return false;
    std::vector<fatx::entry> entries;
    if (!v.list(dir, entries)) return false;
    for (const fatx::entry &e : entries) {
        tree_item item;
        item.path = dir.empty() ? e.name : dir + "/" + e.name;
        item.e = e;
        if (!e.directory() && !v.read(item.path, item.bytes)) return false;
        out.push_back(item);
        if (e.directory() && !read_tree(v, item.path, out, depth + 1)) return false;
    }
    return true;
}

} // namespace fatx_test

// The FATX library's tests, one suite per run:
//   unit          formats, reads, writes, names, times and the checker on volumes in memory
//   model[-long]  random operation sequences against a model of paths, bytes and times, checked after each
//   hostile[-long] mutated volumes: read, checked and written without a crash, a hang or a wild allocation
//   fixture IMAGE a qcow2 disk the Xbox kernel wrote (read only): its partitions listed and checked
//   saves DIR [IMAGE] saves listed, gathered and applied; the archive and zip export and import in DIR;
//                 the fixture's saves exported and imported into a new E:
//   signing DIR [IMAGE] save signatures: SHA-1 and HMAC, the keys, layouts found, signed again for another
//                 console on import and restore (in DIR); the fixture's saves verified
//   content FILE  a ContentMeta.xbx (an Xbox game's downloadable content or update) read and described
//   patches       XBE patches: IPS and BPS applied and refused, their changes as RAM sites
//   soundtracks   ST.DB written and read, WMA headers, soundtracks added, exported and removed
int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "unit") return fatx_test::run_unit();
    if (mode == "model") return fatx_test::run_model(false);
    if (mode == "model-long") return fatx_test::run_model(true);
    if (mode == "hostile") return fatx_test::run_hostile(false);
    if (mode == "hostile-long") return fatx_test::run_hostile(true);
    if (mode == "fixture") return fatx_test::run_fixture(argc > 2 ? argv[2] : "");
    if (mode == "saves" && argc > 2) return fatx_test::run_saves(argv[2], argc > 3 ? argv[3] : "");
    if (mode == "signing" && argc > 2) return fatx_test::run_signing(argv[2], argc > 3 ? argv[3] : "");
    if (mode == "content" && argc > 2) return fatx_test::run_content(argv[2]);
    if (mode == "patches") return fatx_test::run_patches();
    if (mode == "soundtracks") return fatx_test::run_soundtracks();
    std::fprintf(stderr, "usage: %s unit | model[-long] | hostile[-long] | fixture IMAGE | saves DIR [IMAGE] | "
                         "signing DIR [IMAGE] | content CONTENTMETA | patches | soundtracks\n", argv[0]);
    return 2;
}
