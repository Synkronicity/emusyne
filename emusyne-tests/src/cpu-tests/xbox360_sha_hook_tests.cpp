// The Xbox 360 hypervisors' SHA-1 run natively (xbox360_patches.h's native_call): SHA-1 itself
// (FIPS 180-4's examples, the host's SHA instructions against the portable code), then, given
// hypervisor images, their own XeCryptShaUpdate and block transform run on the interpreter against
// the native ones, every byte of the state compared, and the instructions they retire against the
// cycle model.
//
//   x360-sha-hook-tests [image ...]   or X360_HV_IMAGES=image,image
//
// An image is the hypervisor as it lies in RAM (RAM's first 256 KB: XBOX360_RAM_DUMP with
// XBOX360_RAM_DUMP_BYTES=0x40000). Without one, only SHA-1 itself is tested. Each image's hooks
// are found by the guest patches' expected words.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "component/cpu/ppc/ppc.h"
#include "helpers/aes128.h"
#include "helpers/sha1.h"
#include "system/xbox360/xbox360_patches.h"

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

std::string hex(const u8 *p, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; ++i) std::snprintf(b, sizeof b, "%02x", p[i]), s += b;
    return s;
}

void sha1_vectors() {
    const auto is = [](const std::string &text, const char *want) {
        const sha1::digest d = sha1::hash({reinterpret_cast<const u8 *>(text.data()), text.size()});
        const std::string got = hex(d.data(), d.size());
        if (got != want) std::printf("  sha1(%zu bytes) %s, not %s\n", text.size(), got.c_str(), want);
        check(got == want, "a FIPS 180-4 example");
    };
    is("abc", "a9993e364706816aba3e25717850c26c9cd0d89d");
    is("", "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    is("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    is(std::string(1000000, 'a'), "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    std::mt19937_64 rng(1);
    std::vector<u8> data(64 * 300);
    for (auto &b : data) b = static_cast<u8>(rng());
    for (u32 blocks : {1u, 2u, 7u, 64u, 300u}) {
        u32 a[5], b[5];
        for (u32 i = 0; i < 5; ++i) a[i] = b[i] = static_cast<u32>(rng());
        sha1::compress_blocks(a, data.data(), blocks);
        sha1::compress_blocks_portable(b, data.data(), blocks);
        check(std::memcmp(a, b, sizeof a) == 0, "the host's SHA-1 compression gives the portable one's");
    }
    std::printf("sha1: FIPS examples and %s compression checked\n", sha1::compress_is_native() ? "the host's SHA instructions'" : "the portable");
}

// ---- The hypervisor's code on the interpreter: real mode, HRMOR 0, a flat 4 MB of RAM ----

constexpr u64 RAM_BYTES = 4u << 20, STATE_AT = 0x200000, DATA_AT = 0x210000, STACK_TOP = 0x3f0000, RETURN_AT = 0x3ff000;
std::vector<u8> ram(RAM_BYTES);

u64 mem_read(void *, u64 ea, u32 size) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) v = (v << 8) | ram[(ea + i) % RAM_BYTES];
    return v;
}
void mem_write(void *, u64 ea, u32 size, u64 value) {
    for (u32 i = 0; i < size; ++i) ram[(ea + i) % RAM_BYTES] = static_cast<u8>(value >> (8 * (size - 1 - i)));
}
u32 mem_fetch(void *, u64 ea) { return static_cast<u32>(mem_read(nullptr, ea, 4)); }

// Calls the guest's function at `entry` with r3-r5; the instructions it retired, or 0 where it
// did not return.
u64 call_guest(u64 entry, u64 r3, u64 r4, u64 r5) {
    static PPC::core c;
    c.reset();
    c.regs.msr = PPC::MSR_SF | PPC::MSR_HV;
    c.mem = {nullptr, mem_read, mem_write, mem_fetch};
    c.regs.gpr[1] = STACK_TOP;
    c.regs.gpr[3] = r3, c.regs.gpr[4] = r4, c.regs.gpr[5] = r5;
    c.regs.lr = RETURN_AT;
    c.regs.pc = entry;
    mem_write(nullptr, RETURN_AT, 4, 0x48000000); // b .
    const u64 from = c.cycles;
    for (u64 n = 0; n < 200'000'000 && c.regs.pc != RETURN_AT && !c.stopped; ++n) c.run(1);
    if (c.stopped) std::printf("  the guest stopped: %s\n", c.stop_reason);
    return c.regs.pc == RETURN_AT ? c.cycles - from : 0;
}

struct hooks {
    u32 update{}, transform{};
};

// The image's hook addresses, by the guest patches' expected words.
hooks find_hooks(const std::vector<u8> &image) {
    hooks h;
    for (const XBOX360::guest_patch &p : XBOX360::guest_patches()) {
        if (p.write.size() != 1 || p.write[0].second >> 26 != PPC::HOST_CALL >> 26) continue;
        bool holds = true;
        for (const auto &[at, word] : p.expect)
            holds = holds && at + 4 <= image.size() &&
                    (u32{image[at]} << 24 | u32{image[at + 1]} << 16 | u32{image[at + 2]} << 8 | image[at + 3]) == word;
        if (!holds) continue;
        const auto call = static_cast<XBOX360::native_call>(p.write[0].second & 0x03ffffff);
        (call == XBOX360::native_call::sha_update ? h.update : h.transform) = p.write[0].first;
    }
    return h;
}

void hypervisor(const char *path) {
    std::vector<u8> image;
    if (FILE *f = std::fopen(path, "rb")) {
        image.resize(0x40000);
        image.resize(std::fread(image.data(), 1, image.size(), f));
        std::fclose(f);
    }
    const hooks h = find_hooks(image);
    if (!h.update || !h.transform) {
        std::printf("%s: no hypervisor SHA-1 found (update %x, transform %x)\n", path, h.update, h.transform);
        check(false, "the image's hooks are found");
        return;
    }
    std::printf("%s: update at %05x, transform at %05x\n", path, h.update, h.transform);
    std::mt19937_64 rng(2);
    const auto fill_random = [&](u64 at, u64 n) {
        for (u64 i = 0; i < n; ++i) ram[at + i] = static_cast<u8>(rng());
    };
    // The transform: the state's five words and a block.
    {
        std::fill(ram.begin(), ram.end(), 0);
        std::memcpy(ram.data(), image.data(), image.size());
        fill_random(STATE_AT, 20);
        fill_random(DATA_AT, 64);
        u8 native[20];
        std::memcpy(native, &ram[STATE_AT], 20);
        XBOX360::xecrypt_sha_transform(native, &ram[DATA_AT]);
        const u64 ran = call_guest(h.transform, STATE_AT, DATA_AT, 0);
        check(ran != 0, "the guest's transform returns");
        check(std::memcmp(native, &ram[STATE_AT], 20) == 0, "the native transform leaves the guest's words");
        std::printf("  transform: %llu instructions (model %llu)\n", static_cast<unsigned long long>(ran),
                    static_cast<unsigned long long>(XBOX360::xecrypt_sha_transform_cycles()));
    }
    // Updates: each count's partial block (0, some, nearly full), lengths round the block edges,
    // the data at each alignment.
    u32 cases = 0, same = 0;
    double worst = 0;
    std::printf("  update: count%%64  bytes  offset  instructions  model\n");
    for (u32 index : {0u, 1u, 20u, 55u, 63u})
        for (u32 bytes : {0u, 1u, 3u, 8u, 43u, 44u, 63u, 64u, 65u, 100u, 128u, 200u, 1000u, 4096u, 4100u, 20000u})
            for (u32 offset : {0u, 1u, 2u, 3u, 4u}) {
                std::fill(ram.begin(), ram.end(), 0);
                std::memcpy(ram.data(), image.data(), image.size());
                fill_random(STATE_AT, XBOX360::SHA_STATE_BYTES);
                const u32 count = (static_cast<u32>(rng()) & ~63u) | index;
                mem_write(nullptr, STATE_AT, 4, count);
                fill_random(DATA_AT, bytes + 8);
                u8 native[XBOX360::SHA_STATE_BYTES];
                std::memcpy(native, &ram[STATE_AT], sizeof native);
                XBOX360::xecrypt_sha_update(native, &ram[DATA_AT + offset], bytes, DATA_AT + offset);
                const u64 ran = call_guest(h.update, STATE_AT, DATA_AT + offset, bytes);
                ++cases;
                const bool match = ran && std::memcmp(native, &ram[STATE_AT], sizeof native) == 0;
                same += match;
                if (!match) {
                    std::printf("  update count %08x bytes %u offset %u: guest %s\n    native %s\n", count, bytes, offset,
                                hex(&ram[STATE_AT], sizeof native).c_str(), hex(native, sizeof native).c_str());
                    check(false, "the native update leaves the guest's state");
                }
                const u64 model = XBOX360::xecrypt_sha_update_cycles(count, bytes, DATA_AT + offset);
                if (ran > 2000) worst = std::max(worst, std::abs(static_cast<double>(model) - static_cast<double>(ran)) / static_cast<double>(ran));
                if (offset < 2 || bytes >= 4096)
                    std::printf("  update: %8u %6u %7u %13llu %6llu\n", index, bytes, offset, static_cast<unsigned long long>(ran),
                                static_cast<unsigned long long>(model));
            }
    std::printf("  update: %u of %u cases leave every byte as the guest; the model's worst error over 2000 instructions %.1f%%\n",
                same, cases, 100.0 * worst);
    check(worst < 0.05, "the cycle model is within 5% of the guest's instructions");
}

} // namespace

// AES-128's inverse cipher, with which executables are read (xbox360_firmware.cpp): FIPS 197's example (C.1), and two blocks
// chained (SP 800-38A F.2.2's first two).
void aes_vectors() {
    const auto bytes = [](const char *hex) {
        std::vector<u8> out;
        for (; hex[0] && hex[1]; hex += 2) out.push_back(static_cast<u8>(std::strtoul(std::string(hex, 2).c_str(), nullptr, 16)));
        return out;
    };
    const std::vector<u8> key = bytes("000102030405060708090a0b0c0d0e0f"), plain = bytes("00112233445566778899aabbccddeeff");
    std::vector<u8> block = bytes("69c4e0d86a7b0430d8cdb78070b4c55a");
    aes128::decryptor(key.data()).block(block.data(), block.data());
    check(block == plain, "AES-128 inverse cipher (FIPS 197 C.1)");
    const std::vector<u8> chain_key = bytes("2b7e151628aed2a6abf7158809cf4f3c"), iv = bytes("000102030405060708090a0b0c0d0e0f");
    std::vector<u8> chained = bytes("7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2");
    aes128::decryptor(chain_key.data()).chained(chained, iv.data());
    check(chained == bytes("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"), "AES-128 chained blocks (SP 800-38A F.2.2)");
}

int main(int argc, char **argv) {
    sha1_vectors();
    aes_vectors();
    std::vector<std::string> images(argv + 1, argv + argc);
    if (images.empty())
        if (const char *list = std::getenv("X360_HV_IMAGES")) {
            std::string all = list;
            for (size_t at = 0, comma; at <= all.size(); at = comma + 1) {
                comma = all.find(',', at);
                if (comma == std::string::npos) comma = all.size();
                if (comma > at) images.push_back(all.substr(at, comma - at));
            }
        }
    if (images.empty()) std::printf("no hypervisor images (X360_HV_IMAGES): the guest comparison skipped\n");
    for (const std::string &path : images) hypervisor(path.c_str());
    std::printf(failures ? "%d failures\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
