// The Xbox 360 hard drive image's preparation (system/xbox360/xbox360_hdd): a blank image made into
// a drive (security sector, logo hash, FATX on the caches, the compatibility and data partitions),
// checked by verify_drive, which planted faults must fail.
#include <cstdio>
#include <cstring>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "helpers/sha1.h"
#include "system/xbox360/xbox360_hdd.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
using namespace XBOX360::hdd;
}

int main() {
    // A drive just big enough: 4 MB of data partition. Anonymous memory: only touched pages cost.
    const u64 bytes = MIN_BYTES;
#if defined(_WIN32)
    void *mem = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
#else
    void *mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) {
#endif
        std::printf("FAIL: no %llu bytes of address space\n", static_cast<unsigned long long>(bytes));
        return 1;
    }
    auto *image = static_cast<u8 *>(mem);
    char why[200]{};

    check(!verify_drive(image, bytes, why, sizeof why), "a blank image does not verify");
    const u32 did = prepare_drive(image, bytes, 0x1234);
    check(did == (PREPARED_SECURITY | PREPARED_COMPAT | PREPARED_DATA | PREPARED_CACHE0 | PREPARED_CACHE1),
          "a blank image: everything prepared");
    check(verify_drive(image, bytes, why, sizeof why), why);

    const u8 *sector = image + SECURITY_SECTOR;
    check(!std::memcmp(sector, SERIAL, 20) && !std::memcmp(sector + 0x14, FIRMWARE, 8) && !std::memcmp(sector + 0x1c, MODEL, 40),
          "the security sector carries the drive's strings");
    const sha1::digest empty_logo = sha1::hash(std::span<const u8>(image + LOGO_AREA, LOGO_BYTES));
    check(!std::memcmp(sector + 0x44, empty_logo.data(), empty_logo.size()), "it carries the empty logo area's hash");
    check(!std::memcmp(image + CACHE0_START, "XTAF", 4) && !std::memcmp(image + CACHE1_START, "XTAF", 4),
          "both caches are FATX volumes");
    // A 2 GB cache has 131,072 clusters: a 4-byte chain map.
    check(image[CACHE0_START + 0x1000] == 0xff && image[CACHE0_START + 0x1003] == 0xf8, "Cache0's map: the 4-byte media mark");
    // The 256 MB compatibility partition has 16,384: a 2-byte map.
    check(image[COMPAT_START + 0x1000] == 0xff && image[COMPAT_START + 0x1001] == 0xf8, "the compatibility map: 2-byte entries");

    check(prepare_drive(image, bytes, 0x1234) == 0, "a prepared image is left alone");

    // An image from before the caches were prepared: only they are made.
    std::memset(image + CACHE1_START, 0, 0x1000);
    check(prepare_drive(image, bytes, 0x1234) == PREPARED_CACHE1, "an older image: Cache1 alone added");
    check(verify_drive(image, bytes, why, sizeof why), "and it verifies");

    // Planted faults verify_drive must catch.
    image[LOGO_AREA + 100] ^= 1;
    check(!verify_drive(image, bytes, why, sizeof why) && std::strstr(why, "logo"), "a changed logo byte: the hash fails");
    image[LOGO_AREA + 100] ^= 1;
    image[CACHE1_START + 1] = 'Y';
    check(!verify_drive(image, bytes, why, sizeof why) && std::strstr(why, "Cache1"), "a damaged Cache1 header is caught");
    image[CACHE1_START + 1] = 'T';
    image[SECURITY_SECTOR + 0x58] ^= 1;
    check(!verify_drive(image, bytes, why, sizeof why) && std::strstr(why, "sector count"), "a wrong sector count is caught");
    image[SECURITY_SECTOR + 0x58] ^= 1;
    check(verify_drive(image, bytes, why, sizeof why), "repaired, it verifies again");

    check(prepare_drive(image, MIN_BYTES - 512, 1) == 0, "an image too small for the layout is not touched");

#if defined(_WIN32)
    VirtualFree(mem, 0, MEM_RELEASE);
#else
    munmap(mem, bytes);
#endif
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 hdd: all passed\n");
    return 0;
}
